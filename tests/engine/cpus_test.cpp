// Tests of the machine-wide CPU limit (ENGINE-005) and of the CPUs a job
// sees (SANDBOX-002).
#include "engine/cpus.hpp"
#include "files/paths.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"
#include "util/clock.hpp"

#include <gopp/bufio.hpp>
#include <gopp/chan.hpp>
#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#if !defined(_WIN32)
#include <gopp/pty.hpp>
#endif
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/syscall.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#endif
#include <gopp/term.hpp>
#include <gopp/time.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <optional>
#include <vector>

using namespace jolt::engine;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
#if !defined(_WIN32)
namespace unix = gopp::unix;
#endif

namespace {

class CpusTest : public ::testing::Test {
protected:
    std::string dir;
    void SetUp() override {
        dir = filepath::Join(os::TempDir(), "jolt-cpus-" + std::to_string(os::Getpid()) + "-" +
                                                ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        os::RemoveAll(dir);
    }
    void TearDown() override { os::RemoveAll(dir); }
    std::string sub(std::string_view name) const { return filepath::Join(dir, name).str(); }
};

// Runs jobs on fibers, each holding n CPUs for hold, and returns the most
// CPUs held at once.
int maxHeld(std::vector<CpuSlots*> slots, int jobs, int n, std::chrono::milliseconds hold) {
    std::atomic<int> held{0}, peak{0};
    gopp::sync::WaitGroup ts;
    for (int k = 0; k < jobs; ++k) {
        ts.Go([&, k] {
            CpuGrant g = slots[k % slots.size()]->Acquire(n);
            int now = held += static_cast<int>(g.Cpus().size());
            for (int p = peak; now > p && !peak.compare_exchange_weak(p, now);) {
            }
            gopp::time::Sleep(hold);
            held -= static_cast<int>(g.Cpus().size());
        });
    }
    ts.Wait();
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
    std::vector<int> first;
    {
        CpuGrant g = slots.Acquire(1);
        first = g.Cpus();
    }
    // The same CPU, whichever the process may run on (a job's sandbox may
    // be pinned away from CPU 0).
    CpuGrant again = slots.Acquire(1);
    EXPECT_EQ(again.Cpus(), first);
}

TEST_F(CpusTest, ENGINE005_S14_AJobThatHasWaitedTooLongStartsBeforeNewerJobs) {
    CpuSlots slots(dir, 2);
    std::atomic<bool> stop{false}, bigGot{false};
    // Small jobs that keep one CPU busy each, one after another.
    gopp::sync::WaitGroup small;
    for (int k = 0; k < 2; ++k) {
        small.Go([&] {
            while (!stop) {
                CpuGrant g = slots.Acquire(1, std::chrono::seconds(60));
                gopp::time::Sleep(std::chrono::milliseconds(30));
            }
        });
    }
    gopp::time::Sleep(std::chrono::milliseconds(50));
    gopp::sync::WaitGroup big;
    big.Go([&] {
        CpuGrant g = slots.Acquire(2, std::chrono::seconds(1));  // starving after 1 s
        bigGot = true;
    });
    for (int k = 0; k < 100 && !bigGot; ++k) gopp::time::Sleep(std::chrono::milliseconds(50));
    stop = true;
    big.Wait();
    small.Wait();
    EXPECT_TRUE(bigGot) << "the job that needs both CPUs got them within 5 s";
}

// A job that became ready before it asked for its CPUs, as one that waited
// for its turn did (JobTurns), has waited since then (rule 18): ready for
// longer than the starvation time already, it holds back the newer jobs
// at once.
TEST_F(CpusTest, ENGINE005_Rule18_AJobReadyTooLongBeforeItAsksStartsBeforeNewerJobs) {
    CpuSlots slots(dir, 2);
    std::atomic<bool> stop{false}, bigGot{false};
    gopp::sync::WaitGroup small;
    for (int k = 0; k < 2; ++k) {
        small.Go([&] {
            while (!stop) {
                CpuGrant g = slots.Acquire(1, std::chrono::seconds(60));
                gopp::time::Sleep(std::chrono::milliseconds(30));
            }
        });
    }
    gopp::time::Sleep(std::chrono::milliseconds(50));
    gopp::sync::WaitGroup big;
    big.Go([&] {
        // Starving after 60 s, of which 61 have passed.
        CpuGrant g = AcquireCpus(slots, nullptr, 2, std::chrono::seconds(60), nullptr, {}, jolt::util::SteadyClock::now() - std::chrono::seconds(61));
        bigGot = true;
    });
    for (int k = 0; k < 100 && !bigGot; ++k) gopp::time::Sleep(std::chrono::milliseconds(50));
    stop = true;
    big.Wait();
    small.Wait();
    EXPECT_TRUE(bigGot) << "the job that needs both CPUs got them within 5 s";
}

// With -j, the same of the build's CPUs.
TEST_F(CpusTest, ENGINE005_Rule18_AJobReadyTooLongBeforeItAsksStartsBeforeTheBuildsNewerJobs) {
    CpuSlots slots(dir, 8);
    BuildCpus build(2);
    std::atomic<bool> stop{false}, bigGot{false};
    gopp::sync::WaitGroup small;
    for (int k = 0; k < 2; ++k) {
        small.Go([&] {
            while (!stop) {
                CpuGrant g = AcquireCpus(slots, &build, 1);
                gopp::time::Sleep(std::chrono::milliseconds(30));
            }
        });
    }
    gopp::time::Sleep(std::chrono::milliseconds(50));
    gopp::sync::WaitGroup big;
    big.Go([&] {
        CpuGrant g = AcquireCpus(slots, &build, 2, std::chrono::seconds(60), nullptr, {}, jolt::util::SteadyClock::now() - std::chrono::seconds(61));
        bigGot = true;
    });
    for (int k = 0; k < 100 && !bigGot; ++k) gopp::time::Sleep(std::chrono::milliseconds(50));
    stop = true;
    big.Wait();
    small.Wait();
    EXPECT_TRUE(bigGot) << "the job that needs both of the build's CPUs got them within 5 s";
}

// The jobs that execute commands take turns before they prepare
// themselves: as many as the width have one at a time, and the others get
// theirs in the order they asked, each when one is given up.
TEST_F(CpusTest, ENGINE005_JobsTakeTurnsInTheOrderTheyAsked) {
    JobTurns turns(2);
    auto first = turns.Take();
    auto second = turns.Take();
    ASSERT_TRUE(first && second);
    EXPECT_TRUE(*first);
    EXPECT_EQ(turns.Held(), 2);
    gopp::sync::Mutex mu;
    std::vector<int> order;
    std::vector<JobTurns::Turn> got(4);
    gopp::sync::WaitGroup ts;
    for (int k = 0; k < 4; ++k) {
        const auto before = jolt::util::SteadyClock::now();
        ts.Go([&, k, before] {
            auto t = turns.Take();
            ASSERT_TRUE(t);
            // Asked when it began to wait, not when it got it.
            EXPECT_LT(t->Asked() - before, std::chrono::milliseconds(200));
            std::lock_guard lock(mu);
            order.push_back(k);
            got[static_cast<std::size_t>(k)] = std::move(*t);
        });
        // Each waits before the next one asks.
        for (int n = 0; n < 200 && turns.Waiting() != k + 1; ++n) gopp::time::Sleep(std::chrono::milliseconds(5));
        ASSERT_EQ(turns.Waiting(), k + 1);
    }
    gopp::time::Sleep(std::chrono::milliseconds(300));
    {
        std::lock_guard lock(mu);
        EXPECT_TRUE(order.empty()) << "a third job has a turn while two have theirs";
    }
    auto until = [&](std::size_t n) {
        for (int k = 0; k < 400; ++k) {
            {
                std::lock_guard lock(mu);
                if (order.size() >= n) return;
            }
            gopp::time::Sleep(std::chrono::milliseconds(5));
        }
    };
    first->Leave();
    EXPECT_FALSE(*first);
    until(1);
    second->Leave();
    second->Leave();  // given up once
    until(2);
    {
        std::lock_guard lock(mu);
        EXPECT_EQ(order, (std::vector<int>{0, 1}));
    }
    EXPECT_EQ(turns.Held(), 2);
    EXPECT_EQ(turns.Waiting(), 2);
    // One that goes away with its turn gives it up.
    got[0] = JobTurns::Turn();
    until(3);
    got[1].Leave();
    ts.Wait();
    EXPECT_EQ(order, (std::vector<int>{0, 1, 2, 3}));
    got.clear();
    EXPECT_EQ(turns.Held(), 0);
    EXPECT_EQ(turns.Waiting(), 0);
}

// A job cancelled while it waits for its turn stops waiting, with none
// (ENGINE-003 rule 14), and the job behind it gets the next one.
TEST_F(CpusTest, ENGINE003_Rule14_AJobWaitingForItsTurnStopsWaitingWhenCancelled) {
    JobTurns turns(1);
    auto held = turns.Take();
    ASSERT_TRUE(held);
    std::atomic<bool> cancelled{false}, gaveUp{false}, laterGot{false};
    gopp::sync::WaitGroup ts;
    ts.Go([&] {
        auto t = turns.Take([&] { return cancelled.load(); });
        EXPECT_FALSE(t);
        gaveUp = true;
    });
    for (int n = 0; n < 200 && turns.Waiting() != 1; ++n) gopp::time::Sleep(std::chrono::milliseconds(5));
    ts.Go([&] {
        auto t = turns.Take([] { return false; });
        EXPECT_TRUE(t);
        laterGot = true;
    });
    for (int n = 0; n < 200 && turns.Waiting() != 2; ++n) gopp::time::Sleep(std::chrono::milliseconds(5));
    EXPECT_FALSE(gaveUp);
    const auto at = jolt::util::SteadyClock::now();
    cancelled = true;
    for (int k = 0; k < 100 && !gaveUp; ++k) gopp::time::Sleep(std::chrono::milliseconds(10));
    EXPECT_TRUE(gaveUp) << "the cancelled job still waits after 1 s";
    EXPECT_LT(jolt::util::SteadyClock::now() - at, std::chrono::milliseconds(500));
    EXPECT_FALSE(laterGot);
    held->Leave();
    ts.Wait();
    EXPECT_TRUE(laterGot);
    EXPECT_EQ(turns.Held(), 0);
}

// A job that waits for CPUs that another process holds is cancelled at
// once by an interrupt (ENGINE-003 rule 14): it stops waiting, with none,
// and the jobs that wait after it, and the other processes, still get the
// CPUs once they are free.
TEST_F(CpusTest, ENGINE003_Rule14_AJobWaitingForTheMachinesCpusStopsWaitingWhenCancelled) {
    CpuSlots other(dir, 2), slots(dir, 2);  // another process holds both
    CpuGrant held = other.Acquire(2);
    std::atomic<bool> cancelled{false}, gaveUp{false}, laterGot{false};
    gopp::sync::WaitGroup ts;
    ts.Go([&] {
        CpuGrant g = slots.Acquire(1, std::chrono::seconds(60), [&] { return cancelled.load(); });
        EXPECT_TRUE(g.Cpus().empty());
        gaveUp = true;
    });
    gopp::time::Sleep(std::chrono::milliseconds(100));
    ts.Go([&] {  // waits after it, not cancelled
        CpuGrant g = slots.Acquire(1);
        EXPECT_EQ(g.Cpus().size(), 1u);
        laterGot = true;
    });
    gopp::time::Sleep(std::chrono::milliseconds(100));
    EXPECT_FALSE(gaveUp);
    const auto at = jolt::util::SteadyClock::now();
    cancelled = true;
    for (int k = 0; k < 100 && !gaveUp; ++k) gopp::time::Sleep(std::chrono::milliseconds(10));
    EXPECT_TRUE(gaveUp) << "the cancelled job still waits after 1 s";
    EXPECT_LT(jolt::util::SteadyClock::now() - at, std::chrono::milliseconds(500));
    EXPECT_FALSE(laterGot);
    held = CpuGrant();  // the other process gives them back
    ts.Wait();
    EXPECT_TRUE(laterGot);
}

TEST_F(CpusTest, ENGINE003_Rule14_AJobWaitingForTheMachinesCpusAfterMinusJStopsWaitingWhenCancelled) {
    CpuSlots other(dir, 2), slots(dir, 2);
    BuildCpus build(2);
    CpuGrant held = other.Acquire(2);
    std::atomic<bool> cancelled{false}, gaveUp{false};
    gopp::sync::WaitGroup ts;
    ts.Go([&] {
        CpuGrant g = AcquireCpus(slots, &build, 1, std::chrono::seconds(60), nullptr, [&] { return cancelled.load(); });
        EXPECT_TRUE(g.Cpus().empty());
        gaveUp = true;
    });
    gopp::time::Sleep(std::chrono::milliseconds(100));
    cancelled = true;
    for (int k = 0; k < 100 && !gaveUp; ++k) gopp::time::Sleep(std::chrono::milliseconds(10));
    EXPECT_TRUE(gaveUp);
    ts.Wait();
    EXPECT_EQ(build.Held(), 0) << "the build's CPU it took first went back";
}

// jolt build -j (ENGINE-005): each build's jobs take at most -j CPUs, on
// top of the machine's limit.
namespace {

void raise(std::atomic<int>& peak, int now) {
    for (int v = peak; now > v && !peak.compare_exchange_weak(v, now);) {
    }
}

// Runs jobs on fibers, job k taking n CPUs of builds[k % size] and of
// slots for hold; returns the most CPUs held at once, in all and by the
// first build.
std::pair<int, int> maxHeldByBuild(CpuSlots& slots, std::vector<BuildCpus*> builds, int jobs, int n, std::chrono::milliseconds hold) {
    std::atomic<int> held{0}, peak{0}, first{0}, firstPeak{0};
    gopp::sync::WaitGroup ts;
    for (int k = 0; k < jobs; ++k) {
        ts.Go([&, k] {
            bool isFirst = k % builds.size() == 0;
            CpuGrant g = AcquireCpus(slots, builds[k % builds.size()], n);
            int size = static_cast<int>(g.Cpus().size());
            raise(peak, held += size);
            if (isFirst) raise(firstPeak, first += size);
            gopp::time::Sleep(hold);
            held -= size;
            if (isFirst) first -= size;
        });
    }
    ts.Wait();
    return {peak.load(), firstPeak.load()};
}

// A job of n CPUs that has waited longer than 1 s gets them while two
// other jobs keep taking one CPU each, of the build other and slots.
bool starvingJobStarts(CpuSlots& slots, BuildCpus* other, BuildCpus* mine, int n) {
    std::atomic<bool> stop{false}, bigGot{false};
    gopp::sync::WaitGroup small;
    for (int k = 0; k < 2; ++k) {
        small.Go([&] {
            while (!stop) {
                CpuGrant g = AcquireCpus(slots, other, 1, std::chrono::seconds(60));
                gopp::time::Sleep(std::chrono::milliseconds(30));
            }
        });
    }
    gopp::time::Sleep(std::chrono::milliseconds(50));
    gopp::sync::WaitGroup big;
    big.Go([&] {
        CpuGrant g = AcquireCpus(slots, mine, n, std::chrono::seconds(1));  // starving after 1 s
        bigGot = true;
    });
    for (int k = 0; k < 100 && !bigGot; ++k) gopp::time::Sleep(std::chrono::milliseconds(50));
    stop = true;
    big.Wait();
    small.Wait();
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
    gopp::sync::WaitGroup ts;
    for (int k = 0; k < 12; ++k) {
        ts.Go([&, k] {
            CpuGrant g = k % 2 ? AcquireCpus(a, &ja, 1) : AcquireCpus(b, &jb, 1);
            raise(peak, ++held);
            gopp::time::Sleep(std::chrono::milliseconds(50));
            --held;
        });
    }
    ts.Wait();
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
#if defined(__APPLE__)
    GTEST_SKIP() << "a job sees the machine's CPUs on macOS (SANDBOX-002 rule 13)";
#endif
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (LogicalCpus() < 2) GTEST_SKIP() << "needs two CPUs";
    auto [home, hasHome] = os::LookupEnv("HOME");
    std::string dir = filepath::Join(hasHome ? home.view() : ".", ".cache/jolt-tests", "cpus-" + std::to_string(os::Getpid())).str();
    for (const char* d : {"out", "tmp", "home", "scratch"}) os::MkdirAll(filepath::Join(dir, d), 0777);
    jolt::sandbox::Spec s;
    s.argv = jolt::testing::Helper({"nproc"});
    s.env = {{"PATH", "/nonexistent"}};
    s.cwd = filepath::Join(dir, "out").str();
    s.mounts = jolt::testing::HelperMounts();
    s.mounts.push_back({filepath::Join(dir, "out").str(), true});
    s.tmp = filepath::Join(dir, "tmp").str();
    s.home = filepath::Join(dir, "home").str();
    s.scratch = filepath::Join(dir, "scratch").str();
    s.cpus = {0, 1};
    auto r = jolt::sandbox::Run(s);
    os::RemoveAll(dir);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.output, "2\n");
}

// The external jobserver (ENGINE-005): FIFOs and character devices that hold
// one byte per free slot, as GNU make's.
namespace {

// A FIFO in dir holding tokens bytes '+', and a descriptor that keeps it
// open, to count them later.
// Its descriptor is non-blocking: reads and writes never wait.
#if !defined(_WIN32)
struct Fifo {
    std::string path;
    int fd = -1;
    Fifo(const std::string& dir, int tokens) {
        os::MkdirAll(dir, 0777);
        path = filepath::Join(dir, "js").str();
        gopp::syscall::Mkfifo(path, 0600);
        fd = gopp::syscall::Open(path, gopp::syscall::O_RDWR_ | gopp::syscall::O_NONBLOCK_ | gopp::syscall::O_CLOEXEC_, 0).first;
        for (int k = 0; k < tokens; ++k) {
            if (gopp::syscall::Write(fd, gopp::as_bytes("+")).first != 1) break;
        }
    }
    ~Fifo() { gopp::syscall::Close(fd); }
    // The tokens it holds, read and written back.
    int Tokens() {
        std::string got;
        gopp::byte c;
        while (gopp::syscall::Read(fd, std::span<gopp::byte>(&c, 1)).first == 1) got += static_cast<char>(c);
        if (!got.empty() && gopp::syscall::Write(fd, gopp::as_bytes(got)).first != static_cast<int>(got.size())) return -1;
        return static_cast<int>(got.size());
    }
};
#endif

// Runs jobs on fibers, each taking n CPUs of slots and the jobserver for
// hold; returns the most jobs running at once.
[[maybe_unused]] int maxRunning(CpuSlots& slots, Jobserver& js, int jobs, int n, std::chrono::milliseconds hold) {
    std::atomic<int> running{0}, peak{0};
    gopp::sync::WaitGroup ts;
    for (int k = 0; k < jobs; ++k) {
        ts.Go([&] {
            CpuGrant g = AcquireCpus(slots, nullptr, n, std::chrono::seconds(60), &js);
            raise(peak, ++running);
            gopp::time::Sleep(hold);
            --running;
        });
    }
    ts.Wait();
    return peak;
}

[[maybe_unused]] std::unique_ptr<Jobserver> openJobserver(const std::string& p) {
    auto js = Jobserver::Open(p);
    if (auto* e = std::get_if<std::string>(&js)) {
        ADD_FAILURE() << *e;
        return nullptr;
    }
    return std::move(std::get<std::unique_ptr<Jobserver>>(js));
}

}  // namespace

TEST_F(CpusTest, ENGINE005_S18_JobsTakeTheirSlotsFromAnExternalJobserver) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    Fifo fifo(sub("fifo"), 3);
    auto js = openJobserver(fifo.path);
    ASSERT_TRUE(js);
    CpuSlots slots(sub("slots"), 16);
    int peak = maxRunning(slots, *js, 10, 1, std::chrono::milliseconds(60));
    EXPECT_LE(peak, 4) << "3 tokens and the implicit slot";
    EXPECT_GE(peak, 2);
    EXPECT_EQ(fifo.Tokens(), 3) << "every token is given back";
#endif
}

TEST_F(CpusTest, ENGINE005_ADirectoryThatCantHoldTheLimitIsNamed) {
    EXPECT_FALSE(CpuSlots(sub("slots"), 2).Unusable());
    const std::string file = sub("file");
    jolt::testing::WriteFile(file, "");
    CpuSlots slots(file + "/slots", 2);
    ASSERT_TRUE(slots.Unusable());
    EXPECT_NE(slots.Unusable()->find(file + "/slots"), std::string::npos) << *slots.Unusable();
}

TEST_F(CpusTest, ENGINE005_AJobThatCantGetItsSlotsRunsAloneOnThoseItHolds) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    Fifo fifo(sub("fifo"), 1);
    auto js = openJobserver(fifo.path);
    ASSERT_TRUE(js);
    CpuSlots slots(sub("slots"), 16);
    {
        CpuGrant g = AcquireCpus(slots, nullptr, 4, std::chrono::seconds(60), js.get());
        EXPECT_EQ(g.Cpus().size(), 2u) << "the implicit slot and the one token: ${cpus} is 2";
        EXPECT_EQ(fifo.Tokens(), 0);
    }
    EXPECT_EQ(fifo.Tokens(), 1);
    // Another job runs: the wide job waits for it, then runs on what it has.
    std::atomic<bool> wideStarted{false};
    std::optional<CpuGrant> small(AcquireCpus(slots, nullptr, 1, std::chrono::seconds(60), js.get()));
    gopp::sync::WaitGroup wide;
    wide.Go([&] {
        CpuGrant g = AcquireCpus(slots, nullptr, 4, std::chrono::seconds(60), js.get());
        wideStarted = true;
        EXPECT_EQ(g.Cpus().size(), 2u);
    });
    gopp::time::Sleep(std::chrono::milliseconds(200));
    EXPECT_FALSE(wideStarted) << "it can't get 4 slots while another job runs";
    small.reset();
    wide.Wait();
    EXPECT_TRUE(wideStarted);
    EXPECT_EQ(fifo.Tokens(), 1);
#endif
}

TEST_F(CpusTest, ENGINE005_TheMachinesCpuLimitStillAppliesWithAJobserver) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    Fifo fifo(sub("fifo"), 7);
    auto js = openJobserver(fifo.path);
    ASSERT_TRUE(js);
    CpuSlots slots(sub("slots"), 2);
    EXPECT_LE(maxRunning(slots, *js, 8, 1, std::chrono::milliseconds(40)), 2);
    EXPECT_EQ(fifo.Tokens(), 7);
#endif
}

TEST_F(CpusTest, ENGINE005_S20_ACharacterDeviceServesAsTheJobserver) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    // A pseudo-terminal's slave is a character device; what is written to
    // it comes out of the master, which this test writes back into it, so
    // that it behaves like a FIFO, as /dev/steve does.
    auto [master, slave, perr] = gopp::pty::Open();  // the master on the poller, on Linux
    if (perr) GTEST_SKIP() << "no pseudo-terminals";
    std::string dev = slave->Name().str();
    ASSERT_FALSE(gopp::term::MakeRaw(static_cast<int>(slave->Fd())).second);
    ASSERT_EQ(master->Write(gopp::as_bytes("+++++++")).first, 7);
#if defined(__APPLE__)
    // There the master isn't on the poller, and has no deadlines: a read
    // that has nothing returns at once instead.
    ASSERT_FALSE(gopp::syscall::SetNonblock(static_cast<int>(master->Fd()), true));
#endif
    std::atomic<bool> stop{false};
    gopp::sync::WaitGroup relay;
    relay.Go([&] {
        while (!stop) {
            master->SetReadDeadline(gopp::time::Now().Add(gopp::time::Millisecond * 20));
            gopp::byte buf[64];
            auto [n, err] = master->Read(buf);
#if defined(__APPLE__)
            if (n <= 0) gopp::time::Sleep(std::chrono::milliseconds(1));
#endif
            if (n <= 0) continue;
            if (master->Write(std::span<const gopp::byte>(buf, static_cast<std::size_t>(n))).first != n) break;
        }
    });
    EXPECT_FALSE(NotAJobserver(dev)) << dev;
    {
        auto js = openJobserver(dev);
        ASSERT_TRUE(js);
        CpuSlots slots(sub("slots"), 16);
        int peak = maxRunning(slots, *js, 12, 1, std::chrono::milliseconds(80));
        EXPECT_LE(peak, 8) << "7 tokens and the implicit slot";
        EXPECT_GE(peak, 2);
    }
    gopp::time::Sleep(std::chrono::milliseconds(100));
    stop = true;
    relay.Wait();
    // The 7 tokens are back, readable from the device.
    auto [fd, oerr] = gopp::syscall::Open(dev, gopp::syscall::O_RDWR_ | gopp::syscall::O_NOCTTY_ | gopp::syscall::O_NONBLOCK_ | gopp::syscall::O_CLOEXEC_, 0);
    gopp::byte buf[64];
    auto [n, rerr] = gopp::syscall::Read(fd, buf);
    EXPECT_EQ(n, 7);
    gopp::syscall::Close(fd);
    slave->Close();
    master->Close();
#endif
}

TEST(ENGINE005, MakeflagsNamesTheJobserver) {
    // Linux's MAKEFLAGS, a FIFO's path (on every OS: the parsing is the
    // same code; Windows's is S31's).
    auto m = ParseMakeflags(std::string("w -j4 --jobserver-auth=fifo:/tmp/js -- X=1"), false);
    ASSERT_TRUE(m.path);
    EXPECT_EQ(*m.path, "/tmp/js");
    EXPECT_FALSE(m.warning);
    // The last one counts, as for make.
    m = ParseMakeflags(std::string("--jobserver-auth=fifo:/tmp/a --jobserver-auth=fifo:/tmp/b"), false);
    EXPECT_EQ(m.path.value_or(""), "/tmp/b");
    // A blank in the path, as make escapes it.
    m = ParseMakeflags(std::string("--jobserver-auth=fifo:/tmp/a\\ b"), false);
    EXPECT_EQ(m.path.value_or(""), "/tmp/a b");
    m = ParseMakeflags(std::string("-j4 -s"), false);
    EXPECT_FALSE(m.path);
    EXPECT_FALSE(m.warning);
    // Inherited descriptors aren't supported: a warning, and no jobserver.
    m = ParseMakeflags(std::string(" -j4 --jobserver-auth=3,4"), false);
    EXPECT_FALSE(m.path);
    ASSERT_TRUE(m.warning);
    EXPECT_NE(m.warning->find("--jobserver-auth=3,4"), std::string::npos) << *m.warning;
}

TEST_F(CpusTest, ENGINE005_S23_OnlyAFifoOrCharacterDeviceIsAJobserver) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    auto why = NotAJobserver("/etc/hosts");
    ASSERT_TRUE(why);
    EXPECT_NE(why->find("\"/etc/hosts\""), std::string::npos) << *why;
    why = NotAJobserver(sub("missing"));
    ASSERT_TRUE(why);
    EXPECT_NE(why->find("doesn't exist"), std::string::npos) << *why;
    EXPECT_FALSE(NotAJobserver("/dev/null"));  // a character device
    Fifo fifo(sub("fifo"), 0);
    EXPECT_FALSE(NotAJobserver(fifo.path));
    EXPECT_TRUE(std::holds_alternative<std::string>(Jobserver::Open("/etc/hosts")));
#endif
}

// On Windows, make's jobserver is a named semaphore holding one count per
// free slot (ENGINE-005 rule 23).
namespace {

#if defined(_WIN32)
// A semaphore of that name, with tokens counts free of at most 64.
struct Semaphore {
    std::string name;
    gopp::windows::Handle h = 0;
    Semaphore(std::string n, int tokens) : name(std::move(n)) {
        h = gopp::windows::CreateSemaphore(nullptr, tokens, 64, name).first;
    }
    ~Semaphore() {
        if (h) gopp::windows::CloseHandle(h);
    }
    // The counts it holds, taken and given back.
    int Tokens() {
        int n = 0;
        while (gopp::windows::WaitForSingleObject(h, 0).first == gopp::windows::WAIT_OBJECT_0_) ++n;
        if (n > 0) gopp::windows::ReleaseSemaphore(h, n, nullptr);
        return n;
    }
};

std::string semaphoreName(std::string_view what) { return "jolt_test_" + std::string(what) + "_" + std::to_string(os::Getpid()); }
#endif

}  // namespace

TEST(ENGINE005, S31_OnWindowsMakeflagsNamesASemaphore) {
    // GNU make on Windows: --jobserver-auth=<name>, without the fifo: prefix.
    auto m = ParseMakeflags("-j3 --jobserver-auth=gmake_semaphore_4242 -- X=1", true);
    ASSERT_TRUE(m.path);
    EXPECT_EQ(*m.path, "gmake_semaphore_4242");
    EXPECT_FALSE(m.warning);
    // The last one counts.
    m = ParseMakeflags("--jobserver-auth=a --jobserver-auth=b", true);
    EXPECT_EQ(m.path.value_or(""), "b");
    // A FIFO isn't a jobserver on Windows, nor are inherited descriptors:
    // warnings, and no jobserver.
    for (const char* f : {"--jobserver-auth=fifo:/tmp/js", "--jobserver-auth=3,4"}) {
        m = ParseMakeflags(f, true);
        EXPECT_FALSE(m.path) << f;
        ASSERT_TRUE(m.warning) << f;
        EXPECT_NE(m.warning->find(std::string(f)), std::string::npos) << *m.warning;
    }
    // Linux's reading is as it was: a name isn't a FIFO.
    m = ParseMakeflags("--jobserver-auth=gmake_semaphore_4242", false);
    EXPECT_FALSE(m.path);
    EXPECT_TRUE(m.warning);
}

TEST_F(CpusTest, ENGINE005_S31_OnWindowsJobsTakeTheirSlotsFromMakesSemaphore) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: Linux's jobserver is a FIFO (S18)";
#else
    // make -j3: the implicit slot and 2 counts; 4 jobs of 1 CPU.
    Semaphore sem(semaphoreName("s31"), 2);
    ASSERT_TRUE(sem.h);
    auto js = openJobserver(sem.name);
    ASSERT_TRUE(js);
    CpuSlots slots(sub("slots"), 16);
    int peak = maxRunning(slots, *js, 4, 1, std::chrono::milliseconds(150));
    EXPECT_LE(peak, 3) << "2 counts and the implicit slot";
    EXPECT_GE(peak, 2);
    js.reset();
    EXPECT_EQ(sem.Tokens(), 2) << "every count is given back";
#endif
}

TEST_F(CpusTest, ENGINE005_S31_OnWindowsAJobThatCantGetItsSlotsRunsAloneOnThoseItHolds) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: Linux's jobserver is a FIFO";
#else
    Semaphore sem(semaphoreName("alone"), 1);
    ASSERT_TRUE(sem.h);
    auto js = openJobserver(sem.name);
    ASSERT_TRUE(js);
    CpuSlots slots(sub("slots"), 16);
    {
        CpuGrant g = AcquireCpus(slots, nullptr, 4, std::chrono::seconds(60), js.get());
        EXPECT_EQ(g.Cpus().size(), 2u) << "the implicit slot and the one count: ${cpus} is 2";
        EXPECT_EQ(sem.Tokens(), 0);
    }
    EXPECT_EQ(sem.Tokens(), 1);
#endif
}

TEST_F(CpusTest, ENGINE005_S31_OnWindowsOnlyASemaphoresNameIsAJobserver) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: Linux's jobserver is a FIFO (S23)";
#else
    const std::string missing = semaphoreName("missing");
    auto why = NotAJobserver(missing);
    ASSERT_TRUE(why);
    EXPECT_NE(why->find("\"" + missing + "\""), std::string::npos) << *why;
    EXPECT_TRUE(std::holds_alternative<std::string>(Jobserver::Open(missing)));
    Semaphore sem(semaphoreName("named"), 0);
    ASSERT_TRUE(sem.h);
    EXPECT_FALSE(NotAJobserver(sem.name));
#endif
}

// The fixed place and the agreed limit (ENGINE-005).
namespace {

// slots.Acquire(n), or a failure and no CPUs if it doesn't return within
// 10 s; the waiting fiber is then left behind.
std::size_t cpusWithin(CpuSlots& slots, int n, std::shared_ptr<CpuGrant>& keep) {
    auto got = gopp::make_chan<std::shared_ptr<CpuGrant>>(1);
    gopp::go([got, &slots, n] { got.send(std::make_shared<CpuGrant>(slots.Acquire(n))); });
    std::shared_ptr<CpuGrant> grant;
    auto timeout = gopp::time::After(std::chrono::seconds(10));
    gopp::select(gopp::recv(got, [&](std::shared_ptr<CpuGrant> g) { grant = std::move(g); }), gopp::recv(timeout, [] {}));
    if (!grant) {
        ADD_FAILURE() << "Acquire(" << n << ") didn't return within 10 s";
        return 0;
    }
    keep = grant;
    return keep->Cpus().size();
}

}  // namespace

TEST(ENGINE005, S24_BuildsWithDifferentTempDirectoriesShareTheCpuLimit) {
    auto [saved, was] = os::LookupEnv("TMPDIR");
    os::Setenv("TMPDIR", "/run/user/1000");
    std::string a = CpuSlots::DefaultDir();
    os::Setenv("TMPDIR", "/tmp");
    std::string b = CpuSlots::DefaultDir();
    if (was) os::Setenv("TMPDIR", saved);
    else os::Unsetenv("TMPDIR");
    EXPECT_EQ(a, b);
#if defined(_WIN32)
    // %ProgramData%\jolt\cpu-slots, in Jolt's form (DSL-002 rule 10).
    auto [pd, ok] = os::LookupEnv("ProgramData");
    EXPECT_EQ(a, filepath::FromOS(ok ? pd.view() : "C:\\ProgramData").str() + "/jolt/cpu-slots");
#else
    EXPECT_EQ(a, "/tmp/jolt-cpu-slots");
#endif
}

TEST_F(CpusTest, ENGINE005_S25_AProcessConfiguredWithAnotherLimitUsesTheRecordedOne) {
    CpuSlots worker(dir, 8);
    EXPECT_FALSE(worker.Warning());
    CpuGrant running = worker.Acquire(1);  // the worker has jobs running
    CpuSlots build(dir, 4);
    EXPECT_EQ(build.Limit(), 8);
    ASSERT_TRUE(build.Warning());
    EXPECT_NE(build.Warning()->find(" 4"), std::string::npos) << *build.Warning();
    EXPECT_NE(build.Warning()->find(" 8"), std::string::npos) << *build.Warning();
    // The build takes the other 7 of the recorded 8, not at most 4.
    std::shared_ptr<CpuGrant> g;
    EXPECT_EQ(cpusWithin(build, 7, g), 7u);
}

TEST_F(CpusTest, ENGINE005_TheRecordedLimitIsReplacedWhenNoJobHoldsACpu) {
    CpuSlots first(dir, 8);
    { CpuGrant g = first.Acquire(2); }
    CpuSlots next(dir, 4);  // the machine is idle: its limit is recorded
    EXPECT_FALSE(next.Warning());
    EXPECT_EQ(next.Limit(), 4);
    EXPECT_EQ(first.Limit(), 4) << "every process uses the recorded limit";
    std::shared_ptr<CpuGrant> g;
    EXPECT_EQ(cpusWithin(first, 16, g), 4u);
}

TEST_F(CpusTest, ENGINE005_S26_TheCpuAffinityDoesntChangeTheMachinesLimit) {
#if !defined(__linux__)
    GTEST_SKIP() << "Linux only: CPU affinity (docs/windows-port.md, milestone 2)";
#else
    if (LogicalCpus() < 2) GTEST_SKIP() << "needs two CPUs";
    int machine = LogicalCpus();  // without a narrower affinity
    unix::CPUSet was, one;
    ASSERT_FALSE(unix::SchedGetaffinity(0, &was));
    int first = 0;
    while (first < static_cast<int>(was.size() * 64) && !was.IsSet(first)) ++first;
    one.Zero();
    one.Set(first);
    ASSERT_FALSE(unix::SchedSetaffinity(0, &one));  // as taskset -c <first>
    int restricted = LogicalCpus();
    std::optional<CpuSlots> slots;
    slots.emplace(dir);
    int limit = slots->Limit();
    std::vector<int> pinned;
    {
        std::shared_ptr<CpuGrant> g;
        cpusWithin(*slots, 2, g);
        if (g) pinned = g->Cpus();
    }
    unix::SchedSetaffinity(0, &was);
    EXPECT_EQ(restricted, machine);
    EXPECT_EQ(limit, machine) << "the same limit as a process without an affinity";
    // Its jobs are pinned to CPUs it may run on.
    EXPECT_EQ(pinned, (std::vector<int>{first, first}));
#endif
}

// The jobs of a process that wait for CPUs don't each poll the slots: one
// of them takes free slots for all, and the slot files stay open
// (ENGINE-005 rules 5 and 6 still hold across processes).
TEST_F(CpusTest, ENGINE005_SlotsAnotherProcessGivesBackGoToTheJobsWaitingHere) {
    // Another process holds both CPUs of the limit 2 for 1 s, gives them
    // back, and keeps running for 20 s: the test program's hold-cpus.
    auto holder = gopp::os::exec::Command(jolt::testing::HelperProgram(), jolt::testing::helperArg, "hold-cpus", dir, "2", "2", "1", "20");
    auto [pipe, perr] = holder->StdoutPipe();
    ASSERT_FALSE(perr);
    ASSERT_FALSE(holder->Start());
    gopp::bufio::Reader lines(pipe);
    auto [first, ferr] = lines.ReadString('\n');
    ASSERT_EQ(first, "held\n") << (ferr ? ferr.Error().view() : "");
    CpuSlots slots(dir, 2);
    EXPECT_FALSE(slots.TryAcquire()) << "the other process holds the whole limit";
    // Four jobs wait here, each for one CPU; two at a time run.
    std::atomic<int> held{0}, peak{0};
    std::vector<long long> started(4, 0);
    gopp::sync::WaitGroup jobs;
    for (int k = 0; k < 4; ++k) {
        jobs.Go([&, k] {
            CpuGrant g = slots.Acquire(1);
            started[k] = gopp::runtime::nanotime();
            raise(peak, ++held);
            gopp::time::Sleep(std::chrono::milliseconds(200));
            --held;
        });
    }
    auto [last, lerr] = lines.ReadString('\n');
    ASSERT_FALSE(lerr) << lerr.Error().view();
    long long released = std::stoll(std::string(last.view()));
    jobs.Wait();
    long long done = gopp::runtime::nanotime();
    // Given back by the other process while it runs, not by its end.
    EXPECT_FALSE(holder->ProcessState);
    holder->Process->Kill();
    holder->Wait();
    EXPECT_LE(peak.load(), 2);
    for (long long t : started) EXPECT_GE(t, released);
    EXPECT_LT(done - released, 5'000'000'000LL) << "the waiting jobs got the CPUs within seconds of their release";
}

TEST_F(CpusTest, ENGINE005_AJobOfOneCpuStartsWhileAnEarlierJobWaitsForMore) {
    CpuSlots slots(dir, 2);
    CpuGrant one = slots.Acquire(1);  // one of the two CPUs busy
    std::atomic<bool> bigGot{false};
    gopp::sync::WaitGroup big;
    big.Go([&] {
        CpuGrant g = slots.Acquire(2);  // waits for both, not held back yet
        bigGot = true;
    });
    gopp::time::Sleep(std::chrono::milliseconds(50));
    std::shared_ptr<CpuGrant> small;
    EXPECT_EQ(cpusWithin(slots, 1, small), 1u) << "the free CPU goes to the job it is enough for";
    EXPECT_FALSE(bigGot);
    small.reset();
    one = CpuGrant();
    big.Wait();
    EXPECT_TRUE(bigGot);
}

TEST_F(CpusTest, ENGINE005_ManyJobsWaitingInOneProcessAllGetTheirCpus) {
    CpuSlots slots(dir, 3);
    EXPECT_LE(maxHeld({&slots}, 300, 1, std::chrono::milliseconds(2)), 3);
    // Every slot given back: all three can be taken again at once.
    std::shared_ptr<CpuGrant> g;
    EXPECT_EQ(cpusWithin(slots, 3, g), 3u);
}
