// What a session calls an error in the recipes, whatever its exit code
// (ENGINE-017 rule 7): after one, jolt monitor keeps watching, with the
// inputs of the last build whose evaluation succeeded. Through the
// session's API, evaluating without running jobs. A remote include that
// can't be fetched is in tests/acceptance/remote_include_test.cpp.
#include "engine/session.hpp"
#include "files/paths.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt::engine;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

class RecipeErrorTest : public ::testing::Test {
protected:
    std::string ws;

    void SetUp() override {
        ws = filepath::Join(os::TempDir(),
                            "jolt-recipe-error-" + std::to_string(os::Getpid()) + "-" +
                                ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                            "ws")
                 .str();
        os::RemoveAll(filepath::Dir(ws));
        os::MkdirAll(ws, 0777);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc14"
}
)");
        write("rules/r.rules", R"(toolchain gcc14 : gcc { version = "14" }

rule objs {
  job {
    outputs = ["src/a.o"]
    run     = ["cc"]
  }
}
)");
        write("lib/jolt.build", "task lib {\n  use rule.objs\n}\n");
    }
    void TearDown() override { os::RemoveAll(filepath::Dir(ws)); }

    void write(const std::string& rel, const std::string& text) {
        std::string p = filepath::Join(ws, rel).str();
        os::MkdirAll(filepath::Dir(p), 0777);
        os::WriteFile(p, text, 0666);
    }

    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.run_jobs = false;
        o.logs = false;
        o.cache_dir = filepath::Join(filepath::Dir(ws), "cache").str();
        return RunSession(o);
    }

    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
};

TEST_F(RecipeErrorTest, ENGINE017_Rule7_ABuildWithoutErrorsIsNoRecipeError) {
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(r.recipe_error);
}

TEST_F(RecipeErrorTest, ENGINE017_Rule7_AnErrorInJoltWorkspaceIsARecipeErrorWithExitCode2) {
    write("jolt.workspace", "workspace {\n  default_config = = linux-amd64-gcc\n}\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_TRUE(r.recipe_error) << errors(r);
}

TEST_F(RecipeErrorTest, ENGINE017_Rule7_ASyntaxErrorInARecipeIsARecipeErrorWithExitCode1) {
    write("lib/jolt.build", "task lib {\n  use = = rule.objs\n}\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_NE(errors(r).find("lib/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.recipe_error) << errors(r);
}

TEST_F(RecipeErrorTest, ENGINE017_Rule7_ABrokenRulesFileIsARecipeErrorWithExitCode1) {
    write("rules/r.rules", "toolchain gcc14 : gcc { version = = \"14\" }\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_NE(errors(r).find("rules/r.rules:1:"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.recipe_error) << errors(r);
}

TEST_F(RecipeErrorTest, ENGINE017_Rule7_ABrokenClassesFileIsARecipeErrorWithExitCode1) {
    write("rules/c.classes", "class = =\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_NE(errors(r).find("rules/c.classes:1:"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.recipe_error) << errors(r);
}

TEST_F(RecipeErrorTest, ENGINE017_Rule7_AnErrorInATasksRecipeIsARecipeError) {
    write("lib/jolt.build", "task lib {\n  use rule.no_such_rule\n}\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_NE(errors(r).find("no_such_rule"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.recipe_error) << errors(r);
}

TEST_F(RecipeErrorTest, ENGINE017_Rule7_AnErrorOfTheCommandLineIsNoRecipeError) {
    // A -d that isn't valid (DSL-004, ENGINE-003 rule 13).
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"lib"};
    o.defaults = {{"-d", "lib"}};
    o.run_jobs = false;
    o.logs = false;
    o.cache_dir = filepath::Join(filepath::Dir(ws), "cache").str();
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_FALSE(r.recipe_error) << errors(r);
}

}  // namespace
