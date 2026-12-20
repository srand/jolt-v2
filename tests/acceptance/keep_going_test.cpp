// keep_going and after_failure (ENGINE-018): a workspace rule's shard jobs
// keep going past each other's failures, and a merge job runs after them
// whatever their end, with the failed shards' reports from the session
// artifact junit. Through the build session on a real workspace whose jobs
// run in sandboxes; the test program's helper stands in for a sharded test
// program and for the merge.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/chan.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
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

// The Background's rule.shard.test: one job per shard, in the order of
// order, that writes shard<i>.xml with the shard's test case and exits with
// 1 if it is the failing shard; the crashing shard writes no report. Each
// sleeps for sleep seconds first. With stamp, a report's case is followed
// by " started <ns>", when its job's command started. The merge job reads
// the shard reports that exist and writes merged.xml.
const char* shardRule = R"(rule shard.test {
  param fail_fast: bool = false
  param failing: string = "1"
  param crashing: string = ""
  param sleep: string = "0"
  param order: list<string> = ["0", "1", "2"]
  param stamp: bool = false
  use host.jolttest

  for each i in order {
    job {
      let crash = ["${host.jolttest}", "__jolt-test", "exit", "", "shard ${i} crashed", "3"]
      let report = ["${host.jolttest}", "__jolt-test", "write", "--sleep", sleep, "--exit", i == failing ? "1" : "0"] + (stamp ? ["--stamp"] : []) + ["${out}/shard${i}.xml", "case${i}"]
      keep_going = !fail_fast
      outputs    = ["shard${i}.xml"]
      run        = i == crashing ? crash : report
    }
  }
  job {
    after_failure = true
    inputs        = outputs(".xml")
    outputs       = ["merged.xml"]
    run           = ["${host.jolttest}", "__jolt-test", "merge", "${out}/merged.xml"] + outputs(".xml")
  }

  export junit session {
    files: list<path> = outputs(".xml")
  }
  export report {
    files: list<path> = outputs("merged.xml")
  }
}
)";

class KeepGoingTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    gopp::sync::Mutex printedMu;
    // SessionOptions::cpus_given_back, for the next run, if set.
    std::function<void(const std::string&, bool)> givenBack;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        jolt::testing::HelperOnPath();  // host jolttest
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "keep-going-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("build/rules/hosts.rules", "host jolttest\n");
        write("build/rules/shard.rules", shardRule);
        unittests("");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // The task unittests, with the use block's lines.
    void unittests(const std::string& lines, const std::string& reqs = "") {
        write("tests/jolt.build", "task unittests {\n" + reqs + "  use rule.shard.test {\n" + lines + "  }\n}\n");
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt", "out", "linux-amd64-gcc", rel); }
    std::string shown() {
        std::lock_guard g(printedMu);
        return printed;
    }
    static std::string job(const std::string& output) { return "unittests@linux-amd64-gcc job " + output; }
    // The job's line, from its state to its end; "" if it has none.
    std::string line(const std::string& output) {
        const std::string text = shown();
        const std::string name = " " + job(output) + " (";
        std::size_t at = text.find(name);
        if (at == std::string::npos) return "";
        std::size_t start = text.rfind('\n', at);
        start = start == std::string::npos ? 0 : start + 1;
        return text.substr(start, text.find('\n', at) - start);
    }

    SessionResult run(std::vector<std::string> requests, std::function<int(const BuildStatus&)> interrupt = {}, std::optional<int> jobs = {}) {
        {
            std::lock_guard g(printedMu);
            printed.clear();
        }
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.jobs = jobs;
        o.cpus_given_back = givenBack;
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
};

}  // namespace

TEST_F(KeepGoingTest, ENGINE018_S01_EveryShardRunsAndTheMergeRunsAfterAFailure) {
    auto r = run({"unittests"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    EXPECT_EQ(line("shard1.xml").rfind("failed ", 0), 0u) << shown();
    EXPECT_EQ(line("shard0.xml").rfind("succeeded ", 0), 0u) << shown();
    EXPECT_EQ(line("shard2.xml").rfind("succeeded ", 0), 0u) << shown();
    const std::string merge = line("merged.xml");
    EXPECT_EQ(merge.rfind("succeeded ", 0), 0u) << shown();
    EXPECT_NE(merge.find("after a failure"), std::string::npos) << merge;
    const std::string merged = ReadFile(out("unittests/junit/merged.xml"));
    for (const char* c : {"case0", "case1", "case2"}) EXPECT_NE(merged.find(c), std::string::npos) << c << "\n" << merged;
    EXPECT_EQ(merged.find("absent"), std::string::npos) << merged;
    // The shards' reports are there too, the failed one's included.
    EXPECT_TRUE(Exists(out("unittests/junit/shard1.xml")));
    // Its output goes only into the session artifact (rule 5).
    EXPECT_FALSE(Exists(out("unittests/report"))) << "the merge publishes nothing";
}

// With -j 1 the order in which the ready shards run is the engine's: any
// shard may run before shard 1, so the test doesn't require that one is
// cancelled, only that every shard that hadn't started when shard 1 failed
// is, that none starts after it, and that merged.xml holds exactly the
// cases of shard 1 and of the shards that ran before it.
TEST_F(KeepGoingTest, ENGINE018_S02_FailFastCancelsTheShardsThatHaventStartedAndStillMerges) {
    unittests("    fail_fast = true\n");
    auto r = run({"unittests"}, {}, 1);
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    const std::string text = shown();
    const std::string failed = line("shard1.xml");
    ASSERT_EQ(failed.rfind("failed ", 0), 0u) << text;
    const std::size_t failedAt = text.find(failed);
    const std::string merged = ReadFile(out("unittests/junit/merged.xml"));
    EXPECT_NE(merged.find("case1"), std::string::npos) << merged;
    for (const char* i : {"0", "2"}) {
        const std::string shard = std::string("shard") + i + ".xml";
        const std::string l = line(shard);
        if (l.empty()) {
            // Cancelled: it never ran, and the merge didn't get its report.
            EXPECT_EQ(merged.find(std::string("case") + i), std::string::npos) << merged;
            EXPECT_NE(merged.find("absent " + shard), std::string::npos) << merged;
        } else {
            // It ran, so before shard 1 failed: one job at a time, and none
            // starts after the failure.
            EXPECT_EQ(l.rfind("succeeded ", 0), 0u) << l << "\n" << text;
            EXPECT_LT(text.find(l), failedAt) << shard << " ran after shard 1 failed\n" << text;
            EXPECT_NE(merged.find(std::string("case") + i), std::string::npos) << merged;
        }
    }
    EXPECT_NE(line("merged.xml").find("after a failure"), std::string::npos) << text;
}

// ENGINE-003 rule 8: the failure policy applies when the failed job ends,
// before its CPUs are given to another job (ENGINE-005). With -j 1 the
// shard jobs wait for the one CPU; shards 0 and 1 fail, so whichever runs
// first fails while another shard waits. When the failed job gives back
// its CPU the build has already stopped, and, though the hook holds the
// failed job there a while, the waiting shards are cancelled: the other
// failing shard never runs, and no shard starts after the failure. When a
// shard started is in its report (stamp), not in the order of the lines: a
// succeeded line comes only once the job's work after its command is done,
// after it gave back its CPU (ENGINE-006 rule 14), so a shard that ran
// before the failed one may have its line after the failed line.
TEST_F(KeepGoingTest, ENGINE003_Rule8_AFailureStopsTheBuildBeforeTheFailedJobsCpusAreGivenBack) {
    unittests("    fail_fast = true\n    crashing  = \"0\"\n    stamp     = true\n");
    gopp::sync::Mutex mu;
    std::map<std::string, bool> stoppedAt;          // by job, whether the build had stopped when it gave back its CPUs
    std::map<std::string, std::int64_t> givenAt;    // and when, in Unix nanoseconds
    givenBack = [&](const std::string& job, bool stopped) {
        {
            std::lock_guard g(mu);
            stoppedAt.emplace(job, stopped);
            givenAt.emplace(job, gopp::time::Now().UnixNano());
        }
        // Were the build still scheduling, a waiting shard would take the
        // CPU and start now.
        if (!stopped) gopp::time::Sleep(300 * gopp::time::Millisecond);
    };
    auto r = run({"unittests"}, {}, 1);
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    const std::string text = shown();
    std::size_t failed = 0;
    std::string failedJob;
    for (const char* i : {"0", "1"}) {
        const std::string o = std::string("shard") + i + ".xml";
        if (line(o).rfind("failed ", 0) == 0) {
            ++failed;
            failedJob = job(o);
        }
    }
    ASSERT_EQ(failed, 1u) << "the first failure cancels the other failing shard, which hadn't started\n" << text;
    std::lock_guard g(mu);
    ASSERT_TRUE(givenAt.contains(failedJob)) << failedJob << " gave back no CPUs\n" << text;
    // Every shard that succeeded started before the failed shard gave back
    // its CPU, which is after the failure: the merge has its case and when
    // it started.
    const std::string merged = ReadFile(out("unittests/junit/merged.xml"));
    for (const char* i : {"0", "1", "2"}) {
        const std::string o = std::string("shard") + i + ".xml";
        if (line(o).rfind("succeeded ", 0) != 0) continue;
        const std::string mark = std::string("case") + i + " started ";
        const std::size_t at = merged.find(mark);
        ASSERT_NE(at, std::string::npos) << mark << "\n" << merged;
        const std::int64_t started = std::stoll(merged.substr(at + mark.size()));
        EXPECT_LT(started, givenAt[failedJob]) << "shard" << i << " started after the failure\n" << text << merged;
    }
    for (const char* i : {"0", "1"}) {
        const std::string o = std::string("shard") + i + ".xml";
        if (line(o).rfind("failed ", 0) != 0) continue;
        auto it = stoppedAt.find(job(o));
        ASSERT_NE(it, stoppedAt.end()) << job(o) << " gave back no CPUs\n" << text;
        EXPECT_TRUE(it->second) << job(o) << " gave back its CPU before the build stopped\n" << text;
    }
}

TEST_F(KeepGoingTest, ENGINE018_S03_WhenEveryShardSucceedsTheMergeIsAnOrdinaryCachedJob) {
    unittests("    failing = \"none\"\n");
    auto first = run({"unittests"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << shown();
    EXPECT_EQ(line("merged.xml").find("after a failure"), std::string::npos) << shown();
    EXPECT_NE(ReadFile(out("unittests/report/merged.xml")).find("case2"), std::string::npos) << "published under its fingerprint";
    auto second = run({"unittests"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << shown();
    for (const char* o : {"shard0.xml", "shard1.xml", "shard2.xml", "merged.xml"}) EXPECT_EQ(line(o), "") << o << " is a cache hit\n" << shown();
}

TEST_F(KeepGoingTest, ENGINE018_S04_AMergeAfterAFailureIsNeverCached) {
    ASSERT_EQ(run({"unittests"}).exit_code, 1) << shown();
    auto again = run({"unittests"});
    EXPECT_EQ(again.exit_code, 1) << errors(again) << shown();
    EXPECT_EQ(line("shard1.xml").rfind("failed ", 0), 0u) << shown();
    EXPECT_NE(line("merged.xml").find("after a failure"), std::string::npos) << shown();
    EXPECT_EQ(line("shard0.xml"), "") << "a cache hit\n" << shown();
    EXPECT_EQ(line("shard2.xml"), "") << "a cache hit\n" << shown();
    const std::string merged = ReadFile(out("unittests/junit/merged.xml"));
    // The hits' reports are staged from the local cache, the failed one's
    // from its session part.
    for (const char* c : {"case0", "case1", "case2"}) EXPECT_NE(merged.find(c), std::string::npos) << c << "\n" << merged;
}

TEST_F(KeepGoingTest, ENGINE018_S05_AFailureInAnotherTaskStopsTheShardsAndTheMerge) {
    write("build/rules/broken.rules", R"(rule broken {
  use host.jolttest
  job {
    outputs = ["lib.o"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "--sleep", "0.5", "--exit", "1", "${out}/lib.o", "lib.cpp:1: error"]
  }
  export objects {
    files: list<path> = outputs(".o")
  }
}
)");
    write("lib/jolt.build", "task lib {\n  use rule.broken\n}\n");
    unittests("    failing = \"none\"\n    sleep   = \"3\"\n");
    auto r = run({"unittests", "lib"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    EXPECT_NE(errors(r).find("lib@linux-amd64-gcc"), std::string::npos) << errors(r);
    EXPECT_EQ(line("merged.xml"), "") << "the merge is cancelled\n" << shown();
    EXPECT_FALSE(Exists(out("unittests/junit/merged.xml")));
}

TEST_F(KeepGoingTest, ENGINE018_S06_AnInterruptCancelsTheMerge) {
    unittests("    sleep = \"60\"\n");
    auto seen = std::make_shared<int>(-1);
    auto second = std::make_shared<std::optional<std::chrono::steady_clock::time_point>>();
    auto r = run({"unittests"}, [=](const BuildStatus& s) {
        if (*seen < 0) {
            // A shard's command must be running, not only listed as the
            // longest job: a first interrupt before it started cancels it
            // and ends the build before the second one is sent.
            if (s.running == 0 || s.longest.find(" job shard") == std::string::npos || s.longest_seconds < 0.5) return 0;
            *seen = 0;
            return 1;
        }
        if (++*seen != 2) return 0;
        *second = std::chrono::steady_clock::now();
        return 1;
    });
    // Measured from the second interrupt, not the build's start, which a
    // loaded machine delays: the shards' 60 s commands were stopped.
    ASSERT_TRUE(second->has_value()) << shown();
    EXPECT_LT(std::chrono::steady_clock::now() - **second, std::chrono::seconds(40)) << "the shards were stopped";
    EXPECT_EQ(r.exit_code, 130) << errors(r) << shown();
    EXPECT_EQ(line("merged.xml"), "") << shown();
    EXPECT_FALSE(Exists(out("unittests/junit/merged.xml")));
    EXPECT_FALSE(Exists(out("unittests/junit/shard0.xml")));
}

TEST_F(KeepGoingTest, ENGINE018_S07_AShardThatCrashedWithoutAReportIsSkippedByTheMerge) {
    unittests("    failing  = \"none\"\n    crashing = \"1\"\n");
    auto r = run({"unittests"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    EXPECT_EQ(line("shard1.xml").rfind("failed ", 0), 0u) << shown();
    const std::string merged = ReadFile(out("unittests/junit/merged.xml"));
    EXPECT_NE(merged.find("case0"), std::string::npos) << merged;
    EXPECT_NE(merged.find("case2"), std::string::npos) << merged;
    EXPECT_NE(merged.find("absent shard1.xml"), std::string::npos) << "not in its sandbox\n" << merged;
    EXPECT_FALSE(Exists(out("unittests/junit/shard1.xml")));
}

TEST_F(KeepGoingTest, ENGINE018_S09_AfterFailureOnAJobThatReadsNoJobsOutputsIsAnError) {
    write("build/rules/lonely.rules", R"(rule lonely {
  use host.jolttest
  job {
    after_failure = true
    inputs        = ["data.txt"]
    outputs       = ["copy.txt"]
    run           = ["${host.jolttest}", "__jolt-test", "copy", "data.txt", "${out}/copy.txt"]
  }
}
)");
    write("lonely/jolt.build", "task lonely {\n  use rule.lonely\n}\n");
    write("lonely/data.txt", "x\n");
    auto r = run({"lonely"});
    EXPECT_NE(r.exit_code, 0) << shown();
    const std::string e = errors(r);
    EXPECT_NE(e.find("build/rules/lonely.rules:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("rule.lonely"), std::string::npos) << e;
    EXPECT_NE(e.find("the job of rule.lonely that writes copy.txt has after_failure = true but reads no other job's outputs"), std::string::npos) << e;
}

// Rule 1: neither field is part of the job's fingerprint.
TEST_F(KeepGoingTest, ENGINE018_Rule1_TheFieldsArentPartOfTheFingerprint) {
    unittests("    failing = \"none\"\n");
    ASSERT_EQ(run({"unittests"}).exit_code, 0) << shown();
    // keep_going false now: the shard jobs are the same jobs, cache hits.
    unittests("    failing   = \"none\"\n    fail_fast = true\n");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << shown();
    for (const char* o : {"shard0.xml", "shard1.xml", "shard2.xml", "merged.xml"}) EXPECT_EQ(line(o), "") << o << "\n" << shown();
}
