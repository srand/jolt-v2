// End-to-end tests of system libraries resolved in the toolchain artifact
// of a toolchain from a task (DSL-040): the real SDK of gcc_sdk.hpp, the
// Nix shell's gcc 16, binutils and musl, whose sysroot has libgreet.so in
// usr/lib, to which these tests add a header in usr/include/greet and a
// pkg-config module greet.pc in usr/lib/pkgconfig with prefix=/usr, as an
// SDK's target sysroot has them. No directory of the machine holds them.
#include "acceptance/gcc_sdk.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>

using namespace jolt::engine;
using namespace jolt::testing;
using namespace jolt::testing::gccsdk;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-sdk
  rules          = "rules"
}

config linux-amd64-sdk {
  os        = "linux"
  arch      = "amd64"
  toolchain = "sdk"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

// The module of the sysroot's libgreet, whose header is in a directory of
// its own, as GLib's are.
const char* greetPc = R"(prefix=/usr
exec_prefix=${prefix}
libdir=${exec_prefix}/lib
includedir=${prefix}/include

Name: greet
Description: the SDK's greeting
Version: 1.2.3
Cflags: -I${includedir}/greet
Libs: -L${libdir} -lgreet
)";

// A program that calls the SDK's greet() through the header it includes.
std::string mainSource(const std::string& header) {
    return "#include <cstdio>\nextern \"C\" {\n#include \"" + header + "\"\n}\nint main() { std::puts(greet()); return 0; }\n";
}

// app, a program that requires the system library greet.
std::string appBuild(const std::string& syslib = "greet") {
    return "task app {\n  use rule.cxx.executable\n  requires    = [syslib." + syslib + "]\n  cxx.sources = [\"main.cpp\"]\n  cxx.libs    = [\"gcc_s\"]\n}\n";
}

class SysrootSyslibTest : public ::testing::Test {
protected:
    // One SDK and one local cache for the suite, as ToolchainRuntimeTest's.
    static inline std::string base, ws, cache;
    static inline bool prepared = false;
    static inline std::string unavailable;
    std::string printed;

    static void TearDownTestSuite() {
        if (base.empty()) return;
        MakeTreeWritable(base);
        RemoveAll(base);
        base.clear();
        prepared = false;
    }

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!prepared) {
            prepared = true;
            unavailable.clear();
            prepare();
        }
        if (!unavailable.empty()) GTEST_SKIP() << unavailable;
        if (HasFatalFailure()) return;
        write("sdk/jolt.build", sdkBuild());
        write("rules/system.rules", "");
        write("app/jolt.build", appBuild());
        write("app/main.cpp", mainSource("greet.h"));
    }

    static void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // A file of the SDK, which its task outputs as tree/<rel>.
    static std::string tree(const std::string& rel) { return Join(ws, "sdk/files", rel); }

    static void prepare() {
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "sysroot-syslib-" + std::to_string(gopp::os::Getpid()));
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        LayOut(Join(ws, "sdk/files"), Join(base, "vendor"), cache, unavailable);
        if (!unavailable.empty() || ::testing::Test::HasFatalFailure()) return;
        WriteFile(tree("sysroot/usr/include/greet/greeting.h"), "const char* greet(void);\n");
        WriteFile(tree("sysroot/usr/lib/pkgconfig/greet.pc"), greetPc);
        WriteFile(Join(ws, "jolt.workspace"), workspaceText);
        WriteFile(Join(ws, "rules/toolchains.rules"), "toolchain sdk : gcc { task = gcc_sdk }\n");
    }

    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.verbosity = 1;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static void expectAll(const std::string& text, std::initializer_list<std::string> parts) {
        for (const auto& p : parts) EXPECT_NE(text.find(p), std::string::npos) << p << "\n" << text;
    }
    std::string program() const { return ReadFile(Join(ws, ".jolt/out/linux-amd64-sdk/app/bin/app")); }
};

}  // namespace

// libgreet.so is in the sysroot's usr/lib, which the SDK's driver reports
// with --sysroot; the program needs it (its DT_NEEDED names it).
TEST_F(SysrootSyslibTest, DSL040_S01_AProgramLinksASystemLibraryOfTheToolchainsSysroot) {
    write("rules/system.rules", "syslib greet { libs = [\"greet\"] }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(program().find("libgreet.so"), std::string::npos);
}

// greeting.h is only in the sysroot's usr/include/greet, which the
// module's Cflags name as /usr/include/greet: the compile finds it there.
TEST_F(SysrootSyslibTest, DSL040_S02_AProgramCompilesAndLinksWithAPkgConfigModuleOfTheToolchainsSysroot) {
    write("rules/system.rules", "syslib greet { pkgconfig = \"greet\" }\n");
    write("app/main.cpp", mainSource("greeting.h"));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(program().find("libgreet.so"), std::string::npos);
}

// The opaque meson job's pkg-config answers greet from the sysroot, with
// its header's directory there (PKGCONFIG-002 rule 6). Meson runs the
// program of its sanity check itself, which DSL-034's loader doesn't
// start: linked statically, it needs no loader of the SDK.
TEST_F(SysrootSyslibTest, DSL040_S03_AMesonProjectFindsAPkgConfigModuleOfTheToolchainsSysroot) {
    for (const char* p : {"meson", "ninja"}) {
        if (!OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
    }
    if (!Exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
    write("rules/system.rules", "syslib greet { pkgconfig = \"greet\" }\n");
    write("rules/hosts.rules", "host rm\n");
    write("pix/jolt.build", "task pix {\n  requires = [syslib.greet]\n  use rule.meson {\n    use host.rm\n    srcdir  = \".\"\n    opaque  = true\n"
                            "    libs    = [\"pix\"]\n    options = [\"cpp_link_args=-static\"]\n  }\n}\n");
    write("pix/meson.build", "project('pix', 'cpp')\ng = dependency('greet')\nmessage('greet ' + g.version())\n"
                             "library('pix', 'pix.cpp', dependencies : g, install : true)\n");
    write("pix/pix.cpp", "extern \"C\" {\n#include \"greeting.h\"\n}\nconst char* pix_greeting() { return greet(); }\n");
    auto r = run({"pix"});
    RemoveAll(Join(ws, "pix"));
    Remove(Join(ws, "rules/hosts.rules"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("greet 1.2.3"), std::string::npos) << printed;
    EXPECT_TRUE(Exists(Join(ws, ".jolt/out/linux-amd64-sdk/pix/archive/install/lib/libpix.a")));
}

// The machine has libz (the Nix shell's zlib, which a toolchain of the
// machine finds), the SDK's sysroot doesn't.
TEST_F(SysrootSyslibTest, DSL040_S04_ALibraryThatOnlyTheMachineHasIsntFound) {
    write("rules/system.rules", "syslib z { libs = [\"z\"] }\n");
    write("app/jolt.build", appBuild("z"));
    ASSERT_FALSE(Exists(tree("sysroot/usr/lib/libz.so")));
    auto r = run({"app"});
    ASSERT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"cxx.link", "the system library \"z\" needs libz, which isn't in the toolchain artifact of the task \"gcc_sdk@"});
}

// The Nix shell's PKG_CONFIG_PATH has zlib.pc; the SDK's sysroot doesn't.
TEST_F(SysrootSyslibTest, DSL040_S05_APkgConfigModuleThatOnlyTheMachineHasIsntFound) {
    write("rules/system.rules", "syslib zlib { pkgconfig = \"zlib\" }\n");
    write("app/jolt.build", appBuild("zlib"));
    auto r = run({"app"});
    ASSERT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"cxx.compile", "the system library \"zlib\" needs the pkg-config module \"zlib\", which isn't in the toolchain artifact of "
                                         "the task \"gcc_sdk@"});
    EXPECT_EQ(printed.find("succeeded app@linux-amd64-sdk cxx.compile"), std::string::npos) << printed;
}

// Without a sysroot the driver reports <triple>/lib of the artifact; a
// module there that names /opt/greet/include names a directory of the
// machine, not of the toolchain artifact.
TEST_F(SysrootSyslibTest, DSL040_S06_AModuleWhoseDirectoriesLieOutsideTheToolchainArtifactFailsTheJob) {
    // gcc_sdk's export without its sysroot.
    write("sdk/jolt.build", "task gcc_sdk {\n  use rule.tree {\n    files = { \".\" = \"files\" }\n  }\n\n  export toolchain {\n    kind = \"gcc\"\n"
                            "    cc   = \"tree/bin/gcc\"\n    cxx  = \"tree/bin/g++\"\n    ar   = \"tree/bin/ar\"\n  }\n  export env {\n"
                            "    LD_LIBRARY_PATH += [\"${root}/tree/hostlib\"]\n  }\n}\n");
    std::string triple;
    for (const auto& name : ReadDirNames(tree("lib/gcc"))) triple = name;
    ASSERT_FALSE(triple.empty());
    WriteFile(tree(triple + "/lib/pkgconfig/opt.pc"), "Name: opt\nDescription: opt\nVersion: 1\nCflags: -I/opt/greet/include\nLibs: -lgreet\n");
    write("rules/system.rules", "syslib opt { pkgconfig = \"opt\" }\n");
    write("app/jolt.build", appBuild("opt"));
    auto r = run({"app"});
    RemoveAll(tree(triple + "/lib/pkgconfig"));
    ASSERT_NE(r.exit_code, 0) << printed;
    expectAll(errors(r), {"cxx.compile", "the pkg-config module \"opt\" of the system library \"opt\" names the directory \"/opt/greet/include\", "
                                         "which isn't in the toolchain artifact of the task \"gcc_sdk@"});
}

// The sysroot is part of the toolchain artifact, whose identity the link's
// fingerprint covers: a changed libgreet.so links the program again, and
// nothing changed runs nothing.
TEST_F(SysrootSyslibTest, DSL040_S07_AChangeToTheToolchainsSysrootLinksTheProgramAgain) {
    write("rules/system.rules", "syslib greet { libs = [\"greet\"] }\n");
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const std::string lib = tree("sysroot/usr/lib/libgreet.so");
    ASSERT_TRUE(Exists(lib));
    const std::string before = ReadFile(lib);
    Chmod(lib, Perm(lib) | 0200);
    WriteFile(lib, before + std::string(64, '\0'));
    auto changed = run({"app"});
    const std::string changedPrinted = printed;
    auto again = run({"app"});
    WriteFile(lib, before);
    ASSERT_EQ(changed.exit_code, 0) << errors(changed) << changedPrinted;
    EXPECT_NE(changedPrinted.find("succeeded app@linux-amd64-sdk cxx.link"), std::string::npos) << changedPrinted;
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(printed.find("succeeded app@linux-amd64-sdk cxx.link"), std::string::npos) << printed;
}
