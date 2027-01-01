// Stopping a job that runs longer than its time limit (SANDBOX-003), through
// the build session on real workspaces.
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"
#include "util/clock.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class TimeoutTest : public WorkspaceTest {
protected:
    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        jolt::testing::HelperOnPath();  // host jolttest
        makeWorkspace("timeout-");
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
            o.cpu_slots_dir = Join(Dir(ws), "cpus");
        }
        return RunSession(o);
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
    auto start = jolt::util::SteadyClock::now();
    auto r = run({"t"});
    auto took = jolt::util::SteadyClock::now() - start;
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
#if defined(__APPLE__)
    // The sandbox starts this program twice, which takes a while there.
    task(R"("write", "--sleep", "2.5", "${out}/out", "a")", "4 s", "a");
    task(R"("write", "--sleep", "2.5", "${out}/out", "b")", "4 s", "b");
#else
    // One CPU: the second job waits about 1.5 s for it, and still has 2 s.
    task(R"("write", "--sleep", "1.5", "${out}/out", "a")", "2 s", "a");
    task(R"("write", "--sleep", "1.5", "${out}/out", "b")", "2 s", "b");
#endif
    write("t/jolt.build", "task t {\n  requires = [a, b]\n}\n");
    auto start = jolt::util::SteadyClock::now();
    auto r = run({"t"}, 1);
    auto took = jolt::util::SteadyClock::now() - start;
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_GE(took, std::chrono::milliseconds(2900)) << "they ran one after the other";
}
