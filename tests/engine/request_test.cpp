// The syntax of a build request that names one job by its output
// (ENGINE-010): <task>[:<param>=<value>...][@<config>][:<output>], through
// the session's API, evaluating without running jobs.
#include "engine/session.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

class RequestTest : public ::testing::Test {
protected:
    fs::path ws;

    void SetUp() override {
        ws = fs::temp_directory_path() / ("jolt-request-" + std::to_string(::getpid()) + "-" +
                                          ::testing::UnitTest::GetInstance()->current_test_info()->name()) / "ws";
        fs::remove_all(ws.parent_path());
        fs::create_directories(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc14"
}
config linux-arm64-gcc {
  os        = "linux"
  arch      = "arm64"
  toolchain = "gcc14"
}
)");
        write("rules/r.rules", R"(toolchain gcc14 : gcc { version = "14" }

rule objs {
  job {
    outputs = ["src/a.o"]
    run     = ["cc"]
  }
  job {
    outputs = ["src/b.o", "src/b.d"]
    run     = ["cc"]
  }
}
)");
        write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  use rule.objs\n}\n");
    }
    void TearDown() override { fs::remove_all(ws.parent_path()); }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }

    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.run_jobs = false;
        o.logs = false;
        o.cache_dir = ws.parent_path() / "cache";
        return RunSession(o);
    }

    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }

    static std::vector<std::string> names(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) out.push_back(i.name);
        return out;
    }
};

}  // namespace

TEST_F(RequestTest, ENGINE010_AnOutputFollowsTheTaskItsParametersAndItsConfiguration) {
    auto r = run({"lib:debug=true@linux-arm64-gcc:src/a.o"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), std::vector<std::string>{"lib:debug=true@linux-arm64-gcc"});
}

TEST_F(RequestTest, ENGINE010_AnOutputMayFollowTheTaskDirectly) {
    auto r = run({"lib:src/b.o"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), std::vector<std::string>{"lib:debug=false@linux-amd64-gcc"});
}

TEST_F(RequestTest, ENGINE010_AnyDeclaredOutputOfAJobNamesIt) {
    auto r = run({"lib:src/b.d"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
}

TEST_F(RequestTest, ENGINE010_ALastPartWithAnEqualsSignIsABindingNotAnOutput) {
    auto r = run({"lib:debug=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), std::vector<std::string>{"lib:debug=true@linux-amd64-gcc"});
    auto u = run({"lib:src=a.o"});
    EXPECT_EQ(u.exit_code, 1);
    EXPECT_NE(errors(u).find("has no parameter \"src\""), std::string::npos) << errors(u);
}

TEST_F(RequestTest, ENGINE010_AnOutputNoJobDeclaresIsAnErrorNamingItAndTheInstance) {
    auto r = run({"lib@linux-amd64-gcc:src/c.o"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("no job of the task instance \"lib:debug=false@linux-amd64-gcc\" declares the output \"src/c.o\""),
              std::string::npos)
        << errors(r);
}

TEST_F(RequestTest, ENGINE010_AnEmptyOutputAfterTheColonIsAnError) {
    auto r = run({"lib:"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("a job's output is missing after \":\""), std::string::npos) << errors(r);
}
