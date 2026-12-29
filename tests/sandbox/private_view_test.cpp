// Tests of a macOS job's private directory (private_view.hpp, SANDBOX-001
// rule 18), on every OS that has symbolic links.
#include "sandbox/private_view.hpp"

#include "util/files.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/gopp.hpp>
#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <string>
#include <variant>

#if !defined(_WIN32)

using namespace jolt::sandbox;
namespace os = gopp::os;

namespace {

std::string shared() { return "/private/tmp/" + SharedPrivateName(); }

class PrivateViewTest : public ::testing::Test {
protected:
    std::string dir;
    void SetUp() override {
        auto [d, err] = os::MkdirTemp("", "private-view-*");
        ASSERT_FALSE(err);
        dir = d.str();
        for (const char* s : {"tmp", "ws/src", "stage/out/build"}) ASSERT_FALSE(os::MkdirAll(dir + "/" + s, 0777));
    }
    void TearDown() override { (void)os::RemoveAll(dir); }
    void write(const std::string& rel, const std::string& text) { ASSERT_FALSE(jolt::util::WriteFileBelow(dir + "/" + rel, text)); }
    std::string read(const std::string& rel) { return jolt::util::ReadFile(dir + "/" + rel).value_or("<missing>"); }
    std::unique_ptr<PrivateView> make(const Spec& s) {
        auto v = PrivateView::Make(s, dir + "/tmp");
        if (auto* e = std::get_if<std::string>(&v)) {
            ADD_FAILURE() << *e;
            return nullptr;
        }
        return std::move(std::get<0>(v));
    }
};

void put(std::string& s, std::uint32_t v, bool big) {
    for (int k = 0; k < 4; ++k) s += static_cast<char>(v >> 8 * (big ? 3 - k : k));
}

// A Mach-O image with a UUID, text and a linker's signature with SHA-256 of
// its 4096-byte pages.
std::string image(const std::string& text) {
    const std::uint32_t sig = 8192, slots = 2, dirSize = 44 + 32 * slots, size = 20 + dirSize;
    std::string s;
    for (std::uint32_t v : {0xfeedfacfu, 0x0100000cu, 0u, 2u, 2u, 40u, 0u, 0u}) put(s, v, false);
    put(s, 0x1b, false), put(s, 24, false), s += "0123456789abcdef";
    put(s, 0x1d, false), put(s, 16, false), put(s, sig, false), put(s, size, false);
    s += text;
    s.resize(sig, 'x');
    put(s, 0xfade0cc0, true), put(s, size, true), put(s, 1, true), put(s, 0, true), put(s, 20, true);
    put(s, 0xfade0c02, true), put(s, dirSize, true), put(s, 0x20001, true), put(s, 2, true), put(s, 44, true), put(s, 0, true), put(s, 0, true), put(s, slots, true), put(s, sig, true);
    s += std::string("\x20\x02\x00\x0c", 4), put(s, 0, true);
    s.resize(sig + size, '\0');
    return s;
}

bool signedWell(const std::string& s) {
    for (std::size_t k = 0; k < 2; ++k) {
        auto h = gopp::sha256::Sum256(std::string_view(s).substr(4096 * k, 4096));
        if (s.compare(8192 + 20 + 44 + 32 * k, 32, std::string(reinterpret_cast<const char*>(h.data()), 32)) != 0) return false;
    }
    return true;
}

}  // namespace

TEST(PrivateView, SANDBOX001_R18_PathsInArguments) {
    const std::vector<std::string> places = {"/jolt/src", "/jolt/build", "/jolt/pkgconfig/bin/pkg-config"};
    auto p = [&](const std::string& s) { return PrivatePaths(s, places, "/P"); };
    EXPECT_EQ(p("/jolt/src"), "/P/src");
    EXPECT_EQ(p("-I/jolt/src/include"), "-I/P/src/include");
    EXPECT_EQ(p("-Wl,-rpath,/jolt/build:/jolt/src"), "-Wl,-rpath,/P/build:/P/src");
    EXPECT_EQ(p("-DDATA=\"/jolt/src/data\""), "-DDATA=\"/P/src/data\"");
    EXPECT_EQ(p("cd /jolt/build && x"), "cd /P/build && x");
    EXPECT_EQ(p("/jolt/pkgconfig/bin:/usr/bin"), "/P/pkgconfig/bin:/usr/bin") << "on the way to one";
    // Not shown there, or not that path.
    for (const char* s : {"/jolt", "/jolt/ws/a.c", "-ffile-prefix-map=/x=/jolt/out", "/jolt/srcs/a", "/Users/a/jolt/src/a.c", "../jolt/src", "/x-I/jolt/src"}) {
        EXPECT_EQ(p(s), s);
    }
}

TEST(PrivateView, SANDBOX001_R18_OutputInPieces) {
    PrivateOutput o("/private/tmp/jolt-job-abc");
    std::string all;
    for (const char* s : {"in /private/t", "mp/jolt-job-abc/build and /pri", "vate/tmp", " and /"}) all += o.Write(s);
    all += o.Close();
    EXPECT_EQ(all, "in /jolt/build and /private/tmp and /");
}

TEST(PrivateView, SANDBOX001_R18_AChangedProgramIsSignedAgain) {
    const std::string a = "jolt-job-aaaaaaaaaaaa", b = "jolt-job-bbbbbbbbbbbb";
    std::string one = image("at " + a), two = image("at " + b);
    RenewMachO(one, false);
    EXPECT_TRUE(signedWell(one));
    EXPECT_NE(one.find("0123456789abcdef"), std::string::npos) << "the UUID stays";
    two.replace(two.find(b), b.size(), a);
    RenewMachO(one, true);
    RenewMachO(two, true);
    EXPECT_TRUE(signedWell(two));
    EXPECT_EQ(one, two);
    EXPECT_EQ(one.find("0123456789abcdef"), std::string::npos);
    const std::string again = one;
    RenewMachO(one, true);
    EXPECT_EQ(one, again);
    for (std::string s : {std::string("text"), std::string(100, '\xca'), image("").substr(0, 60)}) {
        const std::string was = s;
        RenewMachO(s, true);
        EXPECT_EQ(s, was);
    }
}

TEST_F(PrivateViewTest, SANDBOX001_S37_WhatAJobWritesDoesNotNameItsDirectory) {
    write("ws/src/a.c", "a");
    write("stage/out/build/conf.txt", "at " + shared() + "/src\n");
    const auto then = gopp::time::Unix(1700000000, 5);
    ASSERT_FALSE(os::Chtimes(dir + "/stage/out/build/conf.txt", then, then));
    Spec s;
    s.argv = {"cc", "-I/jolt/src", "o/" + SharedPrivateName() + "/a.o"};
    s.env = {{"SRC", "/jolt/src"}};
    s.cwd = "/jolt/build";
    s.mounts = {Mount{dir + "/stage/out", true}, Mount{dir + "/ws/src", false, "/jolt/src"}, Mount{dir + "/stage/out/build", true, "/jolt/build"}};
    ASSERT_TRUE(PrivateView::Needed(s));
    auto v = make(s);
    ASSERT_TRUE(v);
    const std::string p = v->Dir(), name = p.substr(p.rfind('/') + 1);
    EXPECT_EQ(name.size(), SharedPrivateName().size());
    EXPECT_EQ(v->JobSpec().argv, (std::vector<std::string>{"cc", "-I" + p + "/src", "o/" + name + "/a.o"}));
    EXPECT_EQ(v->JobSpec().env[0].second, p + "/src");
    EXPECT_EQ(v->JobSpec().cwd, p + "/build");
    EXPECT_EQ(jolt::util::ReadFile(p + "/src/a.c"), "a");
    EXPECT_EQ(jolt::util::ReadFile(p + "/build/conf.txt"), "at /private/tmp/" + name + "/src\n");
    // What the job writes.
    ASSERT_FALSE(jolt::util::WriteFileBelow(p + "/build/" + name + "/where.txt", p + "/build"));
    ASSERT_FALSE(os::Symlink(p + "/src/a.c", p + "/build/link"));
    ASSERT_FALSE(jolt::util::WriteFileBelow(dir + "/stage/out/install/x.txt", p));
    EXPECT_EQ(v->Close(), std::nullopt);
    EXPECT_FALSE(jolt::util::Exists(p));
    const std::string parent = dir + "/tmp/";
    EXPECT_EQ(read("stage/out/build/conf.txt"), "at " + shared() + "/src\n");
    EXPECT_TRUE(os::Stat(dir + "/stage/out/build/conf.txt").first->ModTime().Equal(then));
    EXPECT_EQ(read("stage/out/build/" + SharedPrivateName() + "/where.txt"), parent + SharedPrivateName() + "/build");
    EXPECT_EQ(os::Readlink(dir + "/stage/out/build/link").first.str(), parent + SharedPrivateName() + "/src/a.c");
    EXPECT_EQ(read("stage/out/install/x.txt"), parent + SharedPrivateName());
    EXPECT_EQ(FixedPaths("x " + shared() + "/build"), "x /jolt/build");
}

// rule.ninja's: the workspace's directories as links, the build directory
// and the sources in it at their places (NINJA-001 rule 9).
TEST_F(PrivateViewTest, NINJA001_R9_LinkedDirectoriesKeepWhatIsWrittenOut) {
    write("ws/p/a.c", "a");
    write("ws/p/build/build.ninja", "rule");
    write("ws/lib/lib.h", "h");
    Spec s;
    s.argv = {"true"};
    s.mounts = {Mount{dir + "/ws/p", false, "/jolt/ninja/p", true}, Mount{dir + "/ws/lib", false, "/jolt/ninja/lib", true},
                Mount{dir + "/stage/out/build", true, "/jolt/ninja/p/build"}, Mount{dir + "/ws/p/build/build.ninja", false, "/jolt/ninja/p/build/build.ninja"}};
    auto v = make(s);
    ASSERT_TRUE(v);
    const std::string build = v->Dir() + "/ninja/p/build";
    EXPECT_EQ(jolt::util::ReadFile(build + "/../a.c"), "a");
    EXPECT_EQ(jolt::util::ReadFile(build + "/../../lib/lib.h"), "h");
    EXPECT_EQ(jolt::util::ReadFile(build + "/build.ninja"), "rule");
    ASSERT_FALSE(jolt::util::WriteFileBelow(build + "/a.o", "o"));
    EXPECT_EQ(v->Close(), std::nullopt);
    EXPECT_EQ(read("stage/out/build/a.o"), "o");
    EXPECT_FALSE(jolt::util::Exists(dir + "/stage/out/build/build.ninja"));
    EXPECT_FALSE(jolt::util::Exists(dir + "/ws/p/build/a.o"));
    EXPECT_EQ(read("ws/lib/lib.h"), "h");
}

#endif
