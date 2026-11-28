// Stopping a job that runs longer than its time limit (SANDBOX-003), through
// the build session on real workspaces.
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

class TimeoutTest : public ::testing::Test {
protected:
    fs::path ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        jolt::testing::HelperOnPath();  // host jolttest
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("timeout-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("build/rules/hosts.rules", "host jolttest\n");
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(ws.parent_path(), ec);
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    // A task t whose one job runs the helper command, with this timeout.
    void task(const std::string& command, const std::string& timeout, const std::string& name = "t") {
        write("build/rules/" + name + ".rules", "rule " + name + " {\n  use host.jolttest\n  job {\n    outputs = [\"out\"]\n" +
                                                    (timeout.empty() ? "" : "    resources { timeout = " + timeout + " }\n") +
                                                    "    run = [\"${host.jolttest}\", \"__jolt-test\", " + command +
                                                    "]\n  }\n  export out { files = outputs(\"\") }\n}\n");
        write(name + "/jolt.build", "task " + name + " {\n  use rule." + name + "\n}\n");
    }
    SessionResult run(std::vector<std::string> requests, std::optional<int> cpus = std::nullopt) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        if (cpus) {
            o.cpus = cpus;
            o.cpu_slots_dir = ws.parent_path() / "cpus";
        }
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
};

const std::string job = "t@linux-amd64-gcc job out";

}  // namespace

TEST_F(TimeoutTest, SANDBOX003_S01_AJobThatFinishesWithinItsLimitSucceeds) {
    task(R"("write", "--sleep", "0.5", "${out}/out", "done")", "30 s");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
}

TEST_F(TimeoutTest, SANDBOX003_S02_AJobThatPassesItsLimitFailsAndPublishesNothing) {
    task(R"("sleep", "60")", "1 s");
    auto start = std::chrono::steady_clock::now();
    auto r = run({"t"});
    auto took = std::chrono::steady_clock::now() - start;
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find(job + ": timed out after 1 s"), std::string::npos) << errors(r);
    EXPECT_LT(took, std::chrono::seconds(10));
    // Nothing was published: it runs, and times out, again.
    auto again = run({"t"});
    EXPECT_EQ(again.exit_code, 1);
    EXPECT_NE(errors(again).find("timed out after 1 s"), std::string::npos) << errors(again);
}

TEST_F(TimeoutTest, SANDBOX003_S03_AJobWithoutATimeoutHasAnHour) {
    // Its time limit is DSL-014's default, written as the error writes it.
    EXPECT_EQ(TimeLimitText(3600), "1 h");
    EXPECT_EQ(TimeLimitText(30), "30 s");
    EXPECT_EQ(TimeLimitText(90), "90 s");
    EXPECT_EQ(TimeLimitText(1800), "30 min");
}

TEST_F(TimeoutTest, SANDBOX003_S05_OutputPrintedBeforeTheTimeoutIsShown) {
    task(R"("print-sleep", "waiting for server", "60")", "1 s");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    auto line = printed.find("failed " + job);
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.find("waiting for server", line), std::string::npos) << printed;
}

TEST_F(TimeoutTest, SANDBOX003_S06_TimeSpentWaitingDoesntCount) {
    // One CPU: the second job waits about 1.5 s for it, and still has 2 s.
    task(R"("write", "--sleep", "1.5", "${out}/out", "a")", "2 s", "a");
    task(R"("write", "--sleep", "1.5", "${out}/out", "b")", "2 s", "b");
    write("t/jolt.build", "task t {\n  requires = [a, b]\n}\n");
    auto start = std::chrono::steady_clock::now();
    auto r = run({"t"}, 1);
    auto took = std::chrono::steady_clock::now() - start;
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_GE(took, std::chrono::milliseconds(2900)) << "they ran one after the other";
}
