// The CPUs, memory and time a job declares (DSL-014), through the build
// session on real workspaces.
#include "engine/cpus.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <thread>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

using namespace jolt::engine;
namespace fs = std::filesystem;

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
    fs::path ws, cache;

    void SetUp() override {
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("resources-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
  cores     = 4
}
)");
        write("build/rules/lto.rules", ltoRule);
        write("app/main.cpp", "int main() { return 0; }\n");
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(ws.parent_path(), ec);
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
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
    std::ifstream f(ws / ".jolt/out/linux-amd64-gcc/app/n/n");
    std::stringstream ss;
    ss << f.rdbuf();
    EXPECT_EQ(ss.str(), "2\n");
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
    run     = ["${host.jolttest}", "__jolt-test", "write", "--sleep", "0.3", "${out}/n", "${cpus}"]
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
    o.cpu_slots_dir = ws.parent_path() / "cpus";  // this build's alone
    o.jobs = 4;
    // The most CPUs of the machine's limit taken at once: the slots' lock
    // files that are locked, while the build runs.
    std::atomic<bool> done{false};
    std::atomic<int> peak{0};
    std::thread watch([&] {
        while (!done) {
            int locked = 0;
            for (int cpu = 0; cpu < *o.cpus; ++cpu) {
                int fd = ::open((o.cpu_slots_dir / std::format("cpu{}", cpu)).c_str(), O_RDWR | O_CLOEXEC);
                if (fd < 0) continue;
                if (::flock(fd, LOCK_EX | LOCK_NB) != 0) ++locked;
                ::close(fd);
            }
            peak = std::max(peak.load(), locked);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
    auto r = RunSession(o);
    done = true;
    watch.join();
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_LE(peak.load(), 4);
    EXPECT_GE(peak.load(), 2) <<"the build's jobs run in parallel up to -j";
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
    std::ifstream f(ws / ".jolt/out/linux-amd64-gcc/app/n/n");
    std::stringstream ss;
    ss << f.rdbuf();
    EXPECT_EQ(ss.str(), "-flto=2\n");
}
