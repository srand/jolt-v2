// Tests of the machine-wide CPU limit (ENGINE-005) and of the CPUs a job
// sees (SANDBOX-002).
#include "engine/cpus.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <vector>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

class CpusTest : public ::testing::Test {
protected:
    fs::path dir;
    void SetUp() override {
        dir = fs::temp_directory_path() / ("jolt-cpus-" + std::to_string(::getpid()) + "-" +
                                           ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
    }
    void TearDown() override { fs::remove_all(dir); }
};

// Runs jobs on threads, each holding n CPUs for hold, and returns the most
// CPUs held at once.
int maxHeld(std::vector<CpuSlots*> slots, int jobs, int n, std::chrono::milliseconds hold) {
    std::atomic<int> held{0}, peak{0};
    std::vector<std::thread> ts;
    for (int k = 0; k < jobs; ++k) {
        ts.emplace_back([&, k] {
            CpuGrant g = slots[k % slots.size()]->Acquire(n);
            int now = held += static_cast<int>(g.Cpus().size());
            for (int p = peak; now > p && !peak.compare_exchange_weak(p, now);) {
            }
            std::this_thread::sleep_for(hold);
            held -= static_cast<int>(g.Cpus().size());
        });
    }
    for (auto& t : ts) t.join();
    return peak;
}

}  // namespace

TEST_F(CpusTest, ENGINE005_S03_AtMostOneExecutingJobPerCpu) {
    CpuSlots slots(dir, 4);
    EXPECT_LE(maxHeld({&slots}, 10, 1, std::chrono::milliseconds(50)), 4);
}

TEST_F(CpusTest, ENGINE005_S04_TheLimitIsSharedByEveryBuildOnTheMachine) {
    CpuSlots a(dir, 4), b(dir, 4);  // two builds, sharing the slots
    EXPECT_LE(maxHeld({&a, &b}, 10, 1, std::chrono::milliseconds(50)), 4);
}

TEST_F(CpusTest, ENGINE005_S10_AJobTakesAsManyCpusAsItDeclares) {
    CpuSlots slots(dir, 4);
    CpuGrant g = slots.Acquire(3);
    EXPECT_EQ(g.Cpus().size(), 3u);
}

TEST_F(CpusTest, ENGINE005_S11_MoreThanTheLimitGetsTheWholeLimit) {
    CpuSlots slots(dir, 4);
    CpuGrant g = slots.Acquire(16);
    EXPECT_EQ(g.Cpus().size(), 4u);
}

TEST_F(CpusTest, ReleasedCpusCanBeTakenAgain) {
    CpuSlots slots(dir, 1);
    { CpuGrant g = slots.Acquire(1); }
    CpuGrant again = slots.Acquire(1);
    EXPECT_EQ(again.Cpus(), std::vector<int>{0});
}

TEST_F(CpusTest, ENGINE005_S14_AJobThatHasWaitedTooLongStartsBeforeNewerJobs) {
    CpuSlots slots(dir, 2);
    std::atomic<bool> stop{false}, bigGot{false};
    // Small jobs that keep one CPU busy each, one after another.
    std::vector<std::thread> small;
    for (int k = 0; k < 2; ++k) {
        small.emplace_back([&] {
            while (!stop) {
                CpuGrant g = slots.Acquire(1, std::chrono::seconds(60));
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::thread big([&] {
        CpuGrant g = slots.Acquire(2, std::chrono::seconds(1));  // starving after 1 s
        bigGot = true;
    });
    for (int k = 0; k < 100 && !bigGot; ++k) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop = true;
    big.join();
    for (auto& t : small) t.join();
    EXPECT_TRUE(bigGot) << "the job that needs both CPUs got them within 5 s";
}

TEST(SANDBOX002, S04_AJobSeesTheNumberOfCpusItWasGiven) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (LogicalCpus() < 2) GTEST_SKIP() << "needs two CPUs";
    const char* home = std::getenv("HOME");
    fs::path dir = fs::path(home ? home : ".") / ".cache/jolt-tests" / ("cpus-" + std::to_string(::getpid()));
    for (const char* d : {"out", "tmp", "home", "scratch"}) fs::create_directories(dir / d);
    jolt::sandbox::Spec s;
    s.argv = {"nproc"};
    s.env = {{"PATH", "/usr/bin:/bin"}};
    s.cwd = dir / "out";
    for (const char* sys : {"/usr", "/bin", "/lib", "/lib64"}) {
        if (fs::exists(sys)) s.mounts.push_back({sys, false});
    }
    s.mounts.push_back({dir / "out", true});
    s.tmp = dir / "tmp";
    s.home = dir / "home";
    s.scratch = dir / "scratch";
    s.cpus = {0, 1};
    auto r = jolt::sandbox::Run(s);
    fs::remove_all(dir);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.output, "2\n");
}
