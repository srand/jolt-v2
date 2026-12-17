// End-to-end tests of a job's stderr on the client's stderr, in red on a
// terminal (ENGINE-006 rules 7, 8, 15, 16 and 28).
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <format>
#include <string>
#include <utility>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;
using jolt::sandbox::OutputPart;

namespace {

// fail: gcc's error on stderr, and exit 1; say: one on stdout, two on
// stderr and three on stdout, 100 ms apart.
const char* rules = R"(host sh
host jolttest

rule fail {
  use host.sh
  job {
    outputs = ["a.o"]
    run     = ["${host.sh}", "-c", "echo \"a.c:3:1: error: expected ';'\" >&2; exit 1"]
  }
  export archive { files = outputs("") }
}

rule say {
  use host.jolttest
  job {
    outputs = ["x"]
    run     = ["${host.jolttest}", "__jolt-test", "say", "out:one", "err:two", "out:three", "file:${out}/x"]
  }
  export out { files = outputs("") }
}
)";

// Writers that record, in one sequence, what goes to out and to err; out
// and err may be the same writer, as one terminal.
struct Streams {
    struct Side : gopp::io::Writer {
        Streams* s;
        bool err;
        Side(Streams* s, bool err) : s(s), err(err) {}
        std::pair<gopp::isize, gopp::error> Write(std::span<const gopp::byte> p) override {
            std::lock_guard g(s->mu);
            s->calls.emplace_back(err, std::string(reinterpret_cast<const char*>(p.data()), p.size()));
            return {static_cast<gopp::isize>(p.size()), nullptr};
        }
    };
    gopp::sync::Mutex mu;
    std::vector<std::pair<bool, std::string>> calls;  // (on err, bytes)
    Side out{this, false}, err{this, true};
    std::string of(bool onErr) {
        std::lock_guard g(mu);
        std::string t;
        for (const auto& [e, b] : calls) {
            if (e == onErr) t += b;
        }
        return t;
    }
    std::string all() {
        std::lock_guard g(mu);
        std::string t;
        for (const auto& c : calls) t += c.second;
        return t;
    }
};

class StderrTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        HelperOnPath();  // host jolttest
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "stderr-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n  use rule.fail\n}\n");
        WriteFile(Join(ws, "s/jolt.build"), "task s {\n  use rule.say\n}\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    // jolt build on the command line, stdout a terminal 80 columns wide
    // (columns; 0 if it isn't one); stderr a terminal if errTerminal. The
    // default local cache: a salt of its own makes the jobs run.
    int cli(const std::string& request, gopp::io::Writer& out, gopp::io::Writer& err, bool errTerminal, std::vector<std::string> flags = {},
            std::size_t columns = 80) {
        std::string salt = std::format("stderr-{}-{}-{}", gopp::os::Getpid(), ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                                       gopp::time::Now().UnixNano());
        std::vector<std::string> args{"build"};
        args.insert(args.end(), flags.begin(), flags.end());
        args.insert(args.end(), {"--salt", salt, request});
        return jolt::cli::Main(std::move(args), ws, out, err, columns, false, {}, errTerminal);
    }
};

const std::string gccError = "a.c:3:1: error: expected ';'";

// A line of the output window (ENGINE-006 rule 29): the job's name, then
// its output.
const std::string failWindow = "lib@linux-amd64-gcc job a.o: ";

// Whether every occurrence of text in out follows the window prefix: it is
// then only ever a window line, which the live region erases.
bool onlyInTheWindow(const std::string& out, const std::string& text, const std::string& prefix) {
    for (std::size_t at = out.find(text); at != std::string::npos; at = out.find(text, at + 1)) {
        if (at < prefix.size() || out.compare(at - prefix.size(), prefix.size(), prefix) != 0) return false;
    }
    return true;
}

}  // namespace

TEST_F(StderrTest, ENGINE006_S34_ACommandsStderrIsPrintedInRedOnTheClientsStderrWhenThatIsATerminal) {
    Streams s;
    EXPECT_EQ(cli("lib", s.out, s.err, true), 1);
    const std::string out = s.of(false), err = s.of(true);
    EXPECT_NE(out.find("failed lib@linux-amd64-gcc job a.o ("), std::string::npos) << out;
    EXPECT_TRUE(onlyInTheWindow(out, gccError, failWindow)) << out;
    EXPECT_NE(err.find("\x1b[31m" + gccError + "\x1b[0m\n"), std::string::npos) << err;
    // Right after the job's line: the write on stderr that follows the
    // write of the line.
    std::lock_guard g(s.mu);
    std::size_t line = s.calls.size();
    for (std::size_t k = 0; k < s.calls.size(); ++k) {
        if (!s.calls[k].first && s.calls[k].second.find("failed lib@linux-amd64-gcc job a.o (") != std::string::npos) line = k;
    }
    ASSERT_LT(line + 1, s.calls.size());
    EXPECT_EQ(s.calls[line + 1], std::pair(true, "\x1b[31m" + gccError + "\x1b[0m\n"));
}

TEST_F(StderrTest, ENGINE006_S35_ACommandsStderrHasNoEscapeCodesWhenTheClientsStderrIsntATerminal) {
    Streams s;
    EXPECT_EQ(cli("lib", s.out, s.err, false), 1);
    const std::string out = s.of(false), err = s.of(true);
    EXPECT_NE(err.find(gccError + "\n"), std::string::npos) << err;
    EXPECT_EQ(err.find('\x1b'), std::string::npos) << err;
    EXPECT_NE(out.find("failed lib@linux-amd64-gcc job a.o ("), std::string::npos) << out;
    EXPECT_TRUE(onlyInTheWindow(out, gccError, failWindow)) << out;
}

TEST_F(StderrTest, ENGINE006_S36_NoColorTurnsTheRedOff) {
    gopp::os::Setenv("NO_COLOR", "1");
    Streams s;
    int code = cli("lib", s.out, s.err, true);
    gopp::os::Unsetenv("NO_COLOR");
    EXPECT_EQ(code, 1);
    const std::string err = s.of(true);
    EXPECT_NE(err.find(gccError + "\n"), std::string::npos) << err;
    EXPECT_EQ(err.find('\x1b'), std::string::npos) << err;
}

TEST_F(StderrTest, ENGINE006_NoColorSetToNothingKeepsTheRed) {
    gopp::os::Setenv("NO_COLOR", "");
    Streams s;
    int code = cli("lib", s.out, s.err, true);
    gopp::os::Unsetenv("NO_COLOR");
    EXPECT_EQ(code, 1);
    EXPECT_NE(s.of(true).find("\x1b[31m" + gccError + "\x1b[0m\n"), std::string::npos) << s.of(true);
}

TEST_F(StderrTest, ENGINE006_S38_AJobsStdoutAndStderrAreShownInTheOrderTheyArrivedWithoutTheRedInTheLogs) {
    // One terminal for stdout and stderr.
    Streams s;
    ASSERT_EQ(cli("s", s.out, s.out, true), 0) << s.all();
    const std::string shown = s.all();
    const std::size_t line = shown.find("succeeded s@linux-amd64-gcc job x (");
    // stdout in grey, stderr in red (ENGINE-006 rule 28).
    const std::size_t one = shown.find("\x1b[90mone\x1b[0m\n", line), two = shown.find("\x1b[31mtwo\x1b[0m\n", line),
                      three = shown.find("\x1b[90mthree\x1b[0m\n", line);
    ASSERT_NE(line, std::string::npos) << shown;
    ASSERT_NE(one, std::string::npos) << shown;
    ASSERT_NE(two, std::string::npos) << shown;
    ASSERT_NE(three, std::string::npos) << shown;
    EXPECT_LT(one, two) << shown;
    EXPECT_LT(two, three) << shown;
    // The job's log file and jolt.log, without escape codes.
    const std::string id = ReadLines(Join(ws, ".jolt/log/latest")).at(0);
    const std::string dir = Join(ws, ".jolt/log", id);
    std::string jobLog;
    for (const auto& rel : WalkTree(dir)) {
        if (rel.ends_with(".log") && rel != "jolt.log") jobLog = ReadFile(Join(dir, rel));
    }
    EXPECT_EQ(jobLog, "one\ntwo\nthree\n");
    const std::string joltLog = ReadFile(Join(dir, "jolt.log"));
    EXPECT_NE(joltLog.find("one\ntwo\nthree\n"), std::string::npos) << joltLog;
    EXPECT_EQ(joltLog.find('\x1b'), std::string::npos) << joltLog;
}

TEST_F(StderrTest, ENGINE006_S38_TheSessionGetsEachPartOnItsStreamInTheOrderTheyArrived) {
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"s"};
    o.cache_dir = cache;
    o.run_jobs = true;
    gopp::sync::Mutex mu;
    std::string printed;
    std::vector<std::pair<std::string, std::vector<OutputPart>>> jobs;
    o.print = [&](const std::string& t) {
        std::lock_guard g(mu);
        printed += t;
    };
    o.print_job = [&](const std::string& line, const std::vector<OutputPart>& output) {
        std::lock_guard g(mu);
        jobs.emplace_back(line, output);
    };
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << printed;
    ASSERT_EQ(jobs.size(), 1u) << printed;
    EXPECT_TRUE(jobs[0].first.starts_with("succeeded s@linux-amd64-gcc job x (")) << jobs[0].first;
    EXPECT_EQ(jobs[0].second, (std::vector<OutputPart>{{"one\n", false}, {"two\n", true}, {"three\n", false}}));
    // Not printed a second time through print.
    EXPECT_EQ(printed.find("one\n"), std::string::npos) << printed;
}

TEST_F(StderrTest, ENGINE006_S47_MuteHidesASucceededJobsOutputAndTheWindowThroughTheCommandLine) {
    const std::string window = "s@linux-amd64-gcc job x: ";
    {
        Streams s;
        ASSERT_EQ(cli("s", s.out, s.out, true, {"-m"}), 0) << s.all();
        const std::string shown = s.all();
        const std::size_t line = shown.find("succeeded s@linux-amd64-gcc job x (");
        ASSERT_NE(line, std::string::npos) << shown;
        EXPECT_EQ(shown.find("one\n", line), std::string::npos) << shown;
        EXPECT_EQ(shown.find(window), std::string::npos) << shown;
    }
    {
        // The window is disabled for now (ENGINE-006 rule 29): none on a
        // terminal either.
        Streams s;
        ASSERT_EQ(cli("s", s.out, s.out, true), 0) << s.all();
        EXPECT_EQ(s.all().find(window), std::string::npos) << s.all();
    }
    {
        // Not a terminal: no window.
        Streams s;
        ASSERT_EQ(cli("s", s.out, s.out, false, {}, 0), 0) << s.all();
        EXPECT_EQ(s.all().find(window), std::string::npos) << s.all();
        EXPECT_NE(s.all().find("one\n"), std::string::npos) << s.all();
    }
}
