// The scheduler's placement of ready jobs on workers (DIST-003), on a
// simulated clock, with workers as they report themselves.
#include "dist/placement.hpp"

#include <gtest/gtest.h>

#include <format>

using namespace jolt::dist;
using namespace std::chrono_literals;

namespace {

constexpr std::int64_t MiB = 1LL << 20;
constexpr std::int64_t GiB = 1LL << 30;

// A tree of one file of size bytes, named by name.
MerkleTree data(const std::string& name, std::int64_t size) {
    auto t = BuildTree({FileInput{name, ObjectDigest(name), static_cast<std::uint64_t>(size), false}}, "/nonexistent");
    return std::get<MerkleTree>(t);
}

// Everything of a tree, as a worker that holds it reports it.
std::set<Digest> all(const MerkleTree& t) {
    std::set<Digest> out;
    for (const auto& [d, _] : t.trees) out.insert(d);
    for (const auto& [d, _] : t.files) out.insert(d);
    return out;
}

WorkerState worker(const std::string& id, int freeCpus, std::set<Digest> held = {}) {
    WorkerState w;
    w.id = id;
    w.free_cpus = freeCpus;
    w.free_memory = 64 * GiB;
    w.throughput = 100.0 * MiB;  // the shared cache's 100 MiB/s
    w.object_cost = 0;
    w.held = std::move(held);
    return w;
}

ClusterJob job(const std::string& id, const MerkleTree& t, const std::string& build = "a", int priority = 0) {
    ClusterJob j;
    j.id = id;
    j.build = build;
    j.priority = priority;
    j.task = "net";
    j.kind = "cxx.compile";
    j.trees = {&t};
    j.eligible = {"w1", "w2"};
    return j;
}

// w1 runs a job of "busy" that its history says ends in about rest seconds.
void occupy(Placement& p, Clock::time_point t0, double rest) {
    MerkleTree none = data("busy.o", 0);
    ClusterJob b = job("busy-history", none);
    b.task = "busy";
    b.cpus = 8;
    b.eligible = {"w1"};
    // One past run of 10 s sets the history...
    p.SetWorker(worker("w1", 8));
    p.JobReady(b, t0 - 100s);
    ASSERT_EQ(p.Assign(t0 - 100s).size(), 1u);
    p.JobFinished("busy-history", t0 - 90s);
    // ...and the running one started 10 - rest seconds ago.
    b.id = "busy";
    p.JobReady(b, t0);
    auto started = t0 - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(10 - rest));
    ASSERT_EQ(p.Assign(started).size(), 1u);
}

}  // namespace

TEST(DIST003, S04_AJobGoesToAFreeWorkerThatAlreadyHoldsItsData) {
    Placement p;
    auto t = data("net/src/a.cpp", 50 * MiB);
    p.SetWorker(worker("w1", 8, all(t)));
    p.SetWorker(worker("w2", 8));
    auto now = Clock::now();
    p.JobReady(job("compile", t), now);
    EXPECT_EQ(p.Assign(now), (std::vector<Placement::Assignment>{{"compile", "w1"}}));
}

TEST(DIST003, S05_WaitingForAWarmWorkerBeatsFetchingOnAColdOne) {
    Placement p;
    auto t0 = Clock::now();
    occupy(p, t0, 3);  // w1 frees its CPUs in about 3 s
    auto t = data("net/big.bin", 2 * GiB);
    auto w1 = worker("w1", 0, all(t));
    p.SetWorker(w1);
    p.SetWorker(worker("w2", 8));  // fetches 2 GiB in about 20 s
    EXPECT_NEAR(p.FetchEstimate(job("x", t), worker("w2", 8)), 20.48, 0.01);
    p.JobReady(job("compile", t), t0);
    EXPECT_TRUE(p.Assign(t0).empty());
    EXPECT_EQ(p.HeldFor("compile"), "w1");
    EXPECT_TRUE(p.Assign(t0 + 2s).empty());
    p.JobFinished("busy", t0 + 3s);
    EXPECT_EQ(p.Assign(t0 + 3s), (std::vector<Placement::Assignment>{{"compile", "w1"}}));
}

TEST(DIST003, S06_AHeldJobDoesntWaitPastItsCap) {
    Placement p;
    auto t0 = Clock::now();
    occupy(p, t0, 1);  // w1 should free a CPU in 1 s, but doesn't
    auto t = data("net/big.bin", 500 * MiB);
    p.SetWorker(worker("w1", 0, all(t)));
    p.SetWorker(worker("w2", 8));  // fetches it in 5 s
    p.JobReady(job("compile", t), t0);
    EXPECT_TRUE(p.Assign(t0).empty());
    EXPECT_EQ(p.HeldFor("compile"), "w1");
    EXPECT_TRUE(p.Assign(t0 + 9s).empty()) << "held for twice the fetch on w2, just over 10 s";
    EXPECT_EQ(p.Assign(t0 + 11s), (std::vector<Placement::Assignment>{{"compile", "w2"}}));
}

TEST(DIST003, S07_NoJobIsHeldLongerThan30Seconds) {
    Placement p;
    auto t0 = Clock::now();
    occupy(p, t0, 1);
    auto t = data("net/huge.bin", 6000 * MiB);
    p.SetWorker(worker("w1", 0, all(t)));
    p.SetWorker(worker("w2", 8));  // fetches it in 60 s
    p.JobReady(job("compile", t), t0);
    EXPECT_TRUE(p.Assign(t0).empty());
    EXPECT_TRUE(p.Assign(t0 + 29s).empty());
    EXPECT_EQ(p.Assign(t0 + 30s), (std::vector<Placement::Assignment>{{"compile", "w2"}}));
}

TEST(DIST003, S08_AHeldJobDoesntBlockOtherJobs) {
    Placement p;
    auto t0 = Clock::now();
    occupy(p, t0, 3);
    auto warm = data("net/big.bin", 2 * GiB);
    auto cold = data("ui/a.cpp", 1 * MiB);
    p.SetWorker(worker("w1", 0, all(warm)));
    p.SetWorker(worker("w2", 8));
    p.JobReady(job("a-compile", warm, "a"), t0);
    p.JobReady(job("b-compile", cold, "b"), t0);
    EXPECT_EQ(p.Assign(t0), (std::vector<Placement::Assignment>{{"b-compile", "w2"}}));
    EXPECT_EQ(p.HeldFor("a-compile"), "w1");
}

TEST(DIST003, TheFetchEstimateCountsOnlyWhatTheWorkerLacks) {
    Placement p;
    auto a = data("net/a.bin", 100 * MiB);
    auto b = data("net/b.bin", 300 * MiB);
    auto w = worker("w1", 8, all(a));
    ClusterJob j = job("x", a);
    j.trees = {&a, &b};
    double withB = p.FetchEstimate(j, w);
    EXPECT_GT(withB, 3.0);
    EXPECT_LT(withB, 3.01);  // b's 300 MiB and its tree objects, at 100 MiB/s
    w.object_cost = 0.5;
    EXPECT_NEAR(p.FetchEstimate(j, w) - withB, 1.5, 1e-9);  // b's file, and its trees of / and net/
}

TEST(DIST003, AnUnmeasuredWorkersThroughputIsTheOthersMedianOr100MiBs) {
    Placement p;
    auto t = data("a.bin", 400 * MiB);
    auto w = worker("w9", 8);
    w.throughput.reset();
    EXPECT_NEAR(p.FetchEstimate(job("x", t), w), 4.0, 0.01);  // no other worker: 100 MiB/s
    auto w1 = worker("w1", 8), w2 = worker("w2", 8), w3 = worker("w3", 8);
    w1.throughput = 50.0 * MiB;
    w2.throughput = 200.0 * MiB;
    w3.throughput = 400.0 * MiB;
    p.SetWorker(w1);
    p.SetWorker(w2);
    p.SetWorker(w3);
    EXPECT_NEAR(p.FetchEstimate(job("x", t), w), 2.0, 0.01);  // their median, 200 MiB/s
}

TEST(DIST003, TheWaitEstimateComesFromTheRunningJobsExpectedRunTimes) {
    Placement p;
    auto t0 = Clock::now();
    auto t = data("a.bin", 0);
    ClusterJob j = job("x", t);
    EXPECT_EQ(p.WaitEstimate(j, worker("w1", 8), t0), 0.0);  // free
    occupy(p, t0, 4);
    p.SetWorker(worker("w1", 0));
    EXPECT_NEAR(*p.WaitEstimate(j, worker("w1", 0), t0), 4.0, 0.01);
    // A job without history is expected to run as long again as it has.
    Placement q;
    MerkleTree none = data("n", 0);
    ClusterJob b = job("new", none);
    b.cpus = 8;
    b.task = "never-ran";
    q.SetWorker(worker("w1", 8));
    q.JobReady(b, t0);
    ASSERT_EQ(q.Assign(t0).size(), 1u);
    EXPECT_NEAR(*q.WaitEstimate(j, worker("w1", 0), t0 + 7s), 7.0, 0.01);
    // A job that needs more CPUs than the worker will ever have free.
    ClusterJob big = job("big", t);
    big.cpus = 64;
    EXPECT_FALSE(q.WaitEstimate(big, worker("w1", 0), t0));
}

TEST(DIST003, ReadyJobsAreTakenByPriorityThenInTurnsOfBuilds) {
    Placement p;
    auto t = data("a.bin", 0);
    auto w = worker("w1", 3);
    p.SetWorker(w);
    auto now = Clock::now();
    for (const char* id : {"a1", "a2", "a3"}) p.JobReady(job(id, t, "a"), now);
    for (const char* id : {"b1", "b2"}) p.JobReady(job(id, t, "b"), now);
    p.JobReady(job("c1", t, "c", 5), now);
    // c's priority first, then a and b in turns; w1 has 3 CPUs.
    auto out = p.Assign(now);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0].job, "c1");
    EXPECT_EQ(out[1].job, "a1");
    EXPECT_EQ(out[2].job, "b1");
}

// ---- DIST-005

TEST(DIST005, S03_JobsPreferWorkersThatAlreadyHoldTheEnvironmentsStorePaths) {
    Placement p;
    auto t0 = Clock::now();
    occupy(p, t0, 3);  // w1 frees its CPUs in about 3 s
    auto t = data("proj/CMakeLists.txt", 0);
    // The environment's closure: 4 GiB of store paths, which w1 roots.
    auto closure = std::make_shared<StoreClosure>();
    for (int k = 0; k < 4; ++k) closure->emplace_back(std::format("{:032}-part-{}", k, k), static_cast<std::uint64_t>(GiB));
    auto w1 = worker("w1", 0, all(t));
    for (const auto& [name, size] : *closure) w1.store_paths.insert(name);
    p.SetWorker(w1);
    // w2 is free, roots none of them, and realises at a measured 200 MiB/s.
    auto w2 = worker("w2", 8, all(t));
    w2.nix_throughput = 200.0 * MiB;
    p.SetWorker(w2);
    ClusterJob j = job("cmake", t);
    j.closure = closure;
    EXPECT_NEAR(p.FetchEstimate(j, w2), 20.48, 0.01);  // 4 GiB at 200 MiB/s
    EXPECT_NEAR(p.FetchEstimate(j, w1), 0.0, 0.01);
    p.JobReady(j, t0);
    EXPECT_TRUE(p.Assign(t0).empty());
    EXPECT_EQ(p.HeldFor("cmake"), "w1");
    p.JobFinished("busy", t0 + 3s);
    EXPECT_EQ(p.Assign(t0 + 3s), (std::vector<Placement::Assignment>{{"cmake", "w1"}}));
}

TEST(DIST005, TheThroughputFromNixBinaryCachesIsMeasuredAndDefaultedAsTheSharedCaches) {
    Placement p;
    auto t = data("proj/CMakeLists.txt", 0);
    auto closure = std::make_shared<StoreClosure>(StoreClosure{{"aaaa-big", static_cast<std::uint64_t>(1000 * MiB)}});
    ClusterJob j = job("cmake", t);
    j.closure = closure;
    p.SetWorker(worker("w1", 8, all(t)));
    p.SetWorker(worker("w2", 8, all(t)));
    // No worker measured yet: 100 MiB/s.
    EXPECT_NEAR(p.FetchEstimate(j, *p.Worker("w1")), 10.0, 0.01);
    // w2 measured 50 MiB/s; w1, unmeasured, takes the median of the others.
    p.MeasuredNix("w2", static_cast<std::uint64_t>(100 * MiB), 2.0);
    EXPECT_NEAR(p.FetchEstimate(j, *p.Worker("w2")), 20.0, 0.01);
    EXPECT_NEAR(p.FetchEstimate(j, *p.Worker("w1")), 20.0, 0.01);
    // A store path it now roots costs nothing.
    p.UpdateStorePaths("w1", {"aaaa-big"}, {});
    EXPECT_NEAR(p.FetchEstimate(j, *p.Worker("w1")), 0.0, 0.01);
    p.UpdateStorePaths("w1", {}, {"aaaa-big"});
    EXPECT_NEAR(p.FetchEstimate(j, *p.Worker("w1")), 20.0, 0.01);
}
