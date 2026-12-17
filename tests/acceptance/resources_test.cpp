// The CPUs, memory and time a job declares (DSL-014), through the build
// session on real workspaces.
#include "engine/cpus.hpp"
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/chan.hpp>
#include <gopp/os.hpp>
#if !defined(_WIN32)
#include <gopp/pty.hpp>
#endif
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/term.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <format>
#include <optional>
#include <sstream>


using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* ltoRule = R"(rule lto_link {
  param objects: list<path> = []
  job {
    inputs  = objects
    outputs = ["app"]
    resources {
      cpus   = 8
      memory = 12 GiB
    }
    run = ["g++", "-flto=${cpus}", "-o", "${out}/app"] + objects
  }
}
rule plain {
  job {
    outputs = ["out"]
    run     = ["cc"]
  }
}
)";

constexpr std::int64_t GiB = 1LL << 30;

class ResourcesTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "resources-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
  cores     = 4
}
)");
        write("build/rules/lto.rules", ltoRule);
        write("app/main.cpp", "int main() { return 0; }\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    SessionResult run(std::vector<std::string> requests, bool jobs = false) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The most jobs of lib0..lib<n-1> that ran at once, from when each says
    // it ran: the "<start> <end>" of __jolt-test interval in lib<k>/n/n, in
    // nanoseconds of the monotonic clock.
    int peakRunning(int n = 10) const {
        std::vector<std::pair<long long, int>> events;  // time, +1 start or -1 end
        for (int k = 0; k < n; ++k) {
            std::istringstream f(ReadFile(Join(ws, std::format(".jolt/out/linux-amd64-gcc/lib{}/n/n", k))));
            long long start = 0, end = 0;
            if (f >> start >> end) {
                events.push_back({start, 1});
                events.push_back({end, -1});
            }
        }
        std::sort(events.begin(), events.end());  // an end before a start at the same time
        int running = 0, peak = 0;
        for (const auto& [t, d] : events) peak = std::max(peak, running += d);
        return peak;
    }
    // The jobs of the task instance of app, of this kind.
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        for (const auto& i : r.instances) {
            if (i.task != "app") continue;
            for (const auto& j : i.jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    // A rules file whose resources block, on line 5, holds field.
    void bigRule(const std::string& field) {
        write("build/rules/big.rules", "rule big {\n  job {\n    outputs = [\"x\"]\n    resources {\n      " + field + "\n    }\n    run = [\"cc\"]\n  }\n}\n");
        write("app/jolt.build", "task app {\n  use rule.big\n}\n");
    }
};

}  // namespace

TEST_F(ResourcesTest, DSL014_S01_AJobsOwnResourcesBlockSetsItsResources) {
    write("app/jolt.build", "task app {\n  use rule.lto_link\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto link = jobs(r, "job");
    ASSERT_EQ(link.size(), 1u);
    EXPECT_EQ(link[0]->resources.cpus, 8);
    EXPECT_EQ(link[0]->resources.memory, 12 * GiB);
}

TEST_F(ResourcesTest, DSL014_S02_AJobWithoutAResourcesBlockNeeds1CpuAndReservesNoMemory) {
    write("app/jolt.build", "task app {\n  use rule.plain\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto j = jobs(r, "job");
    ASSERT_EQ(j.size(), 1u);
    EXPECT_EQ(j[0]->resources.cpus, 1);
    EXPECT_FALSE(j[0]->resources.memory);
    EXPECT_EQ(j[0]->resources.timeout, 3600);  // 1 h (SANDBOX-003)
}

TEST_F(ResourcesTest, DSL014_S03_ATaskOverridesResourcesByJobKindFieldByField) {
    write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  cxx.sources = ["main.cpp"]
  resources { memory = 1 GiB }
  resources cxx.link {
    memory = 16 GiB
    cpus   = 4
  }
}
)");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto links = jobs(r, "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_EQ(links[0]->resources.cpus, 4);
    EXPECT_EQ(links[0]->resources.memory, 16 * GiB);
    auto compiles = jobs(r, "cxx.compile");
    ASSERT_FALSE(compiles.empty());
    for (const auto* c : compiles) {
        EXPECT_EQ(c->resources.cpus, 1);
        EXPECT_EQ(c->resources.memory, 1 * GiB);
    }
}

TEST_F(ResourcesTest, DSL014_S04_ATasksResourcesBlockBeatsTheRulesOwnValues) {
    write("app/jolt.build", "task app {\n  use rule.lto_link\n  resources job { cpus = 2 }\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto link = jobs(r, "job");
    ASSERT_EQ(link.size(), 1u);
    EXPECT_EQ(link[0]->resources.cpus, 2);
    EXPECT_EQ(link[0]->resources.memory, 12 * GiB);
}

TEST_F(ResourcesTest, DSL014_S05_ChangingResourcesDoesntChangeFingerprints) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("app/jolt.build", "task app {\n  use rule.lto_link\n}\n");
    auto fingerprint = [&] {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        auto r = InspectTask(o, "app", InspectLevel::debug);
        EXPECT_TRUE(r.inspection) << (r.errors.empty() ? "" : r.errors[0]);
        return r.inspection && !r.inspection->jobs.empty() ? r.inspection->jobs[0].fingerprint.value_or("") : std::string();
    };
    std::string before = fingerprint();
    EXPECT_FALSE(before.empty());
    std::string text = ltoRule;
    text.replace(text.find("cpus   = 8"), 10, "cpus   = 16");
    text.replace(text.find("memory = 12 GiB"), 15, "memory = 24 GiB");
    write("build/rules/lto.rules", text);
    EXPECT_EQ(fingerprint(), before);
}

TEST_F(ResourcesTest, DSL014_S06_ADecimalSizeUnitIsAnErrorSuggestingTheBinaryOne) {
    bigRule("memory = 12 GB");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/big.rules:5:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("12 GB: use 12 GiB"), std::string::npos) << errors(r);
}

TEST_F(ResourcesTest, DSL014_S07_AResourcesBlockCantReadConfigurationAttributes) {
    bigRule("cpus = config.cores");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/big.rules:5:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"cores\""), std::string::npos) << errors(r);
}

TEST_F(ResourcesTest, DSL014_S08_InvalidResourcesAreErrors) {
    for (auto [field, name, what] : {std::tuple{"cpus = 0", "cpus", "0"}, std::tuple{"memory = 0 B", "memory", "0 B"},
                                     std::tuple{"gpus = 1", "gpus", "no field"}}) {
        bigRule(field);
        auto r = run({"app"});
        EXPECT_EQ(r.exit_code, 1) << field;
        std::string e = errors(r);
        EXPECT_NE(e.find("build/rules/big.rules:5:"), std::string::npos) << e;
        EXPECT_NE(e.find(std::string("\"") + name + "\""), std::string::npos) << e;
        EXPECT_NE(e.find(what), std::string::npos) << e;
    }
}

TEST_F(ResourcesTest, DSL014_AParamCanSetResources) {
    write("build/rules/big.rules", R"(rule big {
  param jobs: int = 3
  job {
    outputs = ["x"]
    resources { cpus = jobs }
    run = ["cc"]
  }
}
)");
    write("app/jolt.build", "task app {\n  use rule.big { jobs = 6 }\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobs(r, "job").at(0)->resources.cpus, 6);
}

TEST_F(ResourcesTest, DSL014_S09_ATaskNamingAnUnknownJobKindIsAnError) {
    write("app/jolt.build", "task app {\n  use rule.lto_link\n  resources cxx.lnk { memory = 8 GiB }\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("app/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"cxx.lnk\""), std::string::npos) << errors(r);
}

TEST_F(ResourcesTest, DSL014_AKindNoJobOfTheTaskHasIsAllowed) {
    write("app/jolt.build", "task app {\n  use rule.lto_link\n  resources cxx.compile { cpus = 2 }\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobs(r, "job").at(0)->resources.cpus, 8);
}

TEST_F(ResourcesTest, DSL014_S10_DurationLiterals) {
    bigRule("timeout = 90 s");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobs(r, "job").at(0)->resources.timeout, 90);
    bigRule("timeout = 2 h");
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobs(r, "job").at(0)->resources.timeout, 7200);
    bigRule("timeout = 30 m");
    r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/big.rules:5:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("30 m: use 30 min"), std::string::npos) << errors(r);
    bigRule("timeout = 0 s");
    r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"timeout\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("0 s"), std::string::npos) << errors(r);
}

TEST_F(ResourcesTest, DSL014_TheCpusPlaceholderIsTheNumberOfCpusGiven) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (LogicalCpus() < 2) GTEST_SKIP() << "needs two CPUs";
    jolt::testing::HelperOnPath();  // host jolttest
    write("build/rules/two.rules", R"(host jolttest

rule two {
  use host.jolttest
  job {
    outputs = ["n"]
    resources { cpus = 2 }
    run = ["${host.jolttest}", "__jolt-test", "write", "${out}/n", "${cpus}"]
  }
  export n { files = outputs("n") }
}
)");
    write("app/jolt.build", "task app {\n  use rule.two\n}\n");
    auto r = run({"app"}, /*jobs=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/n/n")), "2\n");
}

// jolt build -j (ENGINE-005), through the build session.
TEST_F(ResourcesTest, ENGINE005_S15_MinusJLimitsTheCpusOneBuildUses) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (LogicalCpus() < 5) GTEST_SKIP() << "needs a CPU limit above -j 4";
    jolt::testing::HelperOnPath();  // host jolttest
    write("build/rules/slow.rules", R"(host jolttest

rule slow {
  use host.jolttest
  job {
    outputs = ["n"]
    resources { cpus = 1 }
    run = ["${host.jolttest}", "__jolt-test", "interval", "${out}/n", "0.3"]
  }
  export n { files = outputs("n") }
}
)");
    std::vector<std::string> requests;
    for (int k = 0; k < 10; ++k) {
        write(std::format("lib{}/jolt.build", k), std::format("task lib{} {{\n  use rule.slow\n}}\n", k));
        requests.push_back(std::format("lib{}", k));
    }
    SessionOptions o;
    o.cwd = ws;
    o.requests = requests;
    o.cache_dir = cache;
    o.cpus = LogicalCpus();
    o.cpu_slots_dir = Join(Dir(ws), "cpus");  // this build's alone
    o.jobs = 4;
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // The most CPUs taken at once: each job takes one, so the most jobs
    // that ran at once, from the times each wrote.
    int peak = peakRunning();
    EXPECT_LE(peak, 4);
    EXPECT_GE(peak, 2) << "the build's jobs run in parallel up to -j";
}

TEST_F(ResourcesTest, ENGINE005_S29_OnlyJobsThatHoldTheirCpusHaveAStagingDirectory) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    jolt::testing::HelperOnPath();  // host jolttest
    write("build/rules/slow.rules", R"(host jolttest

rule slow {
  use host.jolttest
  job {
    outputs = ["n"]
    resources { cpus = 1 }
    run = ["${host.jolttest}", "__jolt-test", "interval", "${out}/n", "0.2"]
  }
  export n { files = outputs("n") }
}
)");
    std::vector<std::string> requests;
    for (int k = 0; k < 10; ++k) {
        write(std::format("lib{}/jolt.build", k), std::format("task lib{} {{\n  use rule.slow\n}}\n", k));
        requests.push_back(std::format("lib{}", k));
    }
    SessionOptions o;
    o.cwd = ws;
    o.requests = requests;
    o.cache_dir = cache;
    o.cpus = 1;
    o.cpu_slots_dir = Join(Dir(ws), "cpus");  // this build's alone
    // The most staging directories in the local cache at once, while the
    // build runs, looked at every millisecond.
    std::atomic<bool> done{false};
    std::atomic<int> peak{0};
    gopp::sync::WaitGroup watching;
    watching.Go([&] {
        while (!done.load()) {
            int stages = 0;
            for (const auto& name : ReadDirNames(Join(cache, "jobs"))) {
                if (IsDir(Join(cache, "jobs", name))) ++stages;
            }
            if (stages > peak.load()) peak = stages;
            gopp::time::Sleep(gopp::time::Millisecond);
        }
    });
    auto r = RunSession(o);
    done = true;
    watching.Wait();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(peakRunning(), 1);
    EXPECT_EQ(peak.load(), 1) << "a staging directory for each job that holds its CPU, and only for it";
}

// The same for what a job gathers to stage (ENGINE-005, IDENT-002): the
// contents of its candidate headers and the files its sandbox shows, which
// a job that waits for its CPUs doesn't hold, so that thousands of ready
// compiles don't each hold their candidate headers.
TEST_F(ResourcesTest, ENGINE005_S29_OnlyJobsThatHoldTheirCpusGatherTheirCandidates) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    jolt::testing::HelperOnPath();  // host jolttest
    // A job with candidates and a depfile counts as a compile (IDENT-002);
    // its command takes 0.2 s and writes a depfile, its output, that names
    // none of them.
    write("build/rules/slow.rules", R"(host jolttest

rule slow {
  use host.jolttest
  job {
    candidates = glob("h/*.h")
    depfile    = "deps.d"
    outputs    = ["deps.d"]
    resources { cpus = 1 }
    run = ["${host.jolttest}", "__jolt-test", "write", "--sleep", "0.2", "${out}/deps.d", "deps.d:"]
  }
  export n { files = outputs("deps.d") }
}
)");
    std::vector<std::string> requests;
    for (int k = 0; k < 10; ++k) {
        write(std::format("lib{}/jolt.build", k), std::format("task lib{} {{\n  use rule.slow\n}}\n", k));
        for (int h = 0; h < 20; ++h) write(std::format("lib{}/h/h{}.h", k, h), std::format("#define H{} {}\n", h, k));
        requests.push_back(std::format("lib{}", k));
    }
    SessionOptions o;
    o.cwd = ws;
    o.requests = requests;
    o.cache_dir = cache;
    o.cpus = 1;
    o.cpu_slots_dir = Join(Dir(ws), "cpus");  // this build's alone
    ResetPeakStagingJobs();
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(PeakStagingJobs(), 1u) << "the candidates of each job that holds its CPU, and only of it";
}

TEST_F(ResourcesTest, CACHE001_S15_TheStagingDirectoryOfAJobThatAnotherBuildRunsIsKept) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    jolt::testing::HelperOnPath();  // host jolttest
    write("build/rules/slow.rules", R"(host jolttest

rule slow {
  use host.jolttest
  job {
    outputs = ["n"]
    run     = ["${host.jolttest}", "__jolt-test", "interval", "${out}/n", "10"]
  }
  export n { files = outputs("n") }
}
rule quick {
  use host.jolttest
  job {
    outputs = ["n"]
    run     = ["${host.jolttest}", "__jolt-test", "interval", "${out}/n", "0"]
  }
  export n { files = outputs("n") }
}
)");
    write("lib0/jolt.build", "task lib0 {\n  use rule.slow\n}\n");
    write("lib1/jolt.build", "task lib1 {\n  use rule.quick\n}\n");
    auto options = [&](const std::string& request) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = {request};
        o.cache_dir = cache;
        o.cpu_slots_dir = Join(Dir(ws), "cpus");  // these builds' alone
        return o;
    };
    // One build runs lib0's job, which takes 10 s: long enough for the
    // second build to run while it does, even on a loaded machine.
    SessionResult first;
    std::atomic<bool> finished{false};
    gopp::sync::WaitGroup running;
    running.Go([&] {
        first = RunSession(options("lib0"));
        finished = true;
    });
    std::string stage;
    while (stage.empty() && !finished.load()) {
        for (const auto& name : ReadDirNames(Join(cache, "jobs"))) {
            if (IsDir(Join(cache, "jobs", name))) stage = Join(cache, "jobs", name);
        }
        if (stage.empty()) gopp::time::Sleep(gopp::time::Millisecond);
    }
    // Another build opens the local cache meanwhile.
    std::optional<SessionResult> second;
    if (!stage.empty()) second = RunSession(options("lib1"));
    const bool kept = !stage.empty() && IsDir(Join(stage, "out"));
    const bool firstStillRan = !finished.load();
    running.Wait();
    ASSERT_FALSE(stage.empty()) << "lib0's job was never staged: " << errors(first);
    ASSERT_TRUE(firstStillRan) << "lib0's job ended before the second build did: the test needs it running";
    EXPECT_EQ(second->exit_code, 0) << errors(*second);
    EXPECT_TRUE(kept) << stage;
    ASSERT_EQ(first.exit_code, 0) << errors(first);
    EXPECT_FALSE(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/lib0/n/n")).empty());
}

TEST_F(ResourcesTest, ENGINE005_S16_AJobThatNeedsMoreCpusThanMinusJGetsMinusJ) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (LogicalCpus() < 2) GTEST_SKIP() << "needs two CPUs";
    jolt::testing::HelperOnPath();  // host jolttest
    write("build/rules/wide.rules", R"(host jolttest

rule wide {
  use host.jolttest
  job {
    outputs = ["n"]
    resources { cpus = 8 }
    run = ["${host.jolttest}", "__jolt-test", "write", "${out}/n", "-flto=${cpus}"]
  }
  export n { files = outputs("n") }
}
)");
    write("app/jolt.build", "task app {\n  use rule.wide\n}\n");
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"app"};
    o.cache_dir = cache;
    o.jobs = 2;
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/n/n")), "-flto=2\n");
}

// The external jobserver (ENGINE-005), through the build session.
namespace {

// A FIFO holding tokens bytes '+', and a file that keeps it open.
#if !defined(_WIN32)
struct Fifo {
    std::string path;
    gopp::ptr<gopp::os::File> f;
    Fifo(const std::string& p, int tokens) : path(p) {
        MkdirAll(Dir(p));
        gopp::syscall::Mkfifo(p, 0600);
        f = gopp::os::OpenFile(p, gopp::os::O_RDWR_ | gopp::syscall::O_NONBLOCK_, 0).first;
        for (int k = 0; f && k < tokens; ++k) {
            if (f->WriteString("+").first != 1) break;
        }
    }
    ~Fifo() {
        if (f) f->Close();
    }
    // The tokens it holds now, read and written back.
    int Tokens() {
        if (!f) return -1;
        std::string got;
        // What it holds, without waiting for more: the descriptor is
        // non-blocking, so a read of the empty FIFO fails with EAGAIN.
        auto [rc, err] = f->SyscallConn();
        if (err) return -1;
        rc->Control([&](gopp::uintptr fd) {
            std::array<gopp::byte, 1> c{};
            while (gopp::syscall::Read(static_cast<int>(fd), c).first == 1) got += static_cast<char>(c[0]);
        });
        if (!got.empty() && f->WriteString(got).first != static_cast<gopp::isize>(got.size())) return -1;
        return static_cast<int>(got.size());
    }
};
#endif

std::string slurp(const std::string& p) {
    return ReadFile(p);
}

}  // namespace

class JobserverTest : public ResourcesTest {
protected:
    // 10 independent tasks lib0..lib9 whose job sleeps 0.3 s and writes
    // when it ran; their requests.
    std::vector<std::string> slowTasks() {
        write("build/rules/slow.rules", R"(rule slow {
  use host.jolttest
  job {
    outputs = ["n"]
    run     = ["${host.jolttest}", "__jolt-test", "interval", "${out}/n", "0.3"]
  }
  export n { files = outputs("n") }
}
)");
        std::vector<std::string> requests;
        for (int k = 0; k < 10; ++k) {
            write(std::format("lib{}/jolt.build", k), std::format("task lib{} {{\n  use rule.slow\n}}\n", k));
            requests.push_back(std::format("lib{}", k));
        }
        return requests;
    }
    // The task ext, whose job runs make: the helper, as a jobserver client
    // that writes its MAKEFLAGS and takes and gives back a slot.
    void makeTask() {
        write("build/rules/make.rules", R"(rule make {
  use host.jolttest
  job {
    outputs = ["seen"]
    run     = ["${host.jolttest}", "__jolt-test", "jobserver", "${out}/seen"]
  }
  export seen { files = outputs("seen") }
}
)");
        write("ext/jolt.build", "task ext {\n  use rule.make\n}\n");
    }
    std::string seen() { return slurp(Join(ws, ".jolt/out/linux-amd64-gcc/ext/seen/seen")); }
    SessionOptions options(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.cpus = LogicalCpus();
        o.cpu_slots_dir = Join(Dir(ws), "cpus");  // this build's alone
        o.environment = std::vector<std::pair<std::string, std::string>>{};  // no MAKEFLAGS
        return o;
    }
    // Runs the session and returns the most jobs of lib0..lib9 that ran at
    // once, from when each says it ran.
    std::pair<SessionResult, int> runCounting(const SessionOptions& o) {
        auto r = RunSession(o);
        int peak = peakRunning();
        return {std::move(r), peak};
    }
    void SetUp() override {
        ResourcesTest::SetUp();
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        jolt::testing::HelperOnPath();  // host jolttest
        write("build/rules/hosts.rules", "host jolttest\n");
    }
};

TEST_F(JobserverTest, ENGINE005_S18_JobsTakeTheirSlotsFromAnExternalJobserver) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    if (LogicalCpus() < 5) GTEST_SKIP() << "needs a CPU limit above 4";
    Fifo fifo(Join(Dir(ws), "js"), 3);
    SessionOptions o = options(slowTasks());
    o.jobserver = fifo.path;
    auto [r, peak] = runCounting(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_LE(peak, 4) << "3 tokens and jolt's implicit slot";
    EXPECT_GE(peak, 2) << "the build's jobs run in parallel up to the jobserver's slots";
    EXPECT_EQ(fifo.Tokens(), 3) << "the FIFO holds its 3 tokens again when the build ends";
#endif
}

TEST_F(JobserverTest, ENGINE005_S19_ABuildStartedByMakeUsesMakesJobserver) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    if (LogicalCpus() < 3) GTEST_SKIP() << "needs a CPU limit above 2";
    Fifo fifo(Join(Dir(ws), "js"), 1);
    SessionOptions o = options(slowTasks());
    o.environment = std::vector<std::pair<std::string, std::string>>{{"MAKEFLAGS", "-j2 --jobserver-auth=fifo:" + fifo.path}};
    auto [r, peak] = runCounting(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_LE(peak, 2);
    EXPECT_EQ(peak, 2) << "the token and the implicit slot";
    EXPECT_EQ(fifo.Tokens(), 1);
#endif
}

TEST_F(JobserverTest, ENGINE005_AMakeflagsJobserverThatCantBeUsedIsIgnoredWithAWarning) {
    write("app/jolt.build", "task app {\n  use rule.plain\n}\n");
    for (std::string flags : {"--jobserver-auth=3,4", "--jobserver-auth=fifo:/nonexistent/js"}) {
        SessionOptions o = options({"app"});
        o.run_jobs = false;
        o.environment = std::vector<std::pair<std::string, std::string>>{{"MAKEFLAGS", flags}};
        auto r = RunSession(o);
        EXPECT_EQ(r.exit_code, 0) << errors(r);
        std::string notes;
        for (const auto& n : r.notes) notes += n + "\n";
        EXPECT_NE(notes.find("warning"), std::string::npos) << flags << ": " << notes;
        EXPECT_NE(notes.find("MAKEFLAGS"), std::string::npos) << flags << ": " << notes;
    }
}

TEST_F(JobserverTest, ENGINE005_S20_ACharacterDeviceServesAsTheJobserver) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    // A pseudo-terminal's slave is a character device; this test writes
    // what comes out of the master back into it, so that it behaves like a
    // FIFO holding 7 tokens, as the jobserver /dev/steve does.
    auto [master, slave, perr] = gopp::pty::Open();
    if (perr) GTEST_SKIP() << "no pseudo-terminals";
    std::string dev(slave->Name().view());
    gopp::term::MakeRaw(static_cast<int>(slave->Fd()));
    ASSERT_EQ(master->WriteString("+++++++").first, 7);
    // The relay, until the master's read deadline stops it.
    auto relayed = gopp::make_chan<bool>();
    gopp::go([master, relayed] {
        std::array<gopp::byte, 64> buf{};
        for (;;) {
            auto [n, err] = master->Read(buf);
            if (n > 0 && master->Write(std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n))).first != n) break;
            if (err) break;
        }
        relayed.close();
    });
    makeTask();
    std::vector<std::string> requests = slowTasks();
    requests.push_back("ext");
    SessionOptions o = options(requests);
    o.jobserver = dev;
    auto [r, peak] = runCounting(o);
    master->SetReadDeadline(gopp::time::Now());
    relayed.recv();
    slave->Close();
    master->Close();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    if (LogicalCpus() >= 9) {
        EXPECT_LE(peak, 8) << "7 tokens and the implicit slot";
    }
    EXPECT_GE(peak, 2);
    // The job reached the device in its sandbox, through MAKEFLAGS.
    EXPECT_EQ(seen(), "MAKEFLAGS=--jobserver-auth=fifo:" + dev + "\ntoken\n");
#endif
}

TEST_F(JobserverTest, ENGINE005_S21_JobsPassTheJobserverToMakeInsideThem) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    Fifo fifo(Join(Dir(ws), "js"), 3);
    makeTask();
    SessionOptions o = options({"ext"});
    o.jobserver = fifo.path;
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(seen(), "MAKEFLAGS=--jobserver-auth=fifo:" + fifo.path + "\ntoken\n")
        << "make inside reads a token from the FIFO";
    EXPECT_EQ(fifo.Tokens(), 3);
    ASSERT_EQ(r.instances.size(), 1u);
    auto with = r.instances[0].fingerprints;
    // Without --jobserver: the same fingerprint, so a cache hit.
    o.jobserver.reset();
    auto again = RunSession(o);
    ASSERT_EQ(again.exit_code, 0) << errors(again);
    ASSERT_EQ(again.instances.size(), 1u);
    EXPECT_EQ(again.instances[0].fingerprints, with);
    EXPECT_EQ(seen(), "MAKEFLAGS=--jobserver-auth=fifo:" + fifo.path + "\ntoken\n") << "not run again";
#endif
}

TEST_F(JobserverTest, ENGINE005_S22_MinusJOverridesTheJobserver) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    if (LogicalCpus() < 3) GTEST_SKIP() << "needs a CPU limit above 2";
    // No tokens: with the jobserver, one job at a time.
    Fifo fifo(Join(Dir(ws), "js"), 0);
    makeTask();
    std::vector<std::string> requests = slowTasks();
    requests.push_back("ext");
    SessionOptions o = options(requests);
    o.environment = std::vector<std::pair<std::string, std::string>>{{"MAKEFLAGS", "--jobserver-auth=fifo:" + fifo.path}};
    o.jobs = 2;
    auto [r, peak] = runCounting(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(peak, 2) << "-j 2, not the jobserver's single slot";
    EXPECT_EQ(seen(), "MAKEFLAGS=\n") << "jobs get no MAKEFLAGS jobserver";
#endif
}

TEST_F(JobserverTest, ENGINE005_S23_AJobserverPathThatIsntAFifoOrCharacterDeviceIsAnError) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    write("app/jolt.build", "task app {\n  use rule.plain\n}\n");
    SessionOptions o = options({"app"});
    o.jobserver = "/etc/hosts";
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("--jobserver"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"/etc/hosts\""), std::string::npos) << errors(r);
#endif
}

TEST_F(JobserverTest, ENGINE005_S25_ABuildConfiguredWithAnotherLimitWarnsAndUsesTheRecordedOne) {
    write("app/jolt.build", "task app {\n  use rule.plain\n}\n");
    SessionOptions o = options({"app"});
    o.run_jobs = false;
    // A worker with the CPU limit 8 has a job running.
    CpuSlots worker(o.cpu_slots_dir, 8);
    CpuGrant running = worker.Acquire(1);
    o.cpus = 4;
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string notes;
    for (const auto& n : r.notes) notes += n + "\n";
    EXPECT_NE(notes.find("warning"), std::string::npos) << notes;
    EXPECT_NE(notes.find(" 4"), std::string::npos) << notes;
    EXPECT_NE(notes.find(" 8"), std::string::npos) << notes;
}
