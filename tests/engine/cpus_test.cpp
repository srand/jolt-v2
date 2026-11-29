// Tests of the machine-wide CPU limit (ENGINE-005) and of the CPUs a job
// sees (SANDBOX-002).
#include "engine/cpus.hpp"
#include "sandbox/helper.hpp"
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

// jolt build -j (ENGINE-005): each build's jobs take at most -j CPUs, on
// top of the machine's limit.
namespace {

void raise(std::atomic<int>& peak, int now) {
    for (int v = peak; now > v && !peak.compare_exchange_weak(v, now);) {
    }
}

// Runs jobs on threads, job k taking n CPUs of builds[k % size] and of
// slots for hold; returns the most CPUs held at once, in all and by the
// first build.
std::pair<int, int> maxHeldByBuild(CpuSlots& slots, std::vector<BuildCpus*> builds, int jobs, int n, std::chrono::milliseconds hold) {
    std::atomic<int> held{0}, peak{0}, first{0}, firstPeak{0};
    std::vector<std::thread> ts;
    for (int k = 0; k < jobs; ++k) {
        ts.emplace_back([&, k] {
            bool isFirst = k % builds.size() == 0;
            CpuGrant g = AcquireCpus(slots, builds[k % builds.size()], n);
            int size = static_cast<int>(g.Cpus().size());
            raise(peak, held += size);
            if (isFirst) raise(firstPeak, first += size);
            std::this_thread::sleep_for(hold);
            held -= size;
            if (isFirst) first -= size;
        });
    }
    for (auto& t : ts) t.join();
    return {peak.load(), firstPeak.load()};
}

// A job of n CPUs that has waited longer than 1 s gets them while two
// other jobs keep taking one CPU each, of the build other and slots.
bool starvingJobStarts(CpuSlots& slots, BuildCpus* other, BuildCpus* mine, int n) {
    std::atomic<bool> stop{false}, bigGot{false};
    std::vector<std::thread> small;
    for (int k = 0; k < 2; ++k) {
        small.emplace_back([&] {
            while (!stop) {
                CpuGrant g = AcquireCpus(slots, other, 1, std::chrono::seconds(60));
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::thread big([&] {
        CpuGrant g = AcquireCpus(slots, mine, n, std::chrono::seconds(1));  // starving after 1 s
        bigGot = true;
    });
    for (int k = 0; k < 100 && !bigGot; ++k) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop = true;
    big.join();
    for (auto& t : small) t.join();
    return bigGot;
}

}  // namespace

TEST_F(CpusTest, ENGINE005_S15_MinusJLimitsTheCpusOneBuildUses) {
    CpuSlots slots(dir, 16);
    BuildCpus build(4);
    auto [all, mine] = maxHeldByBuild(slots, {&build}, 10, 1, std::chrono::milliseconds(100));
    EXPECT_LE(all, 4);
    EXPECT_GE(all, 2) << "the build's jobs run in parallel up to -j";
    EXPECT_EQ(build.Held(), 0) << "every job gave its CPUs back";
}

TEST_F(CpusTest, ENGINE005_S15_MinusJCountsTheCpusEachJobTakes) {
    CpuSlots slots(dir, 16);
    BuildCpus build(4);
    auto [all, mine] = maxHeldByBuild(slots, {&build}, 6, 2, std::chrono::milliseconds(100));
    EXPECT_LE(all, 4);  // two jobs of 2 CPUs at a time
}

TEST_F(CpusTest, ENGINE005_TheMachinesLimitStillAppliesAcrossBuildsWithMinusJ) {
    CpuSlots a(dir, 4), b(dir, 4);  // two builds sharing the machine's slots
    BuildCpus ja(3), jb(3);         // each with -j 3
    std::atomic<int> held{0}, peak{0};
    std::vector<std::thread> ts;
    for (int k = 0; k < 12; ++k) {
        ts.emplace_back([&, k] {
            CpuGrant g = k % 2 ? AcquireCpus(a, &ja, 1) : AcquireCpus(b, &jb, 1);
            raise(peak, ++held);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            --held;
        });
    }
    for (auto& t : ts) t.join();
    EXPECT_LE(peak.load(), 4);
}

TEST_F(CpusTest, ENGINE005_ABuildsMinusJLimitsOnlyThatBuild) {
    CpuSlots slots(dir, 8);
    BuildCpus one(1), other(8);
    auto [all, mine] = maxHeldByBuild(slots, {&one, &other}, 12, 1, std::chrono::milliseconds(100));
    EXPECT_LE(mine, 1);
    EXPECT_GE(all, 3) << "the other build isn't held to -j 1";
}

TEST_F(CpusTest, ENGINE005_S16_MoreThanMinusJGetsMinusJ) {
    CpuSlots slots(dir, 16);
    BuildCpus build(2);
    CpuGrant g = AcquireCpus(slots, &build, 8);
    EXPECT_EQ(g.Cpus().size(), 2u);
    EXPECT_EQ(build.Held(), 2);
}

TEST_F(CpusTest, ENGINE005_MinusJAboveTheMachinesLimitGetsTheMachinesLimit) {
    CpuSlots slots(dir, 2);
    BuildCpus build(8);
    {
        CpuGrant g = AcquireCpus(slots, &build, 8);
        EXPECT_EQ(g.Cpus().size(), 2u);
        EXPECT_EQ(build.Held(), 2) << "the build counts what the job was given";
    }
    EXPECT_EQ(build.Held(), 0);
}

TEST_F(CpusTest, ENGINE005_WithoutMinusJOnlyTheMachinesLimitApplies) {
    CpuSlots slots(dir, 4);
    CpuGrant g = AcquireCpus(slots, nullptr, 3);
    EXPECT_EQ(g.Cpus().size(), 3u);
}

TEST_F(CpusTest, ENGINE005_BuildCpusGivenBackCanBeTakenAgain) {
    BuildCpus build(2);
    {
        BuildCpuGrant g = build.Acquire(2);
        EXPECT_EQ(g.Count(), 2);
        EXPECT_EQ(build.Held(), 2);
    }
    BuildCpuGrant again = build.Acquire(5);  // more than -j: -j
    EXPECT_EQ(again.Count(), 2);
    BuildCpuGrant moved = std::move(again);
    EXPECT_EQ(moved.Count(), 2);
    EXPECT_EQ(build.Held(), 2);
    moved.Release();
    EXPECT_EQ(build.Held(), 0);
}

TEST_F(CpusTest, ENGINE005_S14_AJobThatHasWaitedTooLongForMinusJStartsBeforeNewerJobs) {
    CpuSlots slots(dir, 16);
    BuildCpus build(2);  // the build's own jobs keep its -j busy
    EXPECT_TRUE(starvingJobStarts(slots, &build, &build, 2)) << "the job that needs both of -j's CPUs got them within 5 s";
}

TEST_F(CpusTest, ENGINE005_S14_TheMachinesHoldBackStillWorksWithMinusJ) {
    CpuSlots slots(dir, 2);
    BuildCpus other(2), mine(4);  // another build keeps the machine busy
    EXPECT_TRUE(starvingJobStarts(slots, &other, &mine, 2)) << "the job that needs both of the machine's CPUs got them within 5 s";
}

TEST(SANDBOX002, S04_AJobSeesTheNumberOfCpusItWasGiven) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (LogicalCpus() < 2) GTEST_SKIP() << "needs two CPUs";
    const char* home = std::getenv("HOME");
    fs::path dir = fs::path(home ? home : ".") / ".cache/jolt-tests" / ("cpus-" + std::to_string(::getpid()));
    for (const char* d : {"out", "tmp", "home", "scratch"}) fs::create_directories(dir / d);
    jolt::sandbox::Spec s;
    s.argv = jolt::testing::Helper({"nproc"});
    s.env = {{"PATH", "/nonexistent"}};
    s.cwd = dir / "out";
    s.mounts = jolt::testing::HelperMounts();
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
