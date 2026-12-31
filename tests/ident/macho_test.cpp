// Tests of the libraries a macOS program loads (SANDBOX-001 rules 3, 19),
// with Mach-O files written here, so that they run on every OS.
#include "ident/macho.hpp"

#include "ident/fingerprint.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using jolt::ident::AppleAssemblerPrograms;
using jolt::ident::FrameworkProgram;
using jolt::ident::IsAppleStandIn;
using jolt::ident::MachOLibraries;
using jolt::ident::SdkLinks;
using jolt::ident::SdkOf;
using jolt::testing::Join;
using jolt::testing::WriteFile;

namespace {

std::string le(std::uint32_t v) {
    std::string s;
    for (int k = 0; k < 4; ++k) s += static_cast<char>(v >> (8 * k));
    return s;
}
std::string be(std::uint32_t v) {
    std::string s = le(v);
    return {s.rbegin(), s.rend()};
}

constexpr std::uint32_t loadDylib = 0xc, idDylib = 0xd, reexport = 0x8000001f, rpath = 0x8000001c, arm64 = 0x0100000c, x86_64 = 0x01000007;

// A Mach-O image with these commands: each its number and its name.
std::string image(const std::vector<std::pair<std::uint32_t, std::string>>& commands, std::uint32_t cpu = arm64) {
    std::string cmds;
    for (const auto& [cmd, name] : commands) {
        const std::uint32_t off = cmd == rpath ? 12 : 24;
        std::string c = std::string(off - 12, '\0') + name + '\0';
        while ((12 + c.size()) % 8) c += '\0';
        cmds += le(cmd) + le(static_cast<std::uint32_t>(12 + c.size())) + le(off) + c;
    }
    return le(0xfeedfacf) + le(cpu) + le(0) + le(2) + le(static_cast<std::uint32_t>(commands.size())) + le(static_cast<std::uint32_t>(cmds.size())) +
           le(0) + le(0) + cmds;
}

class MachOTest : public ::testing::Test {
protected:
    std::string dir;
    void SetUp() override {
#if defined(_WIN32)
        GTEST_SKIP() << "macOS' programs are read on macOS, and tested where paths are /-separated";
#endif
        std::string home = gopp::os::Getenv("HOME").str();
        dir = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                   "macho-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        jolt::testing::RemoveAll(dir);
        for (const char* d : {"bin", "lib", "other"}) jolt::testing::MkdirAll(Join(dir, d));
        dir = jolt::testing::Canonical(dir);
    }
    void TearDown() override {
        if (!dir.empty()) jolt::testing::RemoveAll(dir);
    }
    std::string at(const std::string& p) { return Join(dir, p); }
};

}  // namespace

TEST_F(MachOTest, SANDBOX001_LibrariesAreFoundAsDyldFindsThem) {
    WriteFile(at("bin/prog"), image({{rpath, "@executable_path/../nowhere"},
                                     {rpath, "@loader_path/../lib"},
                                     {loadDylib, "@rpath/liba.dylib"},
                                     {loadDylib, "@executable_path/../other/libb.dylib"},
                                     {loadDylib, at("other/libc.dylib")},
                                     {loadDylib, "/usr/lib/in-the-shared-cache-only.dylib"}}));
    // Its own name isn't one it loads; the run paths of prog are searched
    // for what liba loads; libd and liba load each other.
    WriteFile(at("lib/liba.dylib"), image({{idDylib, "@rpath/liba.dylib"}, {reexport, "@loader_path/libd.dylib"}, {loadDylib, "@rpath/libe.dylib"}}));
    WriteFile(at("lib/libd.dylib"), image({{loadDylib, "@rpath/liba.dylib"}}));
    WriteFile(at("lib/libe.dylib"), image({}));
    WriteFile(at("other/libb.dylib"), image({}));
    WriteFile(at("other/libc.dylib"), image({}));
    EXPECT_EQ(MachOLibraries(at("bin/prog")),
              (std::vector<std::string>{at("lib/liba.dylib"), at("other/libb.dylib"), at("other/libc.dylib"), at("lib/libd.dylib"), at("lib/libe.dylib")}));
}

TEST_F(MachOTest, SANDBOX001_OfAUniversalFileTheArm64SliceIsRead) {
    WriteFile(at("lib/libarm.dylib"), image({}));
    WriteFile(at("lib/libintel.dylib"), image({}));
    const std::string intel = image({{loadDylib, at("lib/libintel.dylib")}}, x86_64), arm = image({{loadDylib, at("lib/libarm.dylib")}});
    const auto n = static_cast<std::uint32_t>(intel.size());
    const std::string both = be(0xcafebabe) + be(2) + be(x86_64) + be(3) + be(48) + be(n) + be(0) + be(arm64) + be(0) + be(48 + n) +
                             be(static_cast<std::uint32_t>(arm.size())) + be(0) + intel + arm;
    WriteFile(at("bin/both"), both);
    EXPECT_EQ(MachOLibraries(at("bin/both")), std::vector<std::string>{at("lib/libarm.dylib")});
}

TEST_F(MachOTest, SANDBOX001_AFileThatIsntMachOLoadsNothing) {
    WriteFile(at("text"), "#!/bin/sh\n");
    WriteFile(at("empty"), "");
    WriteFile(at("Some.class"), be(0xcafebabe) + be(65) + std::string(200, 'x'));
    // One cut off in its load commands.
    const std::string whole = image({{loadDylib, at("text")}});
    WriteFile(at("cut"), whole.substr(0, whole.size() - 1));
    for (const char* f : {"text", "empty", "Some.class", "cut", "missing"}) EXPECT_TRUE(MachOLibraries(at(f)).empty()) << f;
}

#if defined(__APPLE__)
TEST(MachO, SANDBOX001_AnInstalledProgramsLibrariesAreListed) {
    // Homebrew's openssl loads its libssl and libcrypto; this program links
    // both statically (docs/macos-port.md, "Releases").
    const std::string program = "/opt/homebrew/opt/openssl@3/bin/openssl";
    if (!jolt::testing::Exists(program)) GTEST_SKIP() << "no Homebrew openssl@3";
    bool ssl = false, crypto = false;
    for (const auto& lib : jolt::ident::SharedLibraries(program)) {
        ssl = ssl || lib.find("libssl") != std::string::npos;
        crypto = crypto || lib.find("libcrypto") != std::string::npos;
    }
    EXPECT_TRUE(ssl);
    EXPECT_TRUE(crypto);
}
#endif

TEST_F(MachOTest, IDENT001_WhatApplesAssemblerScriptRunsIsPartOfTheToolchain) {
    WriteFile(at("bin/as"), "#!/bin/zsh\n\nDIR=\"$(dirname \"$(realpath \"$0\")\")\"\n$DIR/clang -x assembler -c \"$@\"\n");
    ASSERT_FALSE(gopp::os::Symlink(at("bin/as"), at("other/as")));
    EXPECT_EQ(AppleAssemblerPrograms(at("other/as")), (std::vector<std::string>{"/bin/zsh", "/usr/bin/dirname", "/bin/realpath", at("bin/clang")}));
    WriteFile(at("lib/as"), "#!/bin/sh\nexec real-as\n");
    EXPECT_TRUE(AppleAssemblerPrograms(at("lib/as")).empty());
    EXPECT_TRUE(AppleAssemblerPrograms(at("missing")).empty());
}

TEST_F(MachOTest, SANDBOX001_AFrameworksPythonIsTheProgramItsLauncherRuns) {
    const std::string v = "Python.framework/Versions/3.14";
    jolt::testing::MkdirAll(at(v + "/bin"));
    WriteFile(at(v + "/bin/python3.14"), "launcher");
    ASSERT_FALSE(gopp::os::Symlink(at(v + "/bin/python3.14"), at("bin/python3")));
    EXPECT_EQ(FrameworkProgram(at("bin/python3")), std::nullopt);
    jolt::testing::MkdirAll(at(v + "/Resources/Python.app/Contents/MacOS"));
    WriteFile(at(v + "/Resources/Python.app/Contents/MacOS/Python"), "python");
    EXPECT_EQ(FrameworkProgram(at("bin/python3")), at(v + "/Resources/Python.app/Contents/MacOS/Python"));
    WriteFile(at("bin/other"), "x");
    EXPECT_EQ(FrameworkProgram(at("bin/other")), std::nullopt);
}

TEST_F(MachOTest, SANDBOX001_AnSdkIsReadByTheLinksThatNameIt) {
    jolt::testing::MkdirAll(at("SDKs/MacOSX15.5.sdk/usr/include"));
    jolt::testing::MkdirAll(at("SDKs/MacOSX14.5.sdk/usr/include"));
    for (auto [to, link] : {std::pair{"MacOSX15.5.sdk", "MacOSX15.sdk"}, std::pair{"MacOSX15.sdk", "MacOSX.sdk"}, std::pair{"MacOSX14.5.sdk", "MacOSX14.sdk"}}) {
        ASSERT_FALSE(gopp::os::Symlink(to, at(std::string("SDKs/") + link)));
    }
    EXPECT_EQ(SdkLinks(at("SDKs/MacOSX15.5.sdk/usr/include")),
              (std::vector<std::string>{at("SDKs/MacOSX.sdk/usr/include"), at("SDKs/MacOSX15.sdk/usr/include")}));
    EXPECT_TRUE(SdkLinks(at("lib")).empty());
}

TEST_F(MachOTest, DSL015_AppleStandInsAreTheProgramsThatLoadLibxcselect) {
    const std::string standIn = image({{loadDylib, "/usr/lib/libxcselect.dylib"}, {loadDylib, "/usr/lib/libSystem.B.dylib"}});
    for (const char* f : {"bin/make", "bin/xcrun", "bin/xcode-select", "other/make"}) WriteFile(at(f), standIn);
    WriteFile(at("bin/true"), image({{loadDylib, "/usr/lib/libSystem.B.dylib"}}));
    WriteFile(at("bin/script"), "#!/bin/sh\n# /usr/lib/libxcselect.dylib\n");
    EXPECT_TRUE(IsAppleStandIn(at("bin/make"), at("bin")));
    // By a link elsewhere, too.
    ASSERT_FALSE(gopp::os::Symlink(at("bin/make"), at("lib/gmake")));
    EXPECT_TRUE(IsAppleStandIn(at("lib/gmake"), at("bin")));
    for (const char* f : {"bin/xcrun", "bin/xcode-select", "other/make", "bin/true", "bin/script", "bin/missing"}) {
        EXPECT_FALSE(IsAppleStandIn(at(f), at("bin"))) << f;
    }
}

TEST(MachO, DSL018_TheSdkOfADirectory) {
    EXPECT_EQ(SdkOf("/X/SDKs/MacOSX15.5.sdk/usr/include/c++/v1"), "/X/SDKs/MacOSX15.5.sdk");
    EXPECT_EQ(SdkOf("/X/SDKs/MacOSX.sdk"), "/X/SDKs/MacOSX.sdk");
    EXPECT_EQ(SdkOf("/X/SDKs/readme/usr"), "");
    EXPECT_EQ(SdkOf("/usr/include"), "");
}

#if defined(__APPLE__)
TEST(MachO, DSL015_S11_TheToolBehindAStandInIsUsed) {
    auto make = jolt::ident::BehindStandIn("/usr/bin/make");
    ASSERT_EQ(make.index(), 0u) << std::get<1>(make);
    EXPECT_TRUE(std::get<0>(make).ends_with("/usr/bin/make")) << std::get<0>(make);
    EXPECT_NE(std::get<0>(make), "/usr/bin/make");
    EXPECT_EQ(std::get<0>(jolt::ident::BehindStandIn("/usr/bin/true")), "/usr/bin/true");
    auto clang = jolt::ident::DiscoverGnuToolchain("clang", "/usr/bin/clang++");
    ASSERT_EQ(clang.index(), 0u) << std::get<1>(clang);
    const auto& t = std::get<0>(clang);
    EXPECT_FALSE(t.cxx.starts_with("/usr/bin/")) << t.cxx;
    EXPECT_FALSE(t.cc.starts_with("/usr/bin/")) << t.cc;
    EXPECT_FALSE(t.sdkroot.empty());
    EXPECT_TRUE(jolt::ident::FindSystemLibrary(t, "z").value_or("").ends_with("/usr/lib/libz.tbd"));
}

TEST(MachO, IDENT001_S17_HomebrewsGccUsesXcodesAssemblerLinkerAndArchiver) {
    auto gxx = jolt::testing::OnPath("g++");
    if (!gxx) GTEST_SKIP() << "no g++ but Apple's on PATH";
    // By Homebrew's own path, beside which there is none of them.
    auto gcc = jolt::ident::DiscoverGnuToolchain("gcc", jolt::testing::Canonical(*gxx));
    ASSERT_EQ(gcc.index(), 0u) << std::get<1>(gcc);
    const auto& t = std::get<0>(gcc);
    for (const char* name : {"as", "ld", "ar"}) {
        const std::string tool = std::get<0>(jolt::ident::BehindStandIn(std::string("/usr/bin/") + name));
        EXPECT_NE(std::find(t.programs.begin(), t.programs.end(), tool), t.programs.end()) << tool;
    }
    EXPECT_EQ(t.ar, std::get<0>(jolt::ident::BehindStandIn("/usr/bin/ar")));
    EXPECT_EQ(t.sdkroot, "");
}
#endif
