// Tests of the directories that hold nothing but files a job reads, which
// its sandbox shows whole (SANDBOX-001 rules 2, 5 and 16), on real
// directories.
#include "engine/whole_dirs.hpp"
#include "files/paths.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <set>

using namespace jolt::engine;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

class WholeDirsTest : public ::testing::Test {
protected:
    std::string ws;

    void SetUp() override {
        ws = filepath::Join(os::TempDir(),
                            "jolt-whole-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name(), "ws")
                 .str();
        os::RemoveAll(filepath::Dir(ws));
        os::MkdirAll(ws, 0777);
    }
    void TearDown() override { os::RemoveAll(filepath::Dir(ws)); }

    std::string at(std::string_view rel) const { return filepath::Join(ws, rel).str(); }
    // Long enough for a directory's modification time to be another after
    // a change, where the file system's clock ticks every few milliseconds.
    static void tick() { gopp::time::Sleep(gopp::time::Millisecond * 30); }
    // The directory the scratch workspace is in.
    std::string above() const { return filepath::Dir(ws).str(); }
    void file(const std::string& rel) {
        os::MkdirAll(filepath::Dir(at(rel)), 0777);
        ASSERT_TRUE(os::WriteFile(at(rel), std::string_view("x"), 0666) == nullptr);
    }
    std::vector<std::string> paths(const std::vector<std::string>& rels) const {
        std::vector<std::string> out;
        for (const auto& r : rels) out.push_back(at(r));
        return out;
    }
    // The plan's directories with their files, relative to the workspace.
    std::map<std::string, std::set<std::string>> dirsOf(const WholeDirPlan& p, const std::vector<std::string>& files) const {
        std::map<std::string, std::set<std::string>> out;
        for (const auto& d : p.dirs) {
            auto& into = out[d.path.substr(ws.size() + 1)];
            for (auto i : d.files) into.insert(files[i].substr(ws.size() + 1));
        }
        return out;
    }
};

using Dirs = std::map<std::string, std::set<std::string>>;

// A directory whose every file is in the list is whole, and so is the one
// above it when it holds nothing else; a directory with a file that isn't
// in the list is not, and its files are on their own.
TEST_F(WholeDirsTest, SANDBOX001_ADirectoryOfNothingButTheFilesIsWholeUpToTheHighestSuchDirectory) {
    for (const char* f : {"lib/include/lib/a.h", "lib/include/lib/b.h", "lib/include/lib/detail/c.h", "lib/src/a.cpp", "lib/src/b.cpp", "lib/jolt.build"}) file(f);
    WholeDirs w;
    const auto files = paths({"lib/src/a.cpp", "lib/include/lib/a.h", "lib/include/lib/b.h", "lib/include/lib/detail/c.h"});
    auto p = w.Plan(above(), files);
    EXPECT_EQ(dirsOf(*p, files), (Dirs{{"lib/include", {"lib/include/lib/a.h", "lib/include/lib/b.h", "lib/include/lib/detail/c.h"}}}));
    ASSERT_EQ(p->dir_of.size(), 4u);
    EXPECT_EQ(p->dir_of[0], -1);  // lib/src has b.cpp too
    EXPECT_EQ(p->dir_of[1], 0);
    EXPECT_EQ(p->dir_of[2], 0);
    EXPECT_EQ(p->dir_of[3], 0);
}

// What would show a job more than its files keeps a directory out: a file
// that isn't in the list, at any depth, an empty directory, and a symbolic
// link, even one to a file of the list.
TEST_F(WholeDirsTest, SANDBOX001_AFileThatIsntReadAnEmptyDirectoryAndALinkKeepADirectoryOut) {
    for (const char* f : {"a/x.h", "a/sub/y.h", "a/sub/extra.h", "b/x.h", "c/x.h", "d/x.h", "e/x.h"}) file(f);
    os::MkdirAll(at("b/empty"), 0777);
    ASSERT_TRUE(os::Symlink(at("c/x.h"), at("c/link.h")) == nullptr);
    ASSERT_TRUE(os::Symlink(at("e"), at("d/dir")) == nullptr);
    WholeDirs w;
    const auto files = paths({"a/x.h", "a/sub/y.h", "b/x.h", "c/x.h", "c/link.h", "d/x.h", "e/x.h"});
    auto p = w.Plan(above(), files);
    // Only e, which nothing but x.h is in.
    EXPECT_EQ(dirsOf(*p, files), (Dirs{{"e", {"e/x.h"}}}));
    EXPECT_EQ(std::count(p->dir_of.begin(), p->dir_of.end(), -1), 6);
}

// A file of the list that isn't there, a relative path, a path that
// doesn't name its directories as they are, and the root directory are
// never part of a whole directory; a file the list has twice is the
// directory's once.
TEST_F(WholeDirsTest, SANDBOX001_OnlyFilesThatAreThereByPlainAbsolutePaths) {
    for (const char* f : {"a/x.h", "b/x.h", "c/x.h"}) file(f);
    WholeDirs w;
    std::vector<std::string> files = {at("a/x.h"), at("a/gone.h"), "c/x.h", ws + "/b/../b/x.h", at("c/x.h"), at("c/x.h"), "/"};
    auto p = w.Plan(above(), files);
    ASSERT_EQ(p->dirs.size(), 1u);
    EXPECT_EQ(p->dirs[0].path, at("c"));
    EXPECT_EQ(p->dirs[0].files, (std::vector<std::uint32_t>{4}));
    EXPECT_EQ(p->dir_of, (std::vector<std::int32_t>{-1, -1, -1, -1, 0, 0, -1}));
}

// The whole workspace, when every file in it is read: its directory, and
// nothing above it, which holds other things.
TEST_F(WholeDirsTest, SANDBOX001_TheHighestWholeDirectoryIsBelowOneThatHoldsSomethingElse) {
    for (const char* f : {"a/x.h", "b/deep/er/y.h"}) file(f);
    ASSERT_TRUE(os::WriteFile(filepath::Join(filepath::Dir(ws), "beside").str(), std::string_view("x"), 0666) == nullptr);
    WholeDirs w;
    const auto files = paths({"a/x.h", "b/deep/er/y.h"});
    auto p = w.Plan(filepath::Dir(above()).str(), files);
    ASSERT_EQ(p->dirs.size(), 1u);
    EXPECT_EQ(p->dirs[0].path, ws);
    EXPECT_EQ(p->dirs[0].files, (std::vector<std::uint32_t>{0, 1}));
}

// Only directories below the given one are whole, never that directory:
// a job's workspace root, where other things are placed, and nothing
// outside it.
TEST_F(WholeDirsTest, SANDBOX001_OnlyDirectoriesBelowTheGivenOne) {
    for (const char* f : {"a/x.h", "b/deep/y.h"}) file(f);
    WholeDirs w;
    const auto files = paths({"a/x.h", "b/deep/y.h"});
    auto p = w.Plan(ws, files);
    EXPECT_EQ(dirsOf(*p, files), (Dirs{{"a", {"a/x.h"}}, {"b", {"b/deep/y.h"}}}));
    // Below b: what is in a is outside, and b itself isn't looked at.
    auto q = w.Plan(at("b") + "/", files);
    EXPECT_EQ(dirsOf(*q, files), (Dirs{{"b/deep", {"b/deep/y.h"}}}));
    EXPECT_EQ(q->dir_of, (std::vector<std::int32_t>{-1, 0}));
    EXPECT_TRUE(w.Plan("", files)->dirs.empty());
    EXPECT_TRUE(w.Plan("relative", files)->dirs.empty());
}

// A plan's directories are as listed until an entry is added to one,
// removed from it or renamed; only one that holds something it didn't,
// which a job that saw it whole could read though it isn't in the list,
// has something added. Forgetting the plan lists its directories again.
TEST_F(WholeDirsTest, SANDBOX001_ADirectoryThatGotAFileIsFoundAndListedAgain) {
    for (const char* f : {"a/x.h", "a/y.h", "a/sub/z.h", "b/x.h"}) file(f);
    WholeDirs w;
    const auto files = paths({"a/x.h", "a/y.h", "a/sub/z.h", "b/x.h"});
    auto p = w.Plan(ws, files);
    ASSERT_EQ(p->dirs.size(), 2u);
    ASSERT_EQ(p->listed.size(), 3u);  // a, a/sub and b
    EXPECT_EQ(WholeDirs::Changed(*p), std::nullopt);
    EXPECT_EQ(WholeDirs::Added(*p), std::nullopt);

    // A file removed: changed, with nothing added.
    tick();
    ASSERT_TRUE(os::Remove(at("a/y.h")) == nullptr);
    EXPECT_EQ(WholeDirs::Changed(*p), at("a"));
    EXPECT_EQ(WholeDirs::Added(*p), std::nullopt);

    // A file added below: that directory.
    tick();
    file("a/sub/new.h");
    EXPECT_EQ(WholeDirs::Added(*p), at("a/sub"));

    // Listed again, a and a/sub aren't whole any more: y.h is gone from
    // the first, and new.h isn't a file of the list.
    w.Forget(*p);
    auto q = w.Plan(ws, files);
    EXPECT_NE(q, p);
    EXPECT_EQ(dirsOf(*q, files), (Dirs{{"b", {"b/x.h"}}}));
    EXPECT_EQ(WholeDirs::Changed(*q), std::nullopt);

    // A link under a new name, and a directory that is gone.
    tick();
    ASSERT_TRUE(os::Symlink(at("b/x.h"), at("b/link.h")) == nullptr);
    EXPECT_EQ(WholeDirs::Added(*q), at("b"));
    ASSERT_TRUE(os::RemoveAll(at("b")) == nullptr);
    EXPECT_EQ(WholeDirs::Changed(*q), at("b"));
    EXPECT_EQ(WholeDirs::Added(*q), std::nullopt);
}

// Equal lists have one plan, made once, and a directory is listed once for
// every plan that asks about it.
TEST_F(WholeDirsTest, SANDBOX001_APlanIsMadeOnceForEqualListsAndADirectoryListedOnce) {
    for (const char* f : {"a/x.h", "a/y.h", "b/z.h", "b/other.h"}) file(f);
    WholeDirs w;
    const auto files = paths({"a/x.h", "a/y.h", "b/z.h"});
    auto p = w.Plan(above(), files);
    EXPECT_EQ(w.Made(), 1u);
    const std::size_t listed = w.Listed();
    EXPECT_EQ(w.Plan(above(), paths({"a/x.h", "a/y.h", "b/z.h"})), p);
    EXPECT_EQ(w.Made(), 1u);
    // Another list with the same directories: no directory is listed again.
    const auto more = paths({"a/x.h", "a/y.h", "b/z.h", "b/other.h"});
    auto q = w.Plan(above(), more);
    EXPECT_NE(q, p);
    EXPECT_EQ(w.Made(), 2u);
    EXPECT_EQ(w.Listed(), listed);
    ASSERT_EQ(q->dirs.size(), 1u);
    EXPECT_EQ(q->dirs[0].path, ws);
}

}  // namespace
