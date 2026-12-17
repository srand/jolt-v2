// Session artifacts (ENGINE-016): export <name> session { ... }, kept for
// the build whether the job succeeds or fails, never under a fingerprint,
// never read by a job, and placed in .jolt/out. Through the build session
// on real workspaces whose jobs run in sandboxes: a real googletest program,
// lib.tests, run by rule.googletest.run (CXX-007), and a workspace rule
// whose job is the test program's helper.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/chan.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

// The Background of ENGINE-016.
const char* unittests = R"(task unittests {
  requires = [lib.tests]
  use rule.googletest.run
}
)";

std::string testsSource(bool nestedPasses) {
    return std::string(R"(#include <gtest/gtest.h>
TEST(Parser, Empty) {
  EXPECT_EQ(1, 1);
}
TEST(Parser, Nested) {
  EXPECT_TRUE()") + (nestedPasses ? "true" : "false") + R"();
}
int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
)";
}

// A workspace rule whose job writes run.log and exits with status, after
// sleeping for seconds, and keeps the log as the session artifact logs
// (ENGINE-016 S06, S07).
std::string smokeRule(const std::string& status, const std::string& seconds = "0") {
    return R"(rule smoke {
  use host.jolttest
  job {
    outputs = ["run.log"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "--sleep", ")" +
           seconds + R"(", "--exit", ")" + status + R"(", "${out}/run.log", "the smoke test ran"]
  }
  export logs session {
    files = outputs(".log")
  }
}
)";
}

class SessionArtifactsTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    gopp::sync::Mutex printedMu;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        jolt::testing::HelperOnPath();  // host jolttest
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "session-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("build/rules/system.rules", "syslib googletest { libs = [\"gtest\"] }\n");
        write("build/rules/hosts.rules", "host jolttest\n");
        write("lib/jolt.build", R"(task lib.tests {
  use rule.cxx.executable
  requires    = [syslib.googletest]
  cxx.sources = ["tests.cpp"]
}
)");
        write("lib/tests.cpp", testsSource(true));
        write("tests/jolt.build", unittests);
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt", "out", "linux-amd64-gcc", rel); }
    std::string shown() {
        std::lock_guard g(printedMu);
        return printed;
    }

    // Runs the build; interrupt, if given, is told each status and returns
    // how many interrupts to send now.
    SessionResult run(std::vector<std::string> requests, std::function<int(const BuildStatus&)> interrupt = {}) {
        {
            std::lock_guard g(printedMu);
            printed.clear();
        }
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) {
            std::lock_guard g(printedMu);
            printed += s;
        };
        if (interrupt) {
            auto c = gopp::make_chan<int>(16);
            o.interrupts = c;
            o.status = [c, interrupt](const BuildStatus& s) {
                for (int n = interrupt(s); n > 0; --n) c.trySend(1);
            };
        }
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s + r.summary + "\n";
    }
    std::pair<int, std::string> cli(std::vector<std::string> args) {
        gopp::bytes::Buffer o, e;
        int code = jolt::cli::Main(std::move(args), ws, o, e);
        return {code, o.String().str() + e.String().str()};
    }
};

}  // namespace

TEST_F(SessionArtifactsTest, ENGINE016_S01_AFailedTestRunLeavesItsReportInTheSessionArtifactJunit) {
    write("lib/tests.cpp", testsSource(false));
    auto r = run({"unittests"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    const std::string junit = ReadFile(out("unittests/junit/lib.tests.xml"));
    EXPECT_NE(junit.find("name=\"Nested\""), std::string::npos) << junit;
    EXPECT_NE(junit.find("<failure"), std::string::npos) << junit;
    EXPECT_FALSE(Exists(out("unittests/report"))) << "a failed run publishes no report artifact";
}

TEST_F(SessionArtifactsTest, ENGINE016_S02_ASuccessfulRunPlacesBothItsReportAndItsSessionArtifact) {
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << shown();
    EXPECT_TRUE(Exists(out("unittests/report/lib.tests.xml")));
    EXPECT_TRUE(Exists(out("unittests/junit/lib.tests.xml")));
    EXPECT_EQ(ReadFile(out("unittests/junit/lib.tests.xml")), ReadFile(out("unittests/report/lib.tests.xml")));
}

TEST_F(SessionArtifactsTest, ENGINE016_S03_ACacheHitPlacesNoSessionArtifact) {
    ASSERT_EQ(run({"unittests"}).exit_code, 0) << shown();
    ASSERT_TRUE(Exists(out("unittests/junit/lib.tests.xml")));
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << shown();
    EXPECT_EQ(shown().find("googletest.run lib.tests"), std::string::npos) << "the googletest.run job is a cache hit\n" << shown();
    EXPECT_TRUE(Exists(out("unittests/report/lib.tests.xml")));
    EXPECT_FALSE(Exists(out("unittests/junit"))) << "what the earlier build placed is gone";
}

TEST_F(SessionArtifactsTest, ENGINE016_S06_AWorkspaceRuleKeepsAFailedJobsLog) {
    write("build/rules/smoke.rules", smokeRule("1"));
    write("smoke/jolt.build", "task smoke {\n  use rule.smoke\n}\n");
    auto r = run({"smoke"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_EQ(ReadFile(out("smoke/logs/run.log")), "the smoke test ran\n");
    // Never published under a fingerprint: a failed job's artifact isn't in
    // the local cache, and a second build runs the job again.
    auto again = run({"smoke"});
    EXPECT_EQ(again.exit_code, 1);
    EXPECT_NE(shown().find("smoke@linux-amd64-gcc job run.log"), std::string::npos) << shown();
    EXPECT_EQ(ReadFile(out("smoke/logs/run.log")), "the smoke test ran\n");
}

TEST_F(SessionArtifactsTest, ENGINE016_S07_ACancelledJobPlacesNoSessionArtifact) {
    write("build/rules/smoke.rules", smokeRule("0", "60"));
    write("smoke/jolt.build", "task smoke {\n  use rule.smoke\n}\n");
    // An earlier build's log, which this build replaces with none.
    WriteFile(out("smoke/logs/run.log"), "an earlier build\n");
    const std::string job = "smoke@linux-amd64-gcc job run.log";
    auto seen = std::make_shared<int>(-1);
    auto second = std::make_shared<std::optional<std::chrono::steady_clock::time_point>>();
    auto r = run({"smoke"}, [=](const BuildStatus& s) {
        if (*seen < 0) {
            if (s.longest != job) return 0;
            *seen = 0;
            return 1;
        }
        if (++*seen != 2) return 0;
        *second = std::chrono::steady_clock::now();
        return 1;
    });
    // Measured from the second interrupt, not the build's start, which a
    // loaded machine delays: the job's 60 s command was stopped.
    ASSERT_TRUE(second->has_value()) << shown();
    EXPECT_LT(std::chrono::steady_clock::now() - **second, std::chrono::seconds(30)) << "the job was stopped";
    EXPECT_EQ(r.exit_code, 130) << errors(r) << shown();
    EXPECT_FALSE(Exists(out("smoke/logs"))) << ReadFile(out("smoke/logs/run.log"));
}

TEST_F(SessionArtifactsTest, ENGINE016_S08_NoJobReadsASessionArtifact) {
    write("build/rules/smoke.rules", smokeRule("0") + R"(rule consume {
  param src: path
  use host.jolttest
  job {
    inputs  = [src]
    outputs = ["out"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", src, "${out}/out"]
  }
}
)");
    write("lib/jolt.build", "task lib {\n  use rule.smoke\n}\n\n" + ReadFile(Join(ws, "lib/jolt.build")));
    write("app/jolt.build", R"(task app {
  use rule.consume {
    src = deps.logs.files[0]
  }
  requires = [lib]
}
)");
    auto r = run({"app"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("app/jolt.build:3"), std::string::npos) << e;
    EXPECT_NE(e.find("\"logs\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"app\""), std::string::npos) << e;
    EXPECT_NE(e.find("a session artifact is read only by the client"), std::string::npos) << e;
}

TEST_F(SessionArtifactsTest, ENGINE016_Rule3_ARuleDoesntReadItsOwnSessionArtifactThroughExports) {
    write("build/rules/smoke.rules", R"(rule smoke {
  use host.jolttest
  job {
    outputs = ["run.log"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/run.log", "ran"]
  }
  export logs session {
    files = outputs(".log")
  }
  export copy {
    files = exports.logs.files
  }
}
)");
    write("smoke/jolt.build", "task smoke {\n  use rule.smoke\n}\n");
    auto r = run({"smoke"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("build/rules/smoke.rules:11"), std::string::npos) << e;
    EXPECT_NE(e.find("exports.logs"), std::string::npos) << e;
    EXPECT_NE(e.find("a session artifact is read only by the client"), std::string::npos) << e;
}

TEST_F(SessionArtifactsTest, ENGINE016_Rule1_ExportBlocksThatDisagreeAreAnError) {
    write("build/rules/smoke.rules", smokeRule("0"));
    write("smoke/jolt.build", R"(task smoke {
  use rule.smoke
  export logs {
    files += ["extra.log"]
  }
}
)");
    write("smoke/extra.log", "x\n");
    auto r = run({"smoke"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("smoke/jolt.build:3"), std::string::npos) << e;
    EXPECT_NE(e.find("build/rules/smoke.rules line 7"), std::string::npos) << e;
    EXPECT_NE(e.find("\"logs\""), std::string::npos) << e;
    // A task's block that agrees adds to it.
    write("smoke/jolt.build", R"(task smoke {
  use rule.smoke
  export logs session {
    files += ["extra.log"]
  }
}
)");
    write("build/rules/smoke.rules", smokeRule("1"));
    auto ok = run({"smoke"});
    EXPECT_EQ(ok.exit_code, 1) << errors(ok);
    EXPECT_TRUE(Exists(out("smoke/logs/run.log"))) << errors(ok);
}

TEST_F(SessionArtifactsTest, ENGINE016_Rule8_InspectListsSessionArtifactsMarkedSession) {
    auto [code, text] = cli({"inspect", "unittests"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("  junit  (session)\n    files = "), std::string::npos) << text;
    EXPECT_NE(text.find("  report\n    files = "), std::string::npos) << text;
}
