// Tests of finding the workspace and discovering its recipes (ENGINE-001),
// on real directories.
#include "engine/discover.hpp"
#include "files/paths.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <mutex>

using namespace jolt::engine;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

class DiscoverTest : public ::testing::Test {
protected:
    std::string ws;

    void SetUp() override {
        ws = filepath::Join(os::TempDir(),
                            "jolt-discover-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                            "ws")
                 .str();
        os::RemoveAll(filepath::Dir(ws));
        os::MkdirAll(ws, 0777);
        file("jolt.workspace");
        file("app/jolt.build");
        file("lib/jolt.build");
    }
    void TearDown() override {
        os::Chmod(at("secret"), 0700);
        os::RemoveAll(filepath::Dir(ws));
    }

    std::string at(std::string_view rel) const { return filepath::Join(ws, rel).str(); }

    void file(const std::string& rel) {
        os::MkdirAll(filepath::Dir(at(rel)), 0777);
        os::WriteFile(at(rel), "", 0666);
    }

    struct Result {
        std::vector<std::string> recipes;  // sorted
        Report report;
    };

    Result discover(std::set<std::string> exclude = {}, std::function<void(const std::string&)> before = {}) {
        Build b;
        auto found = std::make_shared<std::vector<std::string>>();
        auto mu = std::make_shared<gopp::sync::Mutex>();
        DiscoverOptions o;
        o.root = ws;
        o.exclude = std::move(exclude);
        o.on_recipe = [found, mu](JobContext&, const std::string& rel) {
            std::lock_guard lock(*mu);
            found->push_back(rel);
        };
        o.before_listing = std::move(before);
        AddDiscovery(b, o);
        Result r{{}, b.Run()};
        r.recipes = *found;
        std::sort(r.recipes.begin(), r.recipes.end());
        return r;
    }

    const std::vector<std::string> both{"app/jolt.build", "lib/jolt.build"};
};

}  // namespace

TEST_F(DiscoverTest, ENGINE001_S01_FromTheRootFindsEveryRecipe) {
    auto root = FindWorkspace(ws, "ws");
    ASSERT_EQ(root.index(), 0u);
    EXPECT_EQ(std::get<0>(root), ws);
    EXPECT_EQ(discover().recipes, both);
}

TEST_F(DiscoverTest, ENGINE001_S02_FromASubdirectoryFindsTheEnclosingWorkspace) {
    os::MkdirAll(at("lib/src/detail"), 0777);
    auto root = FindWorkspace(at("lib/src/detail"), "ws/lib/src/detail");
    ASSERT_EQ(root.index(), 0u);
    EXPECT_EQ(std::get<0>(root), ws);
}

TEST_F(DiscoverTest, ENGINE001_S03_OutsideAnyWorkspaceFails) {
    std::string elsewhere = filepath::Join(filepath::Dir(ws), "elsewhere").str();
    os::MkdirAll(elsewhere, 0777);
    auto r = FindWorkspace(elsewhere, "elsewhere");
    ASSERT_EQ(r.index(), 1u);
    EXPECT_EQ(std::get<1>(r), "no jolt.workspace found in elsewhere or any parent directory");
}

TEST_F(DiscoverTest, ENGINE001_S04_ExcludedDirectoriesAreNotWalked) {
    file("third_party/zlib/jolt.build");
    file(".jolt/out/jolt.build");
    EXPECT_EQ(discover({"third_party"}).recipes, both);
}

TEST_F(DiscoverTest, ENGINE001_S05_NestedWorkspaceIsNotPartOfTheBuild) {
    file("vendor/jolt.workspace");
    file("vendor/zlib/jolt.build");
    EXPECT_EQ(discover().recipes, both);
}

TEST_F(DiscoverTest, ENGINE001_S06_SymbolicLinksAreNotFollowed) {
    os::Symlink(at("app"), at("linked"));
    os::MkdirAll(at("tool"), 0777);
    os::Symlink(at("app/jolt.build"), at("tool/jolt.build"));
    EXPECT_EQ(discover().recipes, both);
}

TEST_F(DiscoverTest, ENGINE001_S07_HiddenDirectoriesAreNotWalked) {
    file(".cache/jolt.build");
    EXPECT_EQ(discover().recipes, both);
}

TEST_F(DiscoverTest, ENGINE001_S08_UnreadableDirectoryFailsTheBuild) {
    if (os::Geteuid() == 0) GTEST_SKIP() << "root can read any directory";
    file("secret/x/jolt.build");
    os::Chmod(at("secret"), 0);
    auto r = discover();
    EXPECT_FALSE(r.report.succeeded);
    ASSERT_EQ(r.report.failed.size(), 1u);
    EXPECT_NE(r.report.failed[0].error.find("secret"), std::string::npos) << r.report.failed[0].error;
}

TEST_F(DiscoverTest, ENGINE001_S09_RecipeAddedSinceTheLastBuildIsFound) {
    EXPECT_EQ(discover().recipes, both);
    file("tools/jolt.build");
    auto again = discover().recipes;
    EXPECT_NE(std::find(again.begin(), again.end(), "tools/jolt.build"), again.end());
}

TEST_F(DiscoverTest, ENGINE001_S10_ParsingStartsBeforeTheWalkFinishes) {
    os::MkdirAll(at("huge"), 0777);
    std::atomic<bool> huge_done{false};
    std::atomic<bool> app_before_huge{false};
    Build b;
    DiscoverOptions o;
    o.root = ws;
    o.before_listing = [&](const std::string& rel) {
        if (rel == "huge") {
            gopp::time::Sleep(gopp::time::Millisecond * 300);  // a slow listing
            huge_done = true;
        }
    };
    o.on_recipe = [&](JobContext& ctx, const std::string& rel) {
        if (rel != "app/jolt.build") return;
        ctx.build().Add(JobSpec{"parse", rel, {}, [&](JobContext&) -> JobError {
            app_before_huge = !huge_done.load();
            return std::nullopt;
        }});
    };
    AddDiscovery(b, o);
    b.Run();
    EXPECT_TRUE(app_before_huge);
}

// An included workspace's walk starts at its root, reports workspace paths
// and applies its own exclude list; the root's walk doesn't descend into
// it, since it has its own jolt.workspace (DSL-022).
TEST_F(DiscoverTest, DSL022_AnIncludedWorkspacesWalkStartsAtItsRoot) {
    file("third_party/lib/jolt.workspace");
    file("third_party/lib/jolt.build");
    file("third_party/lib/src/jolt.build");
    file("third_party/lib/tests/jolt.build");
    file("third_party/lib/.jolt/x/jolt.build");
    EXPECT_EQ(discover().recipes, both);
    Build b;
    std::vector<std::string> found;
    gopp::sync::Mutex mu;
    DiscoverOptions o;
    o.root = ws;
    o.start = "third_party/lib";
    o.exclude = {"third_party/lib/tests"};
    o.on_recipe = [&](JobContext&, const std::string& rel) {
        std::lock_guard lock(mu);
        found.push_back(rel);
    };
    AddDiscovery(b, o);
    ASSERT_TRUE(b.Run().succeeded);
    std::sort(found.begin(), found.end());
    EXPECT_EQ(found, (std::vector<std::string>{"third_party/lib/jolt.build", "third_party/lib/src/jolt.build"}));
}
