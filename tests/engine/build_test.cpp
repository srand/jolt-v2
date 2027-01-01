// Tests of the job lifecycle and the build's end (ENGINE-003).
#include "engine/build.hpp"
#include "util/clock.hpp"

#include <gopp/runtime.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>

using namespace jolt::engine;

namespace {

JobSpec job(std::string name, std::function<JobError(JobContext&)> run = {}, std::vector<JobId> deps = {}) {
    return JobSpec{"test", std::move(name), std::move(deps), std::move(run)};
}

State stateOf(const Build& b, const std::string& name) {
    for (const auto& j : b.Jobs()) {
        if (j.name == name) return j.state;
    }
    ADD_FAILURE() << "no job " << name;
    return State::pending;
}

void sleepMs(int ms) { gopp::time::Sleep(gopp::time::Millisecond * ms); }

}  // namespace

TEST(ENGINE003, S01_EveryJobSucceeds) {
    Build b;
    b.Add(job("lib/compile-a"));
    b.Add(job("tool/compile"));
    Report r = b.Run();
    EXPECT_TRUE(r.succeeded);
    EXPECT_EQ(r.succeeded_jobs, 2u);
    EXPECT_EQ(stateOf(b, "lib/compile-a"), State::succeeded);
}

TEST(ENGINE003, S02_JobWaitsForItsDependencies) {
    Build b;
    std::atomic<bool> lib_done{false}, link_saw_lib{false};
    JobId lib = b.Add(job("lib/compile-a", [&](JobContext&) {
        sleepMs(50);
        lib_done = true;
        return JobError{};
    }));
    b.Add(job("app/link", [&](JobContext&) {
        link_saw_lib = lib_done.load();
        return JobError{};
    }, {lib}));
    EXPECT_EQ(stateOf(b, "app/link"), State::pending);
    EXPECT_TRUE(b.Run().succeeded);
    EXPECT_TRUE(link_saw_lib);
}

TEST(ENGINE003, S06_FailureStopsSchedulingAndLetsRunningJobsFinish) {
    Build b;
    std::atomic<bool> tool_committed{false}, tool_finished{false};
    b.Add(job("tool/compile", [&](JobContext& ctx) {
        EXPECT_TRUE(ctx.Commit());  // its command runs
        tool_committed = true;
        sleepMs(100);
        tool_finished = true;
        return JobError{};
    }));
    // It fails once tool's command runs, however late tool's fiber starts.
    JobId lib = b.Add(job("lib/compile-a", [&](JobContext&) {
        while (!tool_committed.load()) sleepMs(1);
        sleepMs(20);
        return JobError{"a.cpp:3: expected ';'"};
    }));
    b.Add(job("app/link", {}, {lib}));
    Report r = b.Run();
    EXPECT_FALSE(r.succeeded);
    EXPECT_TRUE(tool_finished);
    EXPECT_EQ(stateOf(b, "tool/compile"), State::succeeded);
    EXPECT_EQ(stateOf(b, "lib/compile-a"), State::failed);
    EXPECT_EQ(stateOf(b, "app/link"), State::cancelled);
}

TEST(ENGINE003, S07_JobsCreatedAfterAFailureAreCancelled) {
    Build b;
    std::atomic<bool> toolStarted{false};
    // It fails once tool/compile runs, even where only one job runs at a time.
    b.Add(job("lib/compile-a", [&](JobContext&) {
        while (!toolStarted) sleepMs(1);
        return JobError{"boom"};
    }));
    b.Add(job("tool/compile", [&](JobContext& ctx) {
        toolStarted = true;
        while (!ctx.build().Stopped()) sleepMs(1);  // the failure happens meanwhile
        ctx.build().Add(job("tool/extra", [](JobContext&) {
            ADD_FAILURE() << "tool/extra must never run";
            return JobError{};
        }));
        return JobError{};
    }));
    b.Run();
    EXPECT_EQ(stateOf(b, "tool/extra"), State::cancelled);
}

TEST(ENGINE003, S08_KeepGoingRunsJobsThatDontDependOnAFailure) {
    Build b(Options{.keep_going = true, .on_stop = {}, .on_finish = {}});
    JobId lib = b.Add(job("lib/compile-a", [](JobContext&) { return JobError{"boom"}; }));
    b.Add(job("app/link", {}, {lib}));
    b.Add(job("tool/compile", [](JobContext&) {
        sleepMs(30);
        return JobError{};
    }));
    Report r = b.Run();
    EXPECT_FALSE(r.succeeded);
    EXPECT_EQ(stateOf(b, "tool/compile"), State::succeeded);
    EXPECT_EQ(stateOf(b, "app/link"), State::cancelled);
}

TEST(ENGINE003, S09_FailedBuildReportsFailedJobsAndCounts) {
    Build b(Options{.keep_going = true, .on_stop = {}, .on_finish = {}});
    JobId lib = b.Add(job("lib/compile-a", [](JobContext&) { return JobError{"a.cpp:3: expected ';'"}; }));
    b.Add(job("app/link", {}, {lib}));
    b.Add(job("tool/compile"));
    Report r = b.Run();
    ASSERT_EQ(r.failed.size(), 1u);
    EXPECT_EQ(r.failed[0].name, "lib/compile-a");
    EXPECT_EQ(r.failed[0].error, "a.cpp:3: expected ';'");
    EXPECT_EQ(r.succeeded_jobs, 1u);
    EXPECT_EQ(r.failed_jobs, 1u);
    EXPECT_EQ(r.cancelled_jobs, 1u);
}

TEST(ENGINE003, JobsCanCreateJobsWhileTheBuildRuns) {
    Build b;
    std::atomic<int> ran{0};
    b.Add(job("root", [&](JobContext& ctx) {
        for (int k = 0; k < 100; ++k) {
            ctx.build().Add(job("child" + std::to_string(k), [&](JobContext&) {
                ++ran;
                return JobError{};
            }));
        }
        return JobError{};
    }));
    Report r = b.Run();
    EXPECT_TRUE(r.succeeded);
    EXPECT_EQ(ran.load(), 100);
    EXPECT_EQ(r.succeeded_jobs, 101u);
}

TEST(ENGINE003, FinalStatesNeverChange) {
    Build b;
    JobId a = b.Add(job("a", [](JobContext&) { return JobError{"x"}; }));
    b.Run();
    // A job that depends on a failed job is added as cancelled and never runs.
    b.Add(job("late", [](JobContext&) {
        ADD_FAILURE() << "late must never run";
        return JobError{};
    }, {a}));
    EXPECT_EQ(stateOf(b, "a"), State::failed);
    EXPECT_EQ(stateOf(b, "late"), State::cancelled);
}

TEST(ENGINE003, AnExceptionFailsOnlyItsJob) {
    Build b(Options{.keep_going = true, .on_stop = {}, .on_finish = {}});
    b.Add(job("throws", [](JobContext&) -> JobError { throw std::runtime_error("bad"); }));
    b.Add(job("fine"));
    Report r = b.Run();
    EXPECT_EQ(stateOf(b, "throws"), State::failed);
    EXPECT_EQ(stateOf(b, "fine"), State::succeeded);
    ASSERT_EQ(r.failed.size(), 1u);
    EXPECT_NE(r.failed[0].error.find("bad"), std::string::npos);
}

TEST(ENGINE003, StoppingTellsTheOwnerOnceOutsideTheLock) {
    int calls = 0;
    Build* self = nullptr;
    Build b(Options{.keep_going = false, .on_stop = [&] {
                        ++calls;
                        self->Jobs();  // the build's lock isn't held
                    },
                    .on_finish = {}});
    self = &b;
    b.Add(job("a", [](JobContext&) { return JobError{"boom"}; }));
    b.Add(job("b", [](JobContext&) { return JobError{"boom too"}; }));
    b.Run();
    EXPECT_EQ(calls, 1);
}

TEST(ENGINE003, KeepGoingNeverStops) {
    int calls = 0;
    Build b(Options{.keep_going = true, .on_stop = [&] { ++calls; }, .on_finish = {}});
    b.Add(job("a", [](JobContext&) { return JobError{"boom"}; }));
    b.Run();
    EXPECT_EQ(calls, 0);
}

TEST(ENGINE004, AJobCanHandItsDependentsToAnotherJob) {
    Build b(Options{.keep_going = false, .on_stop = {}, .on_finish = {}});
    std::vector<std::string> order;
    gopp::sync::Mutex mu;
    auto log = [&](const std::string& s) {
        std::lock_guard lock(mu);
        order.push_back(s);
    };
    JobId lookup = b.Add(job("lookup", [&](JobContext& ctx) {
        JobId exec = ctx.build().Add(job("exec", [&](JobContext&) {
            sleepMs(30);
            log("exec");
            return JobError{};
        }));
        ctx.HandOver(exec);
        return JobError{};
    }));
    b.Add(job("consumer", [&](JobContext& ctx) {
        log("consumer");
        // Added after the hand-over: it waits for exec too.
        ctx.build().Add(job("late", [&](JobContext&) {
            log("late");
            return JobError{};
        }, {lookup}));
        return JobError{};
    }, {lookup}));
    EXPECT_TRUE(b.Run().succeeded);
    EXPECT_EQ(order, (std::vector<std::string>{"exec", "consumer", "late"}));
}

TEST(ENGINE004, AFailedHandOverTargetCancelsTheDependents) {
    Build b(Options{.keep_going = true, .on_stop = {}, .on_finish = {}});
    JobId lookup = b.Add(job("lookup", [](JobContext& ctx) {
        ctx.HandOver(ctx.build().Add(job("exec", [](JobContext&) { return JobError{"boom"}; })));
        return JobError{};
    }));
    b.Add(job("consumer", {}, {lookup}));
    Report r = b.Run();
    EXPECT_EQ(r.failed_jobs, 1u);
    EXPECT_EQ(stateOf(b, "consumer"), State::cancelled);
}

TEST(ENGINE003, TheBuildEndsOnlyOnceItsJobsCallbacksHaveRun) {
    // The session that owns a build goes away when Run returns, so no
    // callback may still be running then.
    std::atomic<bool> done{false};
    Build b(Options{.keep_going = false, .on_stop = {}, .on_finish = [&](const JobInfo&, jolt::util::SteadyClock::duration) {
                        sleepMs(50);
                        done = true;
                    }});
    b.Add(job("a"));
    b.Run();
    EXPECT_TRUE(done);
}

TEST(ENGINE003, JobsMadeReadyTogetherStartInTheOrderTheyWereAdded) {
    // Starting the jobs that a finished job makes ready looks only at those
    // jobs (a large build has tens of thousands), and starts them in the
    // order they were added.
    Build b;
    std::atomic<bool> release{false};
    JobId first = b.Add(job("first", [&](JobContext&) {
        while (!release.load()) sleepMs(1);
        return JobError{};
    }));
    std::vector<JobId> ids;
    for (int k = 0; k < 200; ++k) ids.push_back(b.Add(job("after" + std::to_string(k), {}, {first})));
    for (int k = 0; k < 200; ++k) b.Add(job("free" + std::to_string(k)));
    release = true;
    Report r = b.Run();
    EXPECT_TRUE(r.succeeded);
    EXPECT_EQ(r.succeeded_jobs, 401u);
    auto jobs = b.Jobs();
    for (std::size_t k = 1; k < ids.size(); ++k) EXPECT_LT(jobs[ids[k - 1]].started, jobs[ids[k]].started);
}

TEST(ENGINE003, JobsWaitingWhenTheBuildStopsNeverStart) {
    std::atomic<bool> release{false};
    // The dependency finishes only after the build stopped.
    Build b(Options{.keep_going = false, .on_stop = [&] { release = true; }, .on_finish = {}});
    JobId first = b.Add(job("first", [&](JobContext&) {
        while (!release.load()) sleepMs(1);
        return JobError{};
    }));
    b.Add(job("after", [](JobContext&) {
        ADD_FAILURE() << "after must never run";
        return JobError{};
    }, {first}));
    b.Add(job("fails", [](JobContext&) { return JobError{"boom"}; }));
    Report r = b.Run();
    EXPECT_FALSE(r.succeeded);
    EXPECT_EQ(stateOf(b, "after"), State::cancelled);
}

TEST(ENGINE003, S10_AnInterruptLetsTheRunningJobFinishAndCancelsTheRest) {
    int stops = 0;
    Build b(Options{.keep_going = true, .on_stop = [&] { ++stops; }, .on_finish = {}});
    std::atomic<bool> running{false}, release{false};
    JobId compile = b.Add(job("lib/compile-a", [&](JobContext& ctx) {
        EXPECT_TRUE(ctx.Commit());  // its command runs
        running = true;
        while (!release.load()) sleepMs(1);
        // Added after the interrupt: cancelled, never run.
        ctx.build().Add(job("lib/extra", [](JobContext&) {
            ADD_FAILURE() << "lib/extra must never run";
            return JobError{};
        }));
        return JobError{};
    }));
    b.Add(job("app/link", [](JobContext&) {
        ADD_FAILURE() << "app/link must never run";
        return JobError{};
    }, {compile}));
    gopp::go([&] {
        while (!running.load()) sleepMs(1);
        EXPECT_TRUE(b.Interrupt());
        EXPECT_FALSE(b.Interrupt()) << "only the first stops the build";
        EXPECT_TRUE(b.Stopped());
        release = true;
    });
    Report r = b.Run();
    EXPECT_EQ(stateOf(b, "lib/compile-a"), State::succeeded);
    EXPECT_EQ(stateOf(b, "app/link"), State::cancelled);
    EXPECT_EQ(stateOf(b, "lib/extra"), State::cancelled);
    EXPECT_EQ(stops, 1) << "keep_going stops on an interrupt too";
    EXPECT_FALSE(r.succeeded);
    EXPECT_EQ(r.cancelled_jobs, 2u);
    EXPECT_EQ(r.failed_jobs, 0u);
}

TEST(ENGINE003, AnInterruptCancelsTheJobsThatRunAfterAStop) {
    // The first interrupt cancels such jobs, as parses, as it does the rest
    // (rule 14): one running ends as cancelled at once, one waiting never
    // runs, and one added afterwards is added as cancelled and never runs.
    // Those that never run call their skipped callback, once, so that what
    // waits for them ends.
    Build b;
    EXPECT_FALSE(b.Stopped());
    std::atomic<bool> started{false}, release{false}, lateRan{false}, readyRan{false};
    std::atomic<int> skipped{0};
    b.Add(JobSpec{"parse", "running", {}, [&](JobContext& ctx) -> JobError {
        started = true;
        while (!release.load()) sleepMs(1);
        ctx.build().Add(JobSpec{"parse", "late", {}, [&](JobContext&) -> JobError {
            lateRan = true;
            return JobError{"a syntax error"};
        }, /*runs_after_stop=*/true, [&] { ++skipped; }});
        return JobError{};
    }, /*runs_after_stop=*/true, [&] { ADD_FAILURE() << "running ran"; }});
    gopp::go([&] {
        while (!started.load()) sleepMs(1);
        b.Interrupt();
        release = true;
    });
    // after-gate waits for gate, which finishes only after the interrupt.
    JobId gate = b.Add(job("gate", [&](JobContext& ctx) {
        ctx.Commit();  // false if the interrupt came first
        while (!release.load()) sleepMs(1);
        return JobError{};
    }));
    b.Add(JobSpec{"parse", "after-gate", {gate}, [&](JobContext&) -> JobError {
        readyRan = true;
        return JobError{};
    }, /*runs_after_stop=*/true, [&] { ++skipped; }});
    Report r = b.Run();
    EXPECT_EQ(stateOf(b, "running"), State::cancelled);
    EXPECT_EQ(stateOf(b, "late"), State::cancelled);
    EXPECT_EQ(stateOf(b, "after-gate"), State::cancelled);
    EXPECT_FALSE(lateRan);
    EXPECT_FALSE(readyRan);
    EXPECT_EQ(skipped.load(), 2);
    EXPECT_EQ(r.failed_jobs, 0u);
}

TEST(ENGINE003, AnInterruptAfterAFailureDoesntCallOnStopAgain) {
    int stops = 0;
    Build b(Options{.keep_going = false, .on_stop = [&] { ++stops; }, .on_finish = {}});
    b.Add(job("fails", [](JobContext&) { return JobError{"boom"}; }));
    Report r = b.Run();
    EXPECT_EQ(stops, 1);
    EXPECT_TRUE(b.Interrupt());
    EXPECT_EQ(stops, 1);
    EXPECT_EQ(r.failed_jobs, 1u);
}

// ---- what may finish at a stop (ENGINE-003 rule 14)

TEST(ENGINE003, AStopCancelsARunningJobThatHasntCommittedAtOnce) {
    // A lookup runs while lib's command fails: it ends as cancelled at
    // once, its OnStop called and on_finish told, before its fiber returns;
    // what it returns then is ignored, and it can't commit any more.
    std::atomic<int> finished{0};
    std::atomic<bool> stopped{false}, release{false}, committed{true};
    std::atomic<bool> cancelledBeforeReturn{false}, returned{false};
    Build b(Options{.keep_going = false, .on_stop = {}, .on_finish = [&](const JobInfo& j, auto) {
                        if (j.name == "tool/lookup") {
                            ++finished;
                            cancelledBeforeReturn = j.state == State::cancelled && !returned.load();
                        }
                    }});
    std::atomic<bool> lookupRuns{false};
    b.Add(job("tool/lookup", [&](JobContext& ctx) {
        ctx.OnStop([&] {
            stopped = true;
            release = true;
        });
        lookupRuns = true;
        while (!release.load()) sleepMs(1);
        sleepMs(20);
        committed = ctx.Commit();
        returned = true;
        return JobError{};
    }));
    b.Add(job("lib/compile-a", [&](JobContext& ctx) {
        EXPECT_TRUE(ctx.Commit());
        while (!lookupRuns.load()) sleepMs(1);
        return JobError{"a.cpp:3: expected ';'"};
    }));
    Report r = b.Run();
    EXPECT_TRUE(stopped);
    EXPECT_FALSE(committed);
    EXPECT_EQ(finished.load(), 1);
    EXPECT_TRUE(cancelledBeforeReturn);
    EXPECT_EQ(stateOf(b, "tool/lookup"), State::cancelled);
    EXPECT_EQ(stateOf(b, "lib/compile-a"), State::failed);
    EXPECT_EQ(r.cancelled_jobs, 1u);
}

TEST(ENGINE003, OnStopIsCalledAtOnceForAJobAlreadyCancelled) {
    Build b;
    std::atomic<bool> interrupted{false}, called{false};
    b.Add(job("stage", [&](JobContext& ctx) {
        while (!interrupted.load()) sleepMs(1);
        ctx.OnStop([&] { called = true; });
        EXPECT_TRUE(called) << "already cancelled";
        return JobError{};
    }));
    gopp::go([&] {
        sleepMs(20);
        b.Interrupt();
        interrupted = true;
    });
    b.Run();
    EXPECT_TRUE(called);
    EXPECT_EQ(stateOf(b, "stage"), State::cancelled);
}

// ENGINE-003-S19, rule 14's exception (DSL-001 rule 7): at a failure, a
// parse that is running keeps going and finishes, so that its syntax error
// is reported with the failing parse's; a job it creates after the
// failure is added as cancelled (rule 8). Deterministic: a's parse fails
// only once b's runs, and b's goes on only once the build has stopped.
TEST(ENGINE003, S19_AFailureLetsRunningParseJobsFinishAndReportTheirErrors) {
    std::atomic<bool> bRunning{false}, stopped{false}, bSawStop{false};
    Build b(Options{.keep_going = false, .on_stop = [&] { stopped = true; }, .on_finish = {}});
    b.Add(JobSpec{"parse", "a/jolt.build", {}, [&](JobContext&) -> JobError {
        while (!bRunning.load()) sleepMs(1);
        return JobError{"a/jolt.build:2:8: expected an expression"};
    }, /*runs_after_stop=*/true});
    b.Add(JobSpec{"parse", "b/jolt.build", {}, [&](JobContext& ctx) -> JobError {
        bRunning = true;
        while (!stopped.load()) sleepMs(1);
        bSawStop = ctx.build().Stopped();
        // A job the parse creates, such as a component's expansion or a
        // task's job, after the failure.
        ctx.build().Add(job("b/created", [](JobContext&) {
            ADD_FAILURE() << "b/created must never run";
            return JobError{};
        }));
        return JobError{"b/jolt.build:2:8: expected \")\""};
    }, /*runs_after_stop=*/true});
    Report r = b.Run();
    EXPECT_TRUE(bSawStop);
    EXPECT_FALSE(r.succeeded);
    EXPECT_EQ(stateOf(b, "a/jolt.build"), State::failed);
    EXPECT_EQ(stateOf(b, "b/jolt.build"), State::failed);
    EXPECT_EQ(stateOf(b, "b/created"), State::cancelled);
    // Both errors are reported, in the order the parses were added.
    ASSERT_EQ(r.failed.size(), 2u);
    EXPECT_EQ(r.failed[0].error, "a/jolt.build:2:8: expected an expression");
    EXPECT_EQ(r.failed[1].error, "b/jolt.build:2:8: expected \")\"");
    EXPECT_EQ(r.failed_jobs, 2u);
    EXPECT_EQ(r.cancelled_jobs, 1u);
}

// ENGINE-003-S07 and S19, rule 14: a parse or discover job that a parse
// running at the failure creates afterwards, which would run after a stop
// had it been added before, is added as cancelled (rule 8): it never runs,
// its syntax error isn't reported, and its skipped callback is called once.
TEST(ENGINE003, S19_AJobThatRunsAfterAStopAddedAfterTheFailureIsAddedAsCancelled) {
    std::atomic<bool> bRunning{false}, stopped{false}, cRan{false};
    std::atomic<int> skipped{0};
    Build b(Options{.keep_going = false, .on_stop = [&] { stopped = true; }, .on_finish = {}});
    b.Add(JobSpec{"parse", "a/jolt.build", {}, [&](JobContext&) -> JobError {
        while (!bRunning.load()) sleepMs(1);
        return JobError{"a/jolt.build:2:8: expected an expression"};
    }, /*runs_after_stop=*/true});
    b.Add(JobSpec{"discover", "b", {}, [&](JobContext& ctx) -> JobError {
        bRunning = true;
        while (!stopped.load()) sleepMs(1);
        ctx.build().Add(JobSpec{"parse", "b/c/jolt.build", {}, [&](JobContext&) -> JobError {
            cRan = true;
            return JobError{"b/c/jolt.build:1:1: a syntax error"};
        }, /*runs_after_stop=*/true, [&] { ++skipped; }});
        return JobError{};
    }, /*runs_after_stop=*/true});
    Report r = b.Run();
    EXPECT_FALSE(cRan);
    EXPECT_EQ(skipped.load(), 1);
    EXPECT_EQ(stateOf(b, "b"), State::succeeded);
    EXPECT_EQ(stateOf(b, "b/c/jolt.build"), State::cancelled);
    ASSERT_EQ(r.failed.size(), 1u);
    EXPECT_EQ(r.failed[0].name, "a/jolt.build");
    EXPECT_EQ(r.cancelled_jobs, 1u);
}

TEST(ENGINE003, WithKeepGoingAJobThatRunsAfterAStopAddedAfterAFailureRuns) {
    // --keep-going doesn't stop the build at a failure (rule 8): nothing is
    // cancelled.
    std::atomic<bool> failed{false}, cRan{false};
    Build b(Options{.keep_going = true, .on_stop = {}, .on_finish = [&](const JobInfo& j, auto) {
                        if (j.state == State::failed) failed = true;
                    }});
    b.Add(JobSpec{"parse", "a/jolt.build", {}, [&](JobContext&) -> JobError { return JobError{"a syntax error"}; }, true});
    b.Add(JobSpec{"discover", "b", {}, [&](JobContext& ctx) -> JobError {
        while (!failed.load()) sleepMs(1);
        ctx.build().Add(JobSpec{"parse", "b/jolt.build", {}, [&](JobContext&) -> JobError {
            cRan = true;
            return JobError{};
        }, /*runs_after_stop=*/true, [] { ADD_FAILURE() << "b/jolt.build skipped"; }});
        return JobError{};
    }, /*runs_after_stop=*/true});
    Report r = b.Run();
    EXPECT_TRUE(cRan);
    EXPECT_EQ(stateOf(b, "b/jolt.build"), State::succeeded);
    EXPECT_EQ(r.failed_jobs, 1u);
}

TEST(ENGINE003, AJobCancelledBeforeItRunsCallsSkippedOnce) {
    // Cancelled as a dependency failed, or as it was ready at a failure
    // without running after a stop: skipped, once each; a job that ran
    // never calls it.
    std::atomic<int> skipped{0};
    Build b;
    b.Add(JobSpec{"x", "ran", {}, {}, false, [&] { ADD_FAILURE() << "ran was skipped"; }});
    JobId fails = b.Add(job("fails", [](JobContext&) { return JobError{"boom"}; }));
    b.Add(JobSpec{"x", "dependent", {fails}, {}, false, [&] { ++skipped; }});
    Report r = b.Run();
    EXPECT_EQ(skipped.load(), 1);
    EXPECT_EQ(stateOf(b, "dependent"), State::cancelled);
    EXPECT_EQ(r.failed_jobs, 1u);
}

TEST(ENGINE003, AfterAFailureAJobThatRunsAfterAStopKeepsRunning) {
    // DSL-001: the parses running when another job fails still report
    // their syntax errors.
    Build b;
    std::atomic<bool> parsing{false};
    b.Add(JobSpec{"parse", "b/jolt.build", {}, [&](JobContext&) -> JobError {
        parsing = true;
        sleepMs(50);
        return JobError{"b/jolt.build:1:1: a syntax error"};
    }, /*runs_after_stop=*/true});
    b.Add(job("fails", [&](JobContext&) {
        while (!parsing.load()) sleepMs(1);
        return JobError{"boom"};
    }));
    Report r = b.Run();
    EXPECT_EQ(stateOf(b, "b/jolt.build"), State::failed);
    EXPECT_EQ(r.failed_jobs, 2u);
}

// ENGINE-003 rules 12 and 14: a job that lets other jobs see its failure
// before it returns, as an instantiate job does its task instance's, fails
// with JobContext::Fail first, so that the failure of a job that saw it, and
// the stop that causes, can't cancel it and lose its error. Deterministic:
// lib fails only once app runs (were app added after lib's failure, it
// would be added as cancelled and never run, rule 8, and lib would wait
// for it for ever), and lib returns only once app, waiting for it, has
// returned its own error.
TEST(ENGINE003, AJobThatFailsBeforeItReturnsIsReportedWithItsError) {
    std::atomic<bool> appRunning{false}, libFailed{false}, appReturned{false}, failedNow{false};
    std::atomic<int> libFinished{0};
    Build b(Options{.keep_going = false, .on_stop = {}, .on_finish = [&](const JobInfo& j, auto) {
                        if (j.name == "lib/instantiate") ++libFinished;
                    }});
    b.Add(job("lib/instantiate", [&](JobContext& ctx) {
        while (!appRunning.load()) sleepMs(1);
        failedNow = ctx.Fail("lib/jolt.build:2:3: no rule named rule.gen");
        libFailed = true;
        while (!appReturned.load()) sleepMs(1);
        return JobError{"ignored"};
    }));
    b.Add(job("app/instantiate", [&](JobContext&) {
        appRunning = true;
        while (!libFailed.load()) sleepMs(1);
        appReturned = true;
        return JobError{"the dependency lib failed"};
    }));
    Report r = b.Run();
    EXPECT_TRUE(failedNow);
    EXPECT_EQ(libFinished.load(), 1);
    ASSERT_EQ(r.failed.size(), 1u);
    EXPECT_EQ(r.failed[0].name, "lib/instantiate");
    EXPECT_EQ(r.failed[0].error, "lib/jolt.build:2:3: no rule named rule.gen");
    // The stop lib's failure caused cancelled app, which hadn't committed.
    EXPECT_EQ(stateOf(b, "app/instantiate"), State::cancelled);
}

TEST(ENGINE003, FailIsIgnoredForAJobTheStopCancelled) {
    std::atomic<bool> running{false}, stopped{false}, failedNow{true};
    Build b(Options{.keep_going = false, .on_stop = [&] { stopped = true; }, .on_finish = {}});
    b.Add(job("lookup", [&](JobContext& ctx) {
        running = true;
        while (!stopped.load()) sleepMs(1);
        failedNow = ctx.Fail("too late");
        return JobError{};
    }));
    b.Add(job("compile", [&](JobContext&) {
        while (!running.load()) sleepMs(1);
        return JobError{"a.cpp:3: expected ';'"};
    }));
    Report r = b.Run();
    EXPECT_FALSE(failedNow);
    EXPECT_EQ(stateOf(b, "lookup"), State::cancelled);
    ASSERT_EQ(r.failed.size(), 1u);
    EXPECT_EQ(r.failed[0].name, "compile");
}

// A running job adds a job while holding a lock of the build's owner, as
// the session adds an instantiate job under its own lock, right after a
// failure cancelled a job whose skipped callback takes that lock, as a
// parse job's does: Add calls only the added job's skipped callback, never
// the other job's, which deadlocked the build (DSL-028's test of a
// statement an override can't hold hung).
TEST(ENGINE003, AddCallsNoOtherJobsSkippedCallback) {
    std::atomic<bool> running{false}, waiting{false}, added{false}, holding{false}, underLock{false};
    std::atomic<int> skipped{0};
    Build b(Options{.keep_going = false, .on_stop = {}, .on_finish = [&](const JobInfo& j, jolt::util::SteadyClock::duration) {
        // compile has failed and cancelled parse, whose skipped callback is
        // called only after this returns.
        if (j.name == "compile") {
            while (!added.load()) sleepMs(1);
        }
    }});
    b.Add(job("request", [&](JobContext& ctx) {
        running = true;
        while (!ctx.build().Stopped()) sleepMs(1);
        holding = true;
        ctx.build().Add(job("instantiate"));
        holding = false;
        added = true;
        return JobError{};
    }));
    JobId compile = b.Add(job("compile", [&](JobContext&) {
        while (!running.load() || !waiting.load()) sleepMs(1);
        return JobError{"a.cpp:3: expected ';'"};
    }));
    // Waiting for compile when it fails.
    b.Add(JobSpec{"parse", "lib/jolt.build", {compile}, {}, false, [&] {
        ++skipped;
        if (holding.load()) underLock = true;
    }});
    waiting = true;
    Report r = b.Run();
    EXPECT_EQ(skipped.load(), 1);
    EXPECT_FALSE(underLock.load()) << "Add called the skipped callback of another job";
    EXPECT_EQ(stateOf(b, "instantiate"), State::cancelled);
    EXPECT_EQ(stateOf(b, "lib/jolt.build"), State::cancelled);
    ASSERT_EQ(r.failed.size(), 1u);
    EXPECT_EQ(r.failed[0].name, "compile");
}
