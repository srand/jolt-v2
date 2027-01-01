// The scheduler's choice of worker for each ready job (DIST-003), taking
// jobs in the order of priority and turns of DIST-001. Time is passed in,
// so that the choice can be tested without waiting.
#pragma once

#include "dist/tree.hpp"
#include "util/clock.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace jolt::dist {

using Clock = util::SteadyClock;

// A registered worker, as it last reported itself, at most 10 s ago.
struct WorkerState {
    std::string id;
    int free_cpus = 0;
    std::int64_t free_memory = 0;
    std::optional<double> throughput;   // bytes per second from the shared cache, once measured
    std::optional<double> object_cost;  // seconds per missing object, once measured
    std::set<Digest> held;              // the trees and files in its local cache
    // DIST-005: the store paths it keeps rooted, by name, and its
    // throughput from its Nix binary caches, once measured.
    std::set<std::string> store_paths;
    std::optional<double> nix_throughput;
};

// The closure of a build's Nix environment: each store path's name and NAR
// size, and whether a worker that lacks it fetches it from the shared cache,
// a local store path the client uploaded, rather than from its Nix binary
// caches (DIST-005).
struct ClosurePath {
    std::string name;
    std::uint64_t nar_size = 0;
    bool shared = false;
};
using StoreClosure = std::vector<ClosurePath>;

// A job that executes commands, as the scheduler sees it.
struct ClusterJob {
    std::string id;
    std::string build;
    int priority = 0;  // the build's, -10 to 10 (DIST-001)
    std::string task, kind;  // whose past run times predict its own
    int cpus = 1;            // DSL-014
    std::int64_t memory = 0;
    // Its input tree and the trees of the dependency artifacts it reads.
    std::vector<const MerkleTree*> trees;
    std::set<std::string> eligible;  // the workers that can run it (DIST-001)
    // The closure of the Nix environment it needs, if it needs one (DIST-005).
    std::shared_ptr<const StoreClosure> closure;
};

class Placement {
public:
    // Registers a worker or updates what it reported.
    void SetWorker(WorkerState w);
    void JobReady(ClusterJob j, Clock::time_point now);
    // A job ran to its end on its worker: its CPUs and memory are free
    // again, and its run time joins its task and kind's history.
    void JobFinished(const std::string& job, Clock::time_point now);

    struct Assignment {
        std::string job, worker;
        bool operator==(const Assignment&) const = default;
    };
    // Assigns the ready jobs that can be now, in the order of priority and
    // turns (DIST-001); called when a job becomes ready, when a worker frees
    // capacity, and as time passes.
    std::vector<Assignment> Assign(Clock::time_point now);

    // Forgets a worker that was lost, deregistered or went away: the jobs it
    // ran no longer count as running (their history isn't kept), and no
    // ready job is held for it any more.
    void RemoveWorker(const std::string& id);
    // What a worker's local cache gained and lost since it last reported,
    // as a heartbeat says (DIST-003).
    void UpdateHeld(const std::string& id, const std::vector<Digest>& added, const std::vector<Digest>& removed);
    // A measured fetch from the shared cache onto a worker: its throughput
    // from now on (DIST-003).
    void Measured(const std::string& id, std::uint64_t bytes, double seconds);
    // The store paths a worker now roots and no longer roots (DIST-005).
    void UpdateStorePaths(const std::string& id, const std::vector<std::string>& added, const std::vector<std::string>& removed);
    // A measured realisation from a worker's Nix binary caches: its
    // throughput from them from now on (DIST-005).
    void MeasuredNix(const std::string& id, std::uint64_t bytes, double seconds);
    // Changes the workers that can run a ready job, as workers come and go
    // or as the job becomes ready only on one worker (DIST-003).
    void SetEligible(const std::string& job, std::set<std::string> eligible);
    // Forgets a ready or running job without keeping its run time: it was
    // cancelled, or returned to ready. A running job's CPUs and memory are
    // free again.
    void Forget(const std::string& job);
    bool IsReady(const std::string& job) const;
    bool IsRunning(const std::string& job) const { return running_.contains(job); }
    const WorkerState* Worker(const std::string& id) const;

    // The worker a ready job is held for, if it is.
    std::optional<std::string> HeldFor(const std::string& job) const;

    // Seconds to fetch what the worker lacks of the job's trees, and to
    // realise what it lacks of the closure of its Nix environment (DIST-005).
    double FetchEstimate(const ClusterJob& j, const WorkerState& w) const;
    // Seconds until the worker has the job's CPUs and memory free; nothing
    // if it never will while its running jobs are all it runs.
    std::optional<double> WaitEstimate(const ClusterJob& j, const WorkerState& w, Clock::time_point now) const;

    // The assumptions of the estimates.
    static constexpr double defaultThroughput = 100.0 * (1 << 20);  // 100 MiB/s, with no worker measured
    static constexpr double maxHold = 30.0;                       // seconds
    static constexpr std::size_t historySize = 10;                // run times kept per task and kind

private:
    struct Ready {
        ClusterJob job;
        Clock::time_point since;
        std::optional<std::string> heldFor;
        Clock::time_point heldSince;
    };
    struct Running {
        std::string worker, task, kind;
        int cpus = 1;
        std::int64_t memory = 0;
        Clock::time_point started;
    };
    std::map<std::string, WorkerState> workers_;
    std::vector<Ready> ready_;  // in the order they became ready
    std::map<std::string, Running> running_;
    std::map<std::pair<std::string, std::string>, std::deque<double>> history_;
    std::vector<std::string> builds_;  // in the order their first job became ready
    // The build a job was last assigned from, per priority: the next turn
    // starts after it, across calls of Assign (DIST-001).
    std::map<int, std::string> lastServed_;

    double throughputOf(const WorkerState& w) const;
    double nixThroughputOf(const WorkerState& w) const;
    double objectCostOf(const WorkerState& w) const;
    double remaining(const Running& r, Clock::time_point now) const;
    std::vector<std::size_t> order() const;
};

}  // namespace jolt::dist
