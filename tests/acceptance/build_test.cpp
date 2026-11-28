// End-to-end tests of jolt build, run in-process on real workspaces: the
// scenarios that jolt build can already carry out.
#include "cli/main.hpp"
#include "engine/session.hpp"

#include <gopp/bytes.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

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
    write("app/jolt.build", "# The application\ntask app {\n  cxx.sources = [\"main.cpp\"]\n  cxx.defines = { LEVEL = \"2\" }\n}\n");
    jolt::engine::SessionOptions o;
    o.cwd = ws;
    o.requests = {"app"};
    o.cache_dir = ws.parent_path() / "cache";
    auto r = jolt::engine::RunSession(o);
    bool parsed = false;
    for (const auto& j : r.jobs) {
        if (j.kind == "parse" && j.name == "app/jolt.build") parsed = j.state == jolt::engine::State::succeeded;
    }
    // No syntax error. (Evaluating it is another matter: no rule declares cxx.sources, DSL-008.)
    EXPECT_TRUE(parsed);
}

TEST_F(BuildTest, DSL001_S02_SyntaxErrorNamesFileLineColumn) {
    write("app/jolt.build", "task app {\n  # sources\n  cxx.sources = [\"main.cpp\"\n  cxx.defines = []\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:3:28: expected"), std::string::npos) << errors();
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
    write("app/jolt.build", "task app {\n  cxx.sources = [\"main.cpp\"]  cxx.defines = [\"X\"]\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:2:31:"), std::string::npos) << errors();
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


// ENGINE-013: a bare jolt.
namespace {

class BareJoltTest : public ::testing::Test {
protected:
    fs::path ws;
    gopp::bytes::Buffer out, err;

    void SetUp() override {
        ws = fs::temp_directory_path() / ("jolt-bare-" + std::to_string(::getpid()) + "-" +
                                          ::testing::UnitTest::GetInstance()->current_test_info()->name()) / "ws";
        fs::remove_all(ws.parent_path());
        fs::create_directories(ws);
        write("jolt.workspace", "workspace {\n}\n");
        write("app/jolt.build", "task app {\n}\n");
    }
    void TearDown() override { fs::remove_all(ws.parent_path()); }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    int run(std::vector<std::string> args, fs::path cwd = {}) {
        out = gopp::bytes::Buffer();
        err = gopp::bytes::Buffer();
        return jolt::cli::Main(std::move(args), cwd.empty() ? ws : cwd, out, err);
    }
    std::string help() {
        gopp::bytes::Buffer o, e;
        EXPECT_EQ(jolt::cli::Main({"--help"}, ws.parent_path(), o, e), 0);
        return o.String().str();
    }
};

}  // namespace

TEST_F(BareJoltTest, ENGINE013_S01_ABareJoltBuildsTheTaskNamedDefault) {
    write("jolt.build", "task default {\n  requires = [app]\n}\n");
    EXPECT_EQ(run({}), 0) << err.String().str();
    EXPECT_TRUE(fs::exists(ws / ".jolt/log/latest")) << "no build ran";
    EXPECT_EQ(out.String().str().find("Usage:"), std::string::npos) << out.String().str();
}

TEST_F(BareJoltTest, ENGINE013_S01_TheTaskNamedDefaultIsInstantiated) {
    // What default requires is instantiated, so a missing dependency fails it,
    // as with jolt build (ENGINE-002).
    write("jolt.build", "task default {\n  requires = [missing]\n}\n");
    EXPECT_EQ(run({}), 1);
    std::string bare = err.String().str();
    EXPECT_NE(bare.find("\"missing\""), std::string::npos) << bare;
    EXPECT_EQ(run({"build"}), 1);
    EXPECT_EQ(bare, err.String().str());
}

TEST_F(BareJoltTest, ENGINE013_S02_GlobalFlagsAloneStillBuildTheTaskNamedDefault) {
    write("jolt.build", "task default {\n  requires = [missing]\n}\n");
    // Jobs run in parallel: -v's lines may come in another order.
    auto lines = [](std::string s) {
        std::vector<std::string> v;
        std::istringstream in(s);
        for (std::string l; std::getline(in, l);) v.push_back(l);
        std::sort(v.begin(), v.end());
        return v;
    };
    EXPECT_EQ(run({"-v"}), 1);
    auto bareOut = lines(out.String().str());
    std::string bareErr = err.String().str();
    EXPECT_EQ(run({"build", "-v"}), 1);
    EXPECT_EQ(bareOut, lines(out.String().str()));
    EXPECT_EQ(bareErr, err.String().str());
    EXPECT_NE(bareErr.find("\"missing\""), std::string::npos) << bareErr;
    EXPECT_FALSE(bareOut.empty()) << "-v made no difference";
}

TEST_F(BareJoltTest, ENGINE013_S03_WithoutADefaultTaskABareJoltPrintsTheHelp) {
    fs::create_directories(ws / ".jolt/out/keep");
    EXPECT_EQ(run({}), 0);
    EXPECT_EQ(out.String().str(), help());
    EXPECT_EQ(err.String().str(), "");
    EXPECT_TRUE(fs::exists(ws / ".jolt/out/keep")) << "a bare jolt changed .jolt/out";
    EXPECT_FALSE(fs::exists(ws / ".jolt/log")) << "a bare jolt wrote a log";
}

TEST_F(BareJoltTest, ENGINE013_S03_GlobalFlagsAloneWithoutADefaultTaskPrintTheHelp) {
    EXPECT_EQ(run({"-v"}), 0);
    EXPECT_EQ(out.String().str(), help());
    EXPECT_EQ(err.String().str(), "");
}

TEST_F(BareJoltTest, ENGINE013_ATaskNamedDefaultThatAComponentGeneratesIsBuilt) {
    // Not only task blocks define tasks: a component named default generates
    // one (DSL-010).
    write("jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n");
    write("rules/gen.classes", "class gen {\n  task ${name} {\n    requires = [missing]\n  }\n}\n");
    write("jolt.build", "component default {\n  use class.gen\n}\n");
    EXPECT_EQ(run({}), 1);
    EXPECT_NE(err.String().str().find("\"missing\""), std::string::npos) << err.String().str();
    EXPECT_EQ(out.String().str().find("Usage:"), std::string::npos) << out.String().str();
}

TEST_F(BareJoltTest, ENGINE013_S04_OutsideAWorkspaceABareJoltPrintsTheHelp) {
    fs::path elsewhere = ws.parent_path() / "elsewhere";
    fs::create_directories(elsewhere);
    EXPECT_EQ(run({}, elsewhere), 0);
    EXPECT_EQ(out.String().str(), help());
    EXPECT_EQ(err.String().str(), "");
}

TEST_F(BareJoltTest, ENGINE013_S05_ASyntaxErrorIsReportedNotTheHelp) {
    write("app/jolt.build", "task app {\n  x = 1\n  y = [\n}\n");
    EXPECT_EQ(run({}), 1);
    EXPECT_NE(err.String().str().find("app/jolt.build:"), std::string::npos) << err.String().str();
    EXPECT_EQ(out.String().str().find("Usage:"), std::string::npos) << out.String().str();
}

TEST_F(BareJoltTest, ENGINE013_S05_ADuplicateTaskIsReportedNotTheHelp) {
    write("other/jolt.build", "task app {\n}\n");
    EXPECT_EQ(run({}), 1);
    EXPECT_NE(err.String().str().find("app"), std::string::npos) << err.String().str();
    EXPECT_EQ(out.String().str().find("Usage:"), std::string::npos) << out.String().str();
}

TEST_F(BareJoltTest, ENGINE013_AnyOtherCommandLineIsUnchanged) {
    // An argument that isn't a command is still an unknown command (ADR-0011).
    write("jolt.build", "task default {\n  requires = [app]\n}\n");
    EXPECT_EQ(run({"app"}), 2);
    EXPECT_NE(err.String().str().find("unknown command \"app\""), std::string::npos) << err.String().str();
    EXPECT_FALSE(fs::exists(ws / ".jolt/log")) << "it built";
    // A flag only jolt build accepts is still unknown to jolt.
    EXPECT_EQ(run({"--force"}), 2);
    EXPECT_NE(err.String().str().find("unknown flag"), std::string::npos) << err.String().str();
}
