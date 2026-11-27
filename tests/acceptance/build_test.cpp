// End-to-end tests of jolt build, run in-process on real workspaces: the
// scenarios that jolt build can already carry out.
#include "cli/main.hpp"
#include "engine/session.hpp"

#include <gopp/bytes.hpp>

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace {

class BuildTest : public ::testing::Test {
protected:
    fs::path ws;
    gopp::bytes::Buffer out, err;

    void SetUp() override {
        ws = fs::temp_directory_path() / ("jolt-build-" + std::to_string(::getpid()) + "-" +
                                          ::testing::UnitTest::GetInstance()->current_test_info()->name()) / "ws";
        fs::remove_all(ws.parent_path());
        fs::create_directories(ws);
        write("jolt.workspace", "workspace {\n}\n");
    }
    void TearDown() override { fs::remove_all(ws.parent_path()); }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    int build(std::vector<std::string> args = {}, fs::path cwd = {}) {
        out = gopp::bytes::Buffer();
        err = gopp::bytes::Buffer();
        args.insert(args.begin(), "build");
        return jolt::cli::Main(args, cwd.empty() ? ws : cwd, out, err);
    }
    std::string errors() { return err.String().str(); }
};

}  // namespace

TEST_F(BuildTest, DSL001_S01_WellFormedRecipeParses) {
    write("app/jolt.build", "# The application\ntask app {\n  sources = [\"main.cpp\"]\n  defines = { LEVEL = \"2\" }\n}\n");
    jolt::engine::SessionOptions o;
    o.cwd = ws;
    o.requests = {"app"};
    o.cache_dir = ws.parent_path() / "cache";
    auto r = jolt::engine::RunSession(o);
    bool parsed = false;
    for (const auto& j : r.jobs) {
        if (j.kind == "parse" && j.name == "app/jolt.build") parsed = j.state == jolt::engine::State::succeeded;
    }
    // No syntax error. (Evaluating it is another matter: no rule declares sources, DSL-008.)
    EXPECT_TRUE(parsed);
}

TEST_F(BuildTest, DSL001_S02_SyntaxErrorNamesFileLineColumn) {
    write("app/jolt.build", "task app {\n  # sources\n  sources = [\"main.cpp\"\n  defines = []\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:3:24: expected"), std::string::npos) << errors();
    EXPECT_NE(errors().find("\"]\""), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL001_S03_SyntaxErrorsFromSeveralRecipesAreReportedTogether) {
    write("a/jolt.build", "task a {\n  x = [\n}\n");
    write("b/jolt.build", "task b {\n  y = (\n}\n");
    EXPECT_EQ(build(), 1);
    EXPECT_NE(errors().find("a/jolt.build:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("b/jolt.build:"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL001_S04_RuleMayNotBeDefinedInRecipe) {
    write("app/jolt.build", "task app {\n}\n\n\n\n\nrule mine {\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:7:"), std::string::npos) << errors();
    EXPECT_NE(errors().find(".rules file"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL001_S05_TwoStatementsOnOneLineAreAnError) {
    write("app/jolt.build", "task app {\n  sources = [\"main.cpp\"]  defines = [\"X\"]\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:2:27:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("its own line"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL017_S02_UnformattedRecipeFailsTheBuild) {
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires=[lib]\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:3:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("jolt fmt"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL017_UnformattedRulesFileFailsTheBuild) {
    write("jolt.workspace", "workspace {\n  rules = \"build/rules\"\n}\n");
    write("build/rules/x.rules", "rule  x {\n}\n");
    EXPECT_EQ(build(), 1);
    EXPECT_NE(errors().find("build/rules/x.rules:1:"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL017_UnformattedWorkspaceFileFailsTheBuild) {
    write("jolt.workspace", "workspace  {\n}\n");
    EXPECT_EQ(build(), 1);
    EXPECT_NE(errors().find("jolt.workspace:1:"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL011_S01_ExcludedDirectoriesAreNotDiscovered) {
    write("jolt.workspace", "workspace {\n  exclude = [\"third_party\"]\n}\n");
    write("third_party/zlib/jolt.build", "this is not a recipe\n");
    build();
    EXPECT_EQ(errors().find("third_party"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL011_S03_ClearTextAddressIsRejected) {
    write("jolt.workspace", "workspace {\n  cache { url = \"http://cache.example:9090\" }\n}\n");
    EXPECT_EQ(build(), 1);
    EXPECT_NE(errors().find("http://cache.example:9090"), std::string::npos) << errors();
}

TEST_F(BuildTest, ENGINE001_S03_RunningOutsideAnyWorkspaceFails) {
    fs::path elsewhere = ws.parent_path() / "elsewhere";
    fs::create_directories(elsewhere);
    EXPECT_EQ(build({}, elsewhere), 2);
    EXPECT_NE(errors().find("no jolt.workspace found in"), std::string::npos) << errors();
}

TEST_F(BuildTest, ENGINE003_S12_ErrorBeforeTheBuildStartsExitsWith2) {
    fs::path elsewhere = ws.parent_path() / "elsewhere";
    fs::create_directories(elsewhere);
    EXPECT_EQ(build({}, elsewhere), 2);
}

