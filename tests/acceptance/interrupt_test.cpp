// Interrupting jolt build (ENGINE-003 rules 10 and 13): through the build
// session on real workspaces whose jobs run in sandboxes, with the
// interrupts sent as jolt build relays SIGINT and SIGTERM.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/chan.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <format>
#include <functional>
#include <memory>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class InterruptTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;
    gopp::sync::Mutex printedMu;
    std::function<void(SessionOptions&)> tweak;  // changes the options of run's builds

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        jolt::testing::HelperOnPath();  // host jolttest
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "interrupt-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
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
        // The background's tasks: lib's job writes after seconds; app's
        // reads lib's artifact; tool is independent of both.
        write("build/rules/slow.rules", R"(rule slow {
  param seconds: string
  use host.jolttest
  job {
    outputs = ["out"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "--sleep", seconds, "${out}/out", "done"]
  }
  export out { files = outputs("") }
}
rule consume {
  param src: path
  use host.jolttest
  job {
    inputs  = [src]
    outputs = ["out"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", src, "${out}/out"]
  }
  export out { files = outputs("") }
}
)");
        write("app/jolt.build", "task app {\n  use rule.consume\n  requires    = [lib]\n  consume.src = lib.out.files[0]\n}\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    void slow(const std::string& task, const std::string& seconds) {
        write(task + "/jolt.build", "task " + task + " {\n  use rule.slow { seconds = \"" + seconds + "\" }\n}\n");
    }

    // Runs the build; interrupt is told each status (several times a
    // second) and returns how many interrupts to send now.
    SessionResult run(std::vector<std::string> requests, std::function<int(const BuildStatus&)> interrupt = {}, bool keepGoing = false) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.keep_going = keepGoing;
        o.stage_after = std::chrono::hours(1);
        o.print = [this](const std::string& s) {
            std::lock_guard g(printedMu);
            printed += s;
        };
        if (tweak) tweak(o);
        auto c = o.interrupts ? *o.interrupts : gopp::make_chan<int>(16);
        o.interrupts = c;
        if (interrupt) {
            o.status = [c, interrupt](const BuildStatus& s) {
                for (int n = interrupt(s); n > 0; --n) c.trySend(1);
            };
        }
        return RunSession(o);
    }
    // Whether the instance's one job is in the local cache (ENGINE-009).
    bool cached(const std::string& request) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        InspectResult r = InspectTask(o, request, InspectLevel::debug);
        EXPECT_EQ(r.exit_code, 0);
        if (!r.inspection || r.inspection->jobs.empty()) return false;
        return r.inspection->jobs.front().cached;
    }
    std::string out() {
        std::lock_guard g(printedMu);
        return printed;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s + r.summary + "\n";
    }
    static std::optional<State> stateOf(const SessionResult& r, const std::string& kind, const std::string& name) {
        for (const auto& j : r.jobs) {
            if (j.kind == kind && j.name == name) return j.state;
        }
        return std::nullopt;
    }
    // The jobs whose staging directories are left in the local cache.
    std::vector<std::string> staged() { return ReadDirNames(Join(cache, "jobs")); }
};

const std::string libJob = "lib@linux-amd64-gcc job out";
const std::string appJob = "app@linux-amd64-gcc job out";
const std::string toolJob = "tool@linux-amd64-gcc job out";

// Interrupts once lib's job is running: first, and then, after again
// statuses later, second if second is set.
std::function<int(const BuildStatus&)> whileRunning(const std::string& job, int first, int second = 0, int after = 2) {
    auto seen = std::make_shared<int>(-1);
    return [=](const BuildStatus& s) {
        if (*seen < 0) {
            if (s.longest != job) return 0;
            *seen = 0;
            return first;
        }
        if (++*seen == after) return second;
        return 0;
    };
}

}  // namespace

TEST_F(InterruptTest, ENGINE003_S10_AnInterruptLetsRunningJobsFinishAndCancelsTheRest) {
    slow("lib", "2");
    auto r = run({"app"}, whileRunning(libJob, 1));
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    // lib's job finished as succeeded, and its artifact is published.
    EXPECT_NE(out().find("succeeded " + libJob), std::string::npos) << out();
    EXPECT_EQ(stateOf(r, "job", libJob), State::succeeded);
    EXPECT_TRUE(cached("lib"));
    // app's job never ran.
    EXPECT_EQ(out().find(appJob), std::string::npos) << out();
    EXPECT_NE(stateOf(r, "job", appJob), State::succeeded);
    EXPECT_FALSE(cached("app"));
    // The summary of a failed build, with its time (ENGINE-006 rule 11).
    EXPECT_TRUE(r.summary.starts_with("build failed in ")) << r.summary;
    EXPECT_NE(r.summary.find(" cancelled"), std::string::npos) << r.summary;
    EXPECT_TRUE(staged().empty());
}

TEST_F(InterruptTest, ENGINE003_S11_ASecondInterruptCancelsTheRunningJobsWithoutPublishing) {
    slow("lib", "60");
    auto start = std::chrono::steady_clock::now();
    auto r = run({"app"}, whileRunning(libJob, 1, 1));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(30)) << "lib's command was stopped";
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    EXPECT_EQ(stateOf(r, "job", libJob), State::cancelled);
    EXPECT_NE(out().find("cancelled " + libJob + " ("), std::string::npos) << out();
    EXPECT_FALSE(cached("lib")) << "no artifact is published for it";
    EXPECT_TRUE(r.summary.starts_with("build failed in ")) << r.summary;
    EXPECT_TRUE(r.errors.empty()) << errors(r) << "a cancelled job isn't listed (rule 12)";
    EXPECT_TRUE(staged().empty()) << "its staging directory is removed";
}

TEST_F(InterruptTest, ENGINE003_S11_BothInterruptsAtOnceCancelTheRunningJob) {
    slow("lib", "60");
    auto start = std::chrono::steady_clock::now();
    auto r = run({"lib"}, whileRunning(libJob, 2));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(30));
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    EXPECT_EQ(stateOf(r, "job", libJob), State::cancelled);
    EXPECT_FALSE(cached("lib"));
}

TEST_F(InterruptTest, ENGINE003_AnInterruptStopsAKeepGoingBuildToo) {
    // --keep-going keeps scheduling after a failure, not after an
    // interrupt. With one CPU, one of lib and tool runs while the other
    // waits for the CPU, ready (ENGINE-005 rule 21): that one is cancelled.
    slow("lib", "2");
    slow("tool", "2");
    printed.clear();
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"lib", "tool"};
    o.cache_dir = cache;
    o.keep_going = true;
    o.stage_after = std::chrono::hours(1);
    o.cpus = 1;
    o.cpu_slots_dir = Join(Dir(ws), "cpus");
    o.print = [this](const std::string& s) {
        std::lock_guard g(printedMu);
        printed += s;
    };
    auto c = gopp::make_chan<int>(16);
    o.interrupts = c;
    auto sent = std::make_shared<bool>(false);
    // Once one of the two jobs' commands runs; the client's own work, such
    // as toolchain.discover, counts as running too (ENGINE-006 rule 24).
    o.status = [c, sent](const BuildStatus& s) {
        if (*sent || (s.longest != libJob && s.longest != toolJob)) return;
        *sent = true;
        c.trySend(1);
    };
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    const bool libRan = stateOf(r, "job", libJob) == State::succeeded;
    const bool toolRan = stateOf(r, "job", toolJob) == State::succeeded;
    EXPECT_NE(libRan, toolRan) << out();
    EXPECT_EQ(out().find(libRan ? toolJob : libJob), std::string::npos) << out();
    EXPECT_TRUE(staged().empty());
}

TEST_F(InterruptTest, ENGINE003_AnInterruptedBuildExitsWith130WhateverTheStateOfItsJobs) {
    // Every job had succeeded when the interrupt came: the build still
    // exits with 130, with the summary of a failed build (ENGINE-006).
    slow("lib", "2");
    auto r = run({"lib"}, whileRunning(libJob, 1));
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    EXPECT_EQ(r.report.failed_jobs, 0u);
    EXPECT_TRUE(r.summary.starts_with("build failed in ")) << r.summary;
    EXPECT_TRUE(cached("lib"));
}

TEST_F(InterruptTest, ENGINE003_AnInterruptBeforeTheBuildStartsCancelsEveryJob) {
    slow("lib", "0");
    printed.clear();
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"lib"};
    o.cache_dir = cache;
    o.print = [this](const std::string& s) { printed += s; };
    auto c = gopp::make_chan<int>(16);
    c.trySend(1);  // Ctrl-C while jolt.workspace is read
    o.interrupts = c;
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 130) << errors(r) << printed;
    EXPECT_EQ(printed.find(libJob), std::string::npos) << printed;
    EXPECT_FALSE(cached("lib"));
    // It says so (ENGINE-006 rule 27).
    EXPECT_NE(printed.find("interrupted"), std::string::npos) << printed;
}

TEST_F(InterruptTest, ENGINE003_WithoutAnInterruptTheBuildEndsAsBefore) {
    slow("lib", "0");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << out();
    EXPECT_TRUE(r.summary.starts_with("build succeeded in ")) << r.summary;
    EXPECT_EQ(out().find("interrupted"), std::string::npos) << out();
}

// ---- what the first interrupt prints (ENGINE-006 rule 27)

TEST_F(InterruptTest, ENGINE006_S32_TheFirstInterruptSaysWhatTheBuildWaitsFor) {
    // 3 jobs at once, on 3 CPUs of the test's own.
    slow("lib", "3");
    slow("tool", "3");
    slow("x", "3");
    tweak = [this](SessionOptions& o) {
        o.cpus = 3;
        o.cpu_slots_dir = Join(Dir(ws), "cpus");
    };
    auto sent = std::make_shared<bool>(false);
    auto r = run({"lib", "tool", "x"}, [sent](const BuildStatus& s) {
        if (*sent || s.running != 3) return 0;
        *sent = true;
        return 1;
    });
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    const std::string line = "interrupted: waiting for 3 running jobs; interrupt again to cancel them\n";
    EXPECT_NE(out().find(line), std::string::npos) << out();
    // Before the lines of the jobs it waits for, at the default level.
    EXPECT_LT(out().find(line), out().find("succeeded " + libJob)) << out();
    for (const auto& job : {libJob, toolJob, std::string("x@linux-amd64-gcc job out")}) EXPECT_EQ(stateOf(r, "job", job), State::succeeded) << out();
    // Also in jolt.log.
    std::string id = ReadFile(Join(ws, ".jolt/log/latest"));
    while (!id.empty() && id.back() == '\n') id.pop_back();
    EXPECT_NE(ReadFile(Join(ws, ".jolt/log", id, "jolt.log")).find(line), std::string::npos);
}

TEST_F(InterruptTest, ENGINE006_TheFirstInterruptNamesOneRunningJobInTheSingular) {
    slow("lib", "2");
    auto r = run({"app"}, whileRunning(libJob, 1));
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    EXPECT_NE(out().find("interrupted: waiting for 1 running job; interrupt again to cancel them\n"), std::string::npos) << out();
}

TEST(Interrupted, ENGINE006_TheFirstInterruptsLine) {
    EXPECT_EQ(InterruptedText(0), "interrupted");
    EXPECT_EQ(InterruptedText(1), "interrupted: waiting for 1 running job; interrupt again to cancel them");
    EXPECT_EQ(InterruptedText(3), "interrupted: waiting for 3 running jobs; interrupt again to cancel them");
}

// ---- what an interrupted build leaves in .jolt/out (ENGINE-004 rule 13)

TEST_F(InterruptTest, ENGINE004_S18_AnArtifactBuiltButNotPlacedStaysOnlyInTheLocalCache) {
    // lib's artifact is the outputs of two jobs: a, done at once, and b,
    // which reads a's and runs for 2 s. Its placement waits for both.
    write("build/rules/pair.rules", R"(rule pair {
  use host.jolttest
  job {
    outputs = ["a"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/a", "a"]
  }
  job {
    inputs  = outputs("a")
    outputs = ["b"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "--sleep", "2", "${out}/b", "b"]
  }
  export out { files = outputs("") }
}
)");
    write("lib/jolt.build", "task lib {\n  use rule.pair\n}\n");
    const std::string jobA = "lib@linux-amd64-gcc job a", jobB = "lib@linux-amd64-gcc job b";
    // Interrupted while b runs, a done: b finishes and publishes, but the
    // build stopped before lib's artifact was placed.
    auto r = run({"lib"}, whileRunning(jobB, 1));
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    EXPECT_EQ(stateOf(r, "job", jobA), State::succeeded) << out();
    EXPECT_EQ(stateOf(r, "job", jobB), State::succeeded) << out();
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/lib"))) << out();
    // A later build places it from the local cache, without running a job.
    r = run({"lib"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << out();
    EXPECT_EQ(out().find(jobA + " ("), std::string::npos) << out();
    EXPECT_EQ(out().find(jobB + " ("), std::string::npos) << out();
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/lib/out/a")), "a\n");
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/lib/out/b")), "b\n");
}

// ---- lookups when the build stops (ENGINE-003 rules 8, 10 and 11,
// ENGINE-004)

namespace {

// A rule whose depth layers of two jobs each read both jobs of the layer
// below, the first layer the listing of a googletest.list job (ADR-0004),
// which creates jobs: until it has, the fingerprint of every job above it
// waits for it. Its program is prog's, whose job fails.
std::string diamondRules(int depth) {
    auto layer = [](int k, char side) { return std::format("l{:02}{}", k, side); };
    std::string s = R"(rule failing {
  use host.jolttest
  job {
    outputs = ["x.prog"]
    run     = ["${host.jolttest}", "__jolt-test", "exit", "-", "no program", "1"]
  }
  export bin { program = outputs(".prog") }
}
rule diamond {
  param program: path
  use host.jolttest
  job googletest.list {
    program = program
  }
)";
    for (int k = 1; k <= depth; ++k) {
        for (char side : {'a', 'b'}) {
            std::string in = k == 1 ? "outputs(\".list\")" : std::format("outputs(\".{}\") + outputs(\".{}\")", layer(k - 1, 'a'), layer(k - 1, 'b'));
            s += std::format(R"(  job {{
    inputs  = {}
    outputs = ["x.{}"]
    run     = ["${{host.jolttest}}", "__jolt-test", "write", "${{out}}/x.{}", "x"]
  }}
)",
                             in, layer(k, side), layer(k, side));
        }
    }
    s += std::format("  export out {{ files = outputs(\".{}\") + outputs(\".{}\") }}\n}}\n", layer(depth, 'a'), layer(depth, 'b'));
    return s;
}

}  // namespace

TEST_F(InterruptTest, ENGINE003_TheLookupsOfJobsAboveACreatingJobEndPromptlyWhenTheBuildStops) {
    // 30 layers: 2^30 paths from the top to the googletest.list job. Each
    // job's fingerprint is computed, or found waiting, once, not once per
    // path (IDENT-001, ENGINE-004): the lookups end, the googletest.list job
    // waits for prog's job, which fails, and the build ends (rule 11).
    write("build/rules/diamond.rules", diamondRules(30));
    write("prog/jolt.build", "task prog {\n  use rule.failing\n}\n");
    write("top/jolt.build", "task top {\n  use rule.diamond\n  requires        = [prog]\n  diamond.program = prog.bin.program[0]\n}\n");
    auto start = std::chrono::steady_clock::now();
    auto r = run({"top"});
    auto took = std::chrono::steady_clock::now() - start;
    EXPECT_EQ(r.exit_code, 1) << errors(r) << out();
    EXPECT_EQ(stateOf(r, "job", "prog@linux-amd64-gcc job x.prog"), State::failed) << out();
    for (const auto& j : r.jobs) {
        if (j.kind == "job") {
            EXPECT_NE(j.state, State::succeeded) << j.name;
        }
    }
    EXPECT_LT(took, std::chrono::seconds(5)) << std::chrono::duration<double>(took).count() << " s";
}

TEST_F(InterruptTest, ENGINE003_S11_ASecondInterruptCancelsARunningLookup) {
    // A lookup of 40 jobs, each read by the next, whose fingerprints take
    // 100 ms each to compute: the second interrupt cancels it, Jolt's own
    // work, at once (rule 10).
    std::string rules = "rule chain {\n  use host.jolttest\n";
    for (int k = 1; k <= 40; ++k) {
        std::string in = k == 1 ? "[]" : std::format("outputs(\".c{:02}\")", k - 1);
        rules += std::format("  job {{\n    inputs  = {}\n    outputs = [\"x.c{:02}\"]\n    run     = [\"${{host.jolttest}}\", \"__jolt-test\", \"write\", "
                             "\"${{out}}/x.c{:02}\", \"x\"]\n  }}\n",
                             in, k, k);
    }
    rules += "  export out { files = outputs(\".c40\") }\n}\n";
    write("build/rules/chain.rules", rules);
    write("chain/jolt.build", "task chain {\n  use rule.chain\n}\n");
    auto interrupts = gopp::make_chan<int>(16);
    auto calls = std::make_shared<std::atomic<int>>(0);
    tweak = [&](SessionOptions& o) {
        o.interrupts = interrupts;
        o.before_lookup = [interrupts, calls](const std::string&) {
            if (++*calls == 3) {
                interrupts.trySend(1);
                interrupts.trySend(1);
            }
            gopp::time::Sleep(std::chrono::milliseconds(100));
        };
    };
    auto start = std::chrono::steady_clock::now();
    auto r = run({"chain"});
    auto took = std::chrono::steady_clock::now() - start;
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    EXPECT_EQ(stateOf(r, "lookup", "chain@linux-amd64-gcc job x.c40"), State::cancelled) << out();
    EXPECT_LE(calls->load(), 5);
    EXPECT_LT(took, std::chrono::seconds(3)) << std::chrono::duration<double>(took).count() << " s";
    EXPECT_TRUE(r.errors.empty()) << errors(r) << "a cancelled job isn't listed (rule 12)";
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name << " was added";
}

TEST_F(InterruptTest, ENGINE003_S10_TheFirstInterruptLetsARunningLookupFinish) {
    // The lookup finishes (rule 10); the job it adds on its miss is added
    // as cancelled and never runs (rule 8).
    std::string rules = "rule chain {\n  use host.jolttest\n";
    for (int k = 1; k <= 8; ++k) {
        std::string in = k == 1 ? "[]" : std::format("outputs(\".c{:02}\")", k - 1);
        rules += std::format("  job {{\n    inputs  = {}\n    outputs = [\"x.c{:02}\"]\n    run     = [\"${{host.jolttest}}\", \"__jolt-test\", \"write\", "
                             "\"${{out}}/x.c{:02}\", \"x\"]\n  }}\n",
                             in, k, k);
    }
    rules += "  export out { files = outputs(\".c08\") }\n}\n";
    write("build/rules/chain.rules", rules);
    write("chain/jolt.build", "task chain {\n  use rule.chain\n}\n");
    auto interrupts = gopp::make_chan<int>(16);
    auto calls = std::make_shared<std::atomic<int>>(0);
    tweak = [&](SessionOptions& o) {
        o.interrupts = interrupts;
        o.before_lookup = [interrupts, calls](const std::string&) {
            if (++*calls == 3) interrupts.trySend(1);
            gopp::time::Sleep(std::chrono::milliseconds(100));
        };
    };
    auto r = run({"chain"});
    EXPECT_EQ(r.exit_code, 130) << errors(r) << out();
    EXPECT_EQ(calls->load(), 8);
    EXPECT_EQ(stateOf(r, "lookup", "chain@linux-amd64-gcc job x.c08"), State::succeeded) << out();
    EXPECT_NE(stateOf(r, "job", "chain@linux-amd64-gcc job x.c08"), State::succeeded) << out();
    for (const auto& j : r.jobs) {
        if (j.kind == "job") {
            EXPECT_EQ(j.state, State::cancelled) << j.name;
        }
    }
}
