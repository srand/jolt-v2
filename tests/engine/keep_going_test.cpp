// Tests of keep_going and after_failure in the build's job lifecycle
// (ENGINE-018 rules 2, 3 and 8): which jobs the stop after a failure
// spares, and a job that waits for its dependencies whatever their end.
#include "engine/build.hpp"

#include <gopp/runtime.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <string>

using namespace jolt::engine;

namespace {

JobSpec job(std::string name, std::string group, bool keepGoing, bool afterFailure, std::function<JobError(JobContext&)> run = {},
            std::vector<JobId> deps = {}) {
    JobSpec s{"test", std::move(name), std::move(deps), std::move(run)};
    s.group = std::move(group);
    s.keep_going = keepGoing;
    s.after_failure = afterFailure;
    return s;
}

State stateOf(const Build& b, const std::string& name) {
    for (const auto& j : b.Jobs()) {
        if (j.name == name) return j.state;
    }
    ADD_FAILURE() << "no job " << name;
    return State::pending;
}

void sleepMs(int ms) { gopp::time::Sleep(gopp::time::Millisecond * ms); }

// Fails at once.
JobError fails(JobContext&) { return JobError{"shard 1: a test failed"}; }

}  // namespace

// Rule 2: a keep_going job's failure spares the other keep_going jobs of
// its task instance, even those that start after it, and stops the rest.
TEST(ENGINE018, Rule2_AKeepGoingFailureSparesTheKeepGoingJobsOfItsTaskInstance) {
    Build b;
    std::atomic<bool> failed{false};
    JobId s1 = b.Add(job("unittests shard 1", "unittests", true, false, [&](JobContext& c) {
        failed = true;
        return fails(c);
    }));
    // Waits for the failure, then starts the next shard: added after the stop.
    JobId s0 = b.Add(job("unittests shard 0", "unittests", true, false, [&](JobContext& ctx) {
        while (!ctx.build().Stopped()) sleepMs(1);
        ctx.build().Add(job("unittests shard 2", "unittests", true, false));
        ctx.build().Add(job("other compile", "other", false, false));
        ctx.build().Add(job("unittests plain", "unittests", false, false));
        return JobError{};
    }));
    b.Add(job("unittests merge", "unittests", false, true, {}, {s0, s1}));
    Report r = b.Run();
    EXPECT_FALSE(r.succeeded);
    EXPECT_EQ(stateOf(b, "unittests shard 1"), State::failed);
    EXPECT_EQ(stateOf(b, "unittests shard 0"), State::succeeded);
    EXPECT_EQ(stateOf(b, "unittests shard 2"), State::succeeded);
    EXPECT_EQ(stateOf(b, "unittests merge"), State::succeeded);
    EXPECT_EQ(stateOf(b, "other compile"), State::cancelled);
    EXPECT_EQ(stateOf(b, "unittests plain"), State::cancelled);
}

// Rule 2: the failure of a job without keep_going stops keep_going jobs
// too; rule 3: it spares its task instance's after_failure jobs.
TEST(ENGINE018, Rule2_APlainFailureStopsKeepGoingJobsButNotItsAfterFailureJobs) {
    Build b;
    std::atomic<bool> go{false};
    JobId gate = b.Add(job("unittests gate", "unittests", true, false, [&](JobContext&) {
        while (!go) sleepMs(1);
        return JobError{};
    }));
    JobId s0 = b.Add(job("unittests shard 0", "unittests", true, false, {}, {gate}));
    JobId s1 = b.Add(job("unittests shard 1", "unittests", false, false, [](JobContext& c) { return fails(c); }));
    std::atomic<bool> merged{false};
    b.Add(job("unittests merge", "unittests", false, true, [&](JobContext& ctx) {
        merged = ctx.build().Stopped();
        return JobError{};
    }, {s0, s1}));
    gopp::go([&] {
        sleepMs(50);
        go = true;
    });
    b.Run();
    EXPECT_EQ(stateOf(b, "unittests shard 0"), State::cancelled);
    EXPECT_EQ(stateOf(b, "unittests merge"), State::succeeded);
    EXPECT_TRUE(merged.load()) << "the merge ran after the failure";
}

// Rule 8: with keep_going false on the test jobs, the first failure cancels
// those that haven't started, and the after_failure job still runs.
TEST(ENGINE018, Rule8_FailFastCancelsTheTestJobsNotStartedAndStillMerges) {
    Build b;
    JobId s1 = b.Add(job("unittests shard 1", "unittests", false, false, [](JobContext& c) { return fails(c); }));
    JobId s0 = b.Add(job("unittests shard 0", "unittests", false, false, {}, {s1}));  // waits for it, so it never starts
    JobId s2 = b.Add(job("unittests shard 2", "unittests", false, false, {}, {s0}));
    b.Add(job("unittests merge", "unittests", false, true, {}, {s0, s1, s2}));
    b.Run();
    EXPECT_EQ(stateOf(b, "unittests shard 0"), State::cancelled);
    EXPECT_EQ(stateOf(b, "unittests shard 2"), State::cancelled);
    EXPECT_EQ(stateOf(b, "unittests merge"), State::succeeded);
}

// Rule 3: an after_failure job waits for every dependency to end, and runs
// whatever their end, but a failure of another task instance cancels it.
TEST(ENGINE018, Rule3_AFailureOfAnotherTaskInstanceCancelsTheAfterFailureJob) {
    Build b;
    std::atomic<bool> stop{false};
    JobId s0 = b.Add(job("unittests shard 0", "unittests", true, false, [&](JobContext& ctx) {
        ctx.Commit();
        while (!stop) sleepMs(1);
        return JobError{};
    }));
    b.Add(job("unittests merge", "unittests", false, true, [](JobContext&) {
        ADD_FAILURE() << "the merge must not run";
        return JobError{};
    }, {s0}));
    b.Add(job("lib compile", "lib", false, false, [&](JobContext&) {
        sleepMs(20);
        stop = true;
        return JobError{"lib.cpp:1: error"};
    }));
    b.Run();
    EXPECT_EQ(stateOf(b, "unittests shard 0"), State::succeeded) << "it was running, committed";
    EXPECT_EQ(stateOf(b, "unittests merge"), State::cancelled);
}

// Rule 2 and 3: a later failure of another task instance stops what an
// earlier keep_going failure spared.
TEST(ENGINE018, Rule2_ALaterFailureOfAnotherTaskInstanceStopsWhatWasSpared) {
    Build b;
    std::atomic<bool> other{false}, libRunning{false};
    // Fails once lib compile runs, so that the stop doesn't skip it.
    JobId s1 = b.Add(job("unittests shard 1", "unittests", true, false, [&](JobContext& c) {
        while (!libRunning) sleepMs(1);
        return fails(c);
    }));
    JobId s0 = b.Add(job("unittests shard 0", "unittests", true, false, [&](JobContext& ctx) {
        while (!ctx.build().Stopped()) sleepMs(1);
        // Not committed: the second stop cancels it at once.
        while (!other) sleepMs(1);
        sleepMs(50);
        return JobError{};
    }));
    b.Add(job("unittests merge", "unittests", false, true, {}, {s0, s1}));
    b.Add(job("lib compile", "lib", false, false, [&](JobContext& ctx) {
        ctx.Commit();
        libRunning = true;
        while (!ctx.build().Stopped()) sleepMs(1);
        other = true;
        return JobError{"lib.cpp:1: error"};
    }));
    b.Run();
    EXPECT_EQ(stateOf(b, "unittests shard 0"), State::cancelled);
    EXPECT_EQ(stateOf(b, "unittests merge"), State::cancelled);
}

// Rule 2: an interrupt stops every job, the spared ones too.
TEST(ENGINE018, Rule2_AnInterruptStopsTheSparedJobs) {
    Build b;
    JobId s1 = b.Add(job("unittests shard 1", "unittests", true, false, [](JobContext& c) { return fails(c); }));
    JobId s0 = b.Add(job("unittests shard 0", "unittests", true, false, [&](JobContext& ctx) {
        while (!ctx.build().Stopped()) sleepMs(1);
        ctx.build().Interrupt();
        return JobError{};
    }));
    b.Add(job("unittests merge", "unittests", false, true, {}, {s0, s1}));
    b.Run();
    EXPECT_EQ(stateOf(b, "unittests shard 0"), State::cancelled);
    EXPECT_EQ(stateOf(b, "unittests merge"), State::cancelled);
}

// Rule 3: with jolt build -k, an after_failure job still runs after a
// dependency failed, while other jobs that depend on it are cancelled.
TEST(ENGINE018, Rule3_WithKeepGoingTheAfterFailureJobRunsAfterAFailedDependency) {
    Build b(Options{.keep_going = true, .on_stop = {}, .on_finish = {}});
    JobId s1 = b.Add(job("unittests shard 1", "unittests", false, false, [](JobContext& c) { return fails(c); }));
    b.Add(job("unittests merge", "unittests", false, true, {}, {s1}));
    b.Add(job("unittests link", "unittests", false, false, {}, {s1}));
    b.Run();
    EXPECT_EQ(stateOf(b, "unittests merge"), State::succeeded);
    EXPECT_EQ(stateOf(b, "unittests link"), State::cancelled);
}

// Rule 3: an after_failure job added after its dependency failed isn't
// cancelled by it.
TEST(ENGINE018, Rule3_AnAfterFailureJobAddedAfterTheFailureStillRuns) {
    Build b;
    JobId s1 = b.Add(job("unittests shard 1", "unittests", true, false, [](JobContext& c) { return fails(c); }));
    b.Add(job("unittests list", "unittests", true, false, [s1](JobContext& ctx) {
        while (!ctx.build().Stopped()) sleepMs(1);
        ctx.build().Add(job("unittests merge", "unittests", false, true, {}, {s1}));
        return JobError{};
    }));
    b.Run();
    EXPECT_EQ(stateOf(b, "unittests merge"), State::succeeded);
}

// Rule 5: an after_failure job that ran after a failure lets no job read
// its outputs: its dependents are cancelled.
TEST(ENGINE018, Rule5_AnAfterFailureRunCancelsItsDependents) {
    Build b;
    JobId s1 = b.Add(job("unittests shard 1", "unittests", true, false, [](JobContext& c) { return fails(c); }));
    JobId m = b.Add(job("unittests merge", "unittests", false, true, [](JobContext& ctx) {
        ctx.CancelDependents();
        return JobError{};
    }, {s1}));
    b.Add(job("unittests merge reader", "unittests", false, true, [](JobContext& ctx) {
        EXPECT_EQ(ctx.build().StateOf(0), State::failed);
        return JobError{};
    }, {m}));
    Report r = b.Run();
    EXPECT_EQ(stateOf(b, "unittests merge"), State::succeeded);
    EXPECT_EQ(r.failed_jobs, 1u);
    EXPECT_TRUE(b.StoppedFor("other", false, false));
    EXPECT_FALSE(b.StoppedFor("unittests", false, true));
}
