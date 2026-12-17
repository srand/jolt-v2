// End-to-end tests of the output window and --mute at the session's level
// (ENGINE-006 rules 7, 29 and 31): real jobs, the status the terminal draws
// and the lines the session prints.
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <utility>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;
using jolt::sandbox::OutputPart;

namespace {

// long: two lines 1500 ms apart, then 1500 ms of nothing; say: one and two
// on stdout; warn: a warning on stderr and succeeds; fail: gcc's error on
// stderr, and exit 1.
const char* rules = R"(host sh
host jolttest

rule long {
  use host.sh
  use host.jolttest
  job {
    outputs = ["x"]
    run     = ["${host.sh}", "-c", "\"$1\" __jolt-test drip 1500 '-- Looking for pthread.h' '-- Looking for pthread.h - found' nonl: && : > \"$2/x\"", "sh", "${host.jolttest}", "${out}"]
  }
  export out { files = outputs("") }
}

rule quiet {
  use host.sh
  use host.jolttest
  job {
    outputs = ["x"]
    run     = ["${host.sh}", "-c", "\"$1\" __jolt-test drip 2500 '-- Configuring done' nonl: && : > \"$2/x\"", "sh", "${host.jolttest}", "${out}"]
  }
  export out { files = outputs("") }
}

rule chatty {
  use host.sh
  use host.jolttest
  job {
    outputs = ["x"]
    run     = ["${host.sh}", "-c", "\"$1\" __jolt-test drip 200 a b c d e f g h i j k l m n o && : > \"$2/x\"", "sh", "${host.jolttest}", "${out}"]
  }
  export out { files = outputs("") }
}

rule say {
  use host.jolttest
  job {
    outputs = ["x"]
    run     = ["${host.jolttest}", "__jolt-test", "say", "out:one", "out:two", "file:${out}/x"]
  }
  export out { files = outputs("") }
}

rule warn {
  use host.jolttest
  job {
    outputs = ["x"]
    run     = ["${host.jolttest}", "__jolt-test", "say", "err:a.c:1:1: warning: unused", "file:${out}/x"]
  }
  export out { files = outputs("") }
}

rule fail {
  use host.sh
  job {
    outputs = ["a.o"]
    run     = ["${host.sh}", "-c", "echo \"b.c:3:1: error: expected ';'\" >&2; exit 1"]
  }
  export archive { files = outputs("") }
}
)";

class OutputTest : public ::testing::Test {
protected:
    std::string ws, cache;
    gopp::sync::Mutex mu;
    std::string printed;
    std::vector<std::pair<std::string, std::vector<OutputPart>>> jobs;  // print_job's calls
    std::vector<std::vector<std::string>> windows;                       // each status's window
    // Called with each status, under mu, after it is recorded.
    std::function<void(const BuildStatus&)> onStatus;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        HelperOnPath();  // host jolttest
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "output-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        WriteFile(Join(ws, "jolt.workspace"), R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        WriteFile(Join(ws, "build/rules/test.rules"), rules);
        WriteFile(Join(ws, "long/jolt.build"), "task long {\n  use rule.long\n}\n");
        WriteFile(Join(ws, "quiet/jolt.build"), "task quiet {\n  use rule.quiet\n}\n");
        WriteFile(Join(ws, "chatty/jolt.build"), "task chatty {\n  use rule.chatty\n}\n");
        WriteFile(Join(ws, "app/jolt.build"), "task app {\n  use rule.say\n}\n");
        WriteFile(Join(ws, "warn/jolt.build"), "task warn {\n  use rule.warn\n}\n");
        WriteFile(Join(ws, "bad/jolt.build"), "task bad {\n  use rule.fail\n}\n");
    }
    void TearDown() override {
        if (!ws.empty()) RemoveAll(Dir(ws));
    }

    // The build's options: what it prints, its jobs' lines and every
    // status's window are recorded.
    SessionOptions options(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& t) {
            std::lock_guard g(mu);
            printed += t;
        };
        o.print_job = [this](const std::string& line, const std::vector<OutputPart>& output) {
            std::lock_guard g(mu);
            jobs.emplace_back(line, output);
        };
        o.status = [this](const BuildStatus& s) {
            std::lock_guard g(mu);
            windows.push_back(s.window);
            if (onStatus) onStatus(s);
        };
        return o;
    }
    // The build's log directory.
    std::string logDir() { return Join(ws, ".jolt/log", ReadLines(Join(ws, ".jolt/log/latest")).at(0)); }
};

std::string errors(const SessionResult& r) {
    std::string s;
    for (const auto& e : r.errors) s += e + "\n";
    return s;
}

std::string joined(const std::vector<OutputPart>& parts) {
    std::string t;
    for (const auto& p : parts) t += p.data;
    return t;
}

}  // namespace

TEST_F(OutputTest, ENGINE006_S41_ALongJobsOutputIsInTheWindowWhileItRuns) {
    auto o = options({"long"});
    o.window = true;
    const std::string job = "long@linux-amd64-gcc job x";
    const std::vector<std::string> expected = {job + ": -- Looking for pthread.h", job + ": -- Looking for pthread.h - found"};
    bool seen = false;
    onStatus = [&](const BuildStatus& s) {
        // No line naming the job printed yet.
        if (s.window == expected && jobs.empty() && printed.find(job) == std::string::npos) seen = true;
    };
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(seen) << printed;
    ASSERT_EQ(jobs.size(), 1u) << printed;
    EXPECT_TRUE(jobs[0].first.starts_with("succeeded " + job + " (")) << jobs[0].first;
    EXPECT_EQ(joined(jobs[0].second), "-- Looking for pthread.h\n-- Looking for pthread.h - found\n");
    // The window is in no log: no line starts with the job's name and ": "
    // (the debug level's lookup line starts with "lookup ").
    const std::string joltLog = ReadFile(Join(logDir(), "jolt.log"));
    EXPECT_EQ(joltLog.find("\n" + job + ": "), std::string::npos) << joltLog;
    EXPECT_FALSE(joltLog.starts_with(job + ": ")) << joltLog;
}

TEST_F(OutputTest, ENGINE006_S45_AFinishedJobsOutputIsPrintedInOnePieceAndNotInJoltLog) {
    auto o = options({"app"});
    o.window = true;
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_EQ(jobs.size(), 1u) << printed;
    EXPECT_TRUE(jobs[0].first.starts_with("succeeded app@linux-amd64-gcc job x (")) << jobs[0].first;
    EXPECT_EQ(joined(jobs[0].second), "one\ntwo\n");
    for (const auto& p : jobs[0].second) EXPECT_FALSE(p.to_stderr) << p.data;
    const std::string joltLog = ReadFile(Join(logDir(), "jolt.log"));
    EXPECT_NE(joltLog.find("one\ntwo\n"), std::string::npos) << joltLog;
    EXPECT_EQ(joltLog.find("\napp@linux-amd64-gcc job x: "), std::string::npos) << joltLog;
    EXPECT_FALSE(joltLog.starts_with("app@linux-amd64-gcc job x: ")) << joltLog;
}

TEST_F(OutputTest, ENGINE006_S47_WithMuteOnlyAFailedJobsOutputIsPrinted) {
    auto o = options({"warn", "bad"});
    o.keep_going = true;
    o.mute = true;
    o.window = true;  // --mute shows no window, whatever the terminal
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 1) << errors(r) << printed;
    for (const auto& w : windows) EXPECT_TRUE(w.empty()) << w.front();
    ASSERT_EQ(jobs.size(), 2u) << printed;
    for (const auto& [line, parts] : jobs) {
        if (line.starts_with("succeeded warn@linux-amd64-gcc job x (")) {
            EXPECT_TRUE(parts.empty()) << joined(parts);
        } else {
            EXPECT_TRUE(line.starts_with("failed bad@linux-amd64-gcc job a.o (")) << line;
            EXPECT_EQ(parts, (std::vector<OutputPart>{{"b.c:3:1: error: expected ';'\n", true}}));
        }
    }
    EXPECT_EQ(printed.find("a.c:1:1: warning: unused"), std::string::npos) << printed;
    // The job's log file and jolt.log as without --mute.
    const std::string dir = logDir();
    std::string jobLog;
    for (const auto& rel : WalkTree(dir)) {
        if (rel.ends_with(".log") && rel.find("warn") != std::string::npos) jobLog = ReadFile(Join(dir, rel));
    }
    EXPECT_EQ(jobLog, "a.c:1:1: warning: unused\n");
    const std::string joltLog = ReadFile(Join(dir, "jolt.log"));
    EXPECT_NE(joltLog.find("a.c:1:1: warning: unused\n"), std::string::npos) << joltLog;
}

TEST_F(OutputTest, ENGINE006_WithMuteASucceededJobsLineIsPrintedAloneWithoutPrintJob) {
    auto o = options({"app"});
    o.print_job = {};
    o.mute = true;
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded app@linux-amd64-gcc job x ("), std::string::npos) << printed;
    EXPECT_EQ(printed.find("one\n"), std::string::npos) << printed;
}

TEST_F(OutputTest, ENGINE006_WithoutTheWindowStatusHasNoWindowLines) {
    auto o = options({"long"});
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_FALSE(windows.empty());
    for (const auto& w : windows) EXPECT_TRUE(w.empty()) << w.front();
}

// The lines that start with "running " in text.
static std::vector<std::string> runningLines(const std::string& text) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        if (text.compare(at, 8, "running ") == 0) out.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

TEST_F(OutputTest, ENGINE006_S46_WithoutATerminalASilentJobGetsRunningLines) {
    auto o = options({"quiet"});
    o.print_job = {};
    o.running_lines = true;
    o.running_interval = std::chrono::seconds(1);
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string job = "quiet@linux-amd64-gcc job x";
    auto lines = runningLines(printed);
    ASSERT_GE(lines.size(), 2u) << printed;
    EXPECT_TRUE(lines[0].starts_with("running " + job + " (1.")) << lines[0];
    EXPECT_TRUE(lines[1].starts_with("running " + job + " (2.")) << lines[1];
    const auto done = printed.find("succeeded " + job + " (");
    ASSERT_NE(done, std::string::npos) << printed;
    // No running line after the job's line, and its output directly after it.
    EXPECT_EQ(printed.find("running ", done), std::string::npos) << printed;
    const auto eol = printed.find('\n', done);
    ASSERT_NE(eol, std::string::npos) << printed;
    EXPECT_TRUE(printed.substr(eol + 1).starts_with("-- Configuring done\n")) << printed;
    EXPECT_TRUE(runningLines(ReadFile(Join(logDir(), "jolt.log"))).empty());
}

TEST_F(OutputTest, ENGINE006_S49_OnlyTheSilentJobGetsRunningLines) {
    auto o = options({"chatty", "quiet"});
    o.print_job = {};
    o.running_lines = true;
    o.running_interval = std::chrono::seconds(1);
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto lines = runningLines(printed);
    EXPECT_FALSE(lines.empty()) << printed;
    for (const auto& l : lines) EXPECT_TRUE(l.starts_with("running quiet@linux-amd64-gcc job x (")) << l;
}

TEST_F(OutputTest, DSL026_S07_RunningIntervalZeroTurnsTheLinesOff) {
    const std::string conf = Join(Dir(ws), "client.conf");
    WriteFile(conf, "running_interval = 0 s\n");
    auto o = options({"quiet"});
    o.print_job = {};
    o.client_config = conf;
    o.running_lines = true;
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(runningLines(printed).empty()) << printed;
}

TEST_F(OutputTest, DSL026_S06_ClientConfSetsTheRunningInterval) {
    const std::string conf = Join(Dir(ws), "client.conf");
    WriteFile(conf, "running_interval = 1 s\n");
    auto o = options({"quiet"});
    o.print_job = {};
    o.client_config = conf;
    o.running_lines = true;
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_GE(runningLines(printed).size(), 2u) << printed;
}

TEST(OutputRunningLines, ENGINE006_OnlyJobsThatExecuteCommandsGetRunningLines) {
    EXPECT_TRUE(ExecutesCommands("job"));
    EXPECT_TRUE(ExecutesCommands("cxx.compile"));
    EXPECT_TRUE(ExecutesCommands("oci.run"));
    for (const char* k : {"http", "git", "tree", "archive", "patch", "oci.pull", "oci.push", "googletest.report", "go.modules", "rust.crates"}) {
        EXPECT_FALSE(ExecutesCommands(k)) << k;
    }
}
