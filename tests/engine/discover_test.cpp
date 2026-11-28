// Tests of finding the workspace and discovering its recipes (ENGINE-001),
// on real directories.
#include "engine/discover.hpp"

#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

class DiscoverTest : public ::testing::Test {
protected:
    fs::path ws;

    void SetUp() override {
        ws = fs::temp_directory_path() / ("jolt-discover-" + std::to_string(::getpid()) + "-" +
                                          ::testing::UnitTest::GetInstance()->current_test_info()->name()) / "ws";
        fs::remove_all(ws.parent_path());
        fs::create_directories(ws);
        file("jolt.workspace");
        file("app/jolt.build");
        file("lib/jolt.build");
    }
    void TearDown() override {
        std::error_code ec;
        fs::permissions(ws / "secret", fs::perms::owner_all, ec);
        fs::remove_all(ws.parent_path());
    }

    void file(const std::string& rel) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel) << "";
    }

    struct Result {
        std::vector<std::string> recipes;  // sorted
        Report report;
    };

    Result discover(std::set<std::string> exclude = {}, std::function<void(const std::string&)> before = {}) {
        Build b;
        auto found = std::make_shared<std::vector<std::string>>();
        auto mu = std::make_shared<std::mutex>();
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
    ASSERT_TRUE(std::holds_alternative<fs::path>(root));
    EXPECT_EQ(std::get<fs::path>(root), ws);
    EXPECT_EQ(discover().recipes, both);
}

TEST_F(DiscoverTest, ENGINE001_S02_FromASubdirectoryFindsTheEnclosingWorkspace) {
    fs::create_directories(ws / "lib/src/detail");
    auto root = FindWorkspace(ws / "lib/src/detail", "ws/lib/src/detail");
    ASSERT_TRUE(std::holds_alternative<fs::path>(root));
    EXPECT_EQ(std::get<fs::path>(root), ws);
}

TEST_F(DiscoverTest, ENGINE001_S03_OutsideAnyWorkspaceFails) {
    fs::path elsewhere = ws.parent_path() / "elsewhere";
    fs::create_directories(elsewhere);
    auto r = FindWorkspace(elsewhere, "elsewhere");
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "no jolt.workspace found in elsewhere or any parent directory");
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
    fs::create_directory_symlink(ws / "app", ws / "linked");
    fs::create_directories(ws / "tool");
    fs::create_symlink(ws / "app/jolt.build", ws / "tool/jolt.build");
    EXPECT_EQ(discover().recipes, both);
}

TEST_F(DiscoverTest, ENGINE001_S07_HiddenDirectoriesAreNotWalked) {
    file(".cache/jolt.build");
    EXPECT_EQ(discover().recipes, both);
}

TEST_F(DiscoverTest, ENGINE001_S08_UnreadableDirectoryFailsTheBuild) {
    if (::geteuid() == 0) GTEST_SKIP() << "root can read any directory";
    file("secret/x/jolt.build");
    fs::permissions(ws / "secret", fs::perms::none);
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
    fs::create_directories(ws / "huge");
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
    std::mutex mu;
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
