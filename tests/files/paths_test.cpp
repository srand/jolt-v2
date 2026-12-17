// Unit tests of Jolt's paths (files/paths.hpp, DSL-002 rule 10): paths are
// /-separated on every OS. On Linux they are go++'s filepath itself; on
// Windows filepath's with Windows' rules, every path returned with /
// between its parts, after the drive letter.
#include "files/paths.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <set>
#include <string>

namespace paths = jolt::paths;
using namespace jolt::testing;

namespace {

bool hasBackslash(std::string_view p) { return p.find('\\') != std::string_view::npos; }

}  // namespace

TEST(DSL002, Rule10_JoltsPathsAreTheOsPathsOnLinux) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux's paths are Jolt's; on Windows the tests below";
#else
    // The same functions, the same results: Linux's behavior doesn't change.
    for (const char* p : {"/a/b/../c", "a//b/", "", ".", "/", "../x", "a/b.c.d"}) {
        EXPECT_EQ(paths::Clean(p).str(), gopp::filepath::Clean(p).str()) << p;
        EXPECT_EQ(paths::Dir(p).str(), gopp::filepath::Dir(p).str()) << p;
        EXPECT_EQ(paths::Base(p).str(), gopp::filepath::Base(p).str()) << p;
        EXPECT_EQ(paths::Ext(p).str(), gopp::filepath::Ext(p).str()) << p;
        EXPECT_EQ(paths::IsAbs(p), gopp::filepath::IsAbs(p)) << p;
        EXPECT_EQ(paths::FromOS(p).str(), p);
        EXPECT_EQ(paths::ToOS(p).str(), p);
    }
    EXPECT_EQ(paths::Join("/ws", "a", "../b").str(), "/ws/b");
    auto [wd, err] = paths::Getwd();
    ASSERT_FALSE(err);
    EXPECT_EQ(wd.str(), gopp::os::Getwd().first.str());
#endif
}

TEST(DSL002, Rule10_OnWindowsJoltsPathsAreSlashSeparatedAfterTheDrive) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: Linux's paths are /-separated already";
#else
    EXPECT_EQ(paths::Join("C:/ws", "data", "in.txt").str(), "C:/ws/data/in.txt");
    EXPECT_EQ(paths::Join("C:\\ws", "data\\in.txt").str(), "C:/ws/data/in.txt");
    EXPECT_EQ(paths::Clean("C:\\ws\\a\\..\\b\\").str(), "C:/ws/b");
    EXPECT_EQ(paths::Clean("C:/").str(), "C:/");
    EXPECT_EQ(paths::Clean("a/./b").str(), "a/b");
    EXPECT_EQ(paths::Dir("C:/ws/a.txt").str(), "C:/ws");
    EXPECT_EQ(paths::Dir("C:/a.txt").str(), "C:/");
    EXPECT_EQ(paths::Base("C:/ws/a.txt").str(), "a.txt");
    EXPECT_EQ(paths::Ext("C:/ws/a.tar.gz").str(), ".gz");
    EXPECT_TRUE(paths::IsAbs("C:/ws"));
    EXPECT_TRUE(paths::IsAbs("C:\\ws"));
    EXPECT_FALSE(paths::IsAbs("ws/a"));
    auto [d, f] = paths::Split("C:\\ws\\a.txt");
    EXPECT_EQ(d.str(), "C:/ws/");
    EXPECT_EQ(f.str(), "a.txt");
    auto [rel, rerr] = paths::Rel("C:/ws", "C:\\ws\\src\\a.cpp");
    ASSERT_FALSE(rerr);
    EXPECT_EQ(rel.str(), "src/a.cpp");
    EXPECT_EQ(paths::FromOS("C:\\ws\\a").str(), "C:/ws/a");
    EXPECT_EQ(paths::ToOS("C:/ws/a").str(), "C:\\ws\\a");
    // Patterns match as on Linux: '/' separates, '\' escapes.
    EXPECT_TRUE(paths::Match("src/*.cpp", "src/a.cpp").first);
    EXPECT_FALSE(paths::Match("src/*.cpp", "src/x/a.cpp").first);
#endif
}

TEST(DSL002, Rule10_TheOsPathsJoltReadsComeBackSlashSeparated) {
    // The working directory, an absolute path, a resolved link and the
    // paths of a directory walked: in Jolt's form on every OS.
    auto [wd, err] = paths::Getwd();
    ASSERT_FALSE(err);
    EXPECT_FALSE(hasBackslash(wd.view())) << wd.str();
    EXPECT_TRUE(paths::IsAbs(wd.view())) << wd.str();
    auto [abs, aerr] = paths::Abs("x/y");
    ASSERT_FALSE(aerr);
    EXPECT_FALSE(hasBackslash(abs.view())) << abs.str();
    EXPECT_EQ(abs.str(), paths::Join(wd.view(), "x/y").str());

    const std::string dir = Join(TempDir(), "jolt-paths-" + std::to_string(gopp::os::Getpid()));
    EXPECT_FALSE(hasBackslash(dir)) << dir;
    RemoveAll(dir);
    ASSERT_TRUE(WriteFile(Join(dir, "a/b/c.txt"), "c"));
    auto [real, lerr] = paths::EvalSymlinks(dir);
    ASSERT_FALSE(lerr) << lerr;
    EXPECT_FALSE(hasBackslash(real.view())) << real.str();
    std::set<std::string> walked;
    auto werr = paths::WalkDir(dir, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>&, gopp::error e) -> gopp::error {
        if (e) return e;
        walked.insert(std::string(p));
        return nullptr;
    });
    RemoveAll(dir);
    ASSERT_FALSE(werr) << werr;
    EXPECT_EQ(walked, (std::set<std::string>{dir, dir + "/a", dir + "/a/b", dir + "/a/b/c.txt"}));
}
