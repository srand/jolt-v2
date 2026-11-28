// The scheduler's choice of worker for each ready job (DIST-003), taking
// jobs in the order of priority and turns of DIST-001. Time is passed in,
// so that the choice can be tested without waiting.
#pragma once

#include "dist/tree.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace jolt::dist {

using Clock = std::chrono::steady_clock;

// A registered worker, as it last reported itself, at most 10 s ago.
struct WorkerState {
    std::string id;
    int free_cpus = 0;
    std::int64_t free_memory = 0;
    std::optional<double> throughput;   // bytes per second from the shared cache, once measured
    std::optional<double> object_cost;  // seconds per missing object, once measured
    std::set<Digest> held;              // the trees and files in its local cache
};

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

    // The worker a ready job is held for, if it is.
    std::optional<std::string> HeldFor(const std::string& job) const;

    // Seconds to fetch what the worker lacks of the job's trees.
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

    double throughputOf(const WorkerState& w) const;
    double objectCostOf(const WorkerState& w) const;
    double remaining(const Running& r, Clock::time_point now) const;
    std::vector<std::size_t> order() const;
};

}  // namespace jolt::dist
