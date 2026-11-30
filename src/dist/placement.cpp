#include "dist/placement.hpp"

#include <algorithm>
#include <functional>
#include <numeric>

namespace jolt::dist {

namespace {

double seconds(Clock::duration d) { return std::chrono::duration<double>(d).count(); }

std::optional<double> median(std::vector<double> v) {
    if (v.empty()) return std::nullopt;
    std::sort(v.begin(), v.end());
    std::size_t n = v.size();
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

}  // namespace

void Placement::SetWorker(WorkerState w) { workers_[w.id] = std::move(w); }

void Placement::JobReady(ClusterJob j, Clock::time_point now) {
    if (std::find(builds_.begin(), builds_.end(), j.build) == builds_.end()) builds_.push_back(j.build);
    ready_.push_back(Ready{std::move(j), now, std::nullopt, {}});
}

void Placement::JobFinished(const std::string& job, Clock::time_point now) {
    auto it = running_.find(job);
    if (it == running_.end()) return;
    const Running& r = it->second;
    if (auto w = workers_.find(r.worker); w != workers_.end()) {
        w->second.free_cpus += r.cpus;
        w->second.free_memory += r.memory;
    }
    auto& h = history_[{r.task, r.kind}];
    h.push_back(seconds(now - r.started));
    while (h.size() > historySize) h.pop_front();
    running_.erase(it);
}

void Placement::RemoveWorker(const std::string& id) {
    workers_.erase(id);
    std::erase_if(running_, [&](const auto& r) { return r.second.worker == id; });
    for (auto& r : ready_) {
        if (r.heldFor == id) r.heldFor.reset();
    }
}

void Placement::UpdateHeld(const std::string& id, const std::vector<Digest>& added, const std::vector<Digest>& removed) {
    auto it = workers_.find(id);
    if (it == workers_.end()) return;
    for (const auto& d : removed) it->second.held.erase(d);
    for (const auto& d : added) it->second.held.insert(d);
}

void Placement::Measured(const std::string& id, std::uint64_t bytes, double seconds) {
    auto it = workers_.find(id);
    if (it == workers_.end() || bytes == 0 || seconds <= 0) return;
    it->second.throughput = static_cast<double>(bytes) / seconds;
}

void Placement::UpdateStorePaths(const std::string& id, const std::vector<std::string>& added, const std::vector<std::string>& removed) {
    auto it = workers_.find(id);
    if (it == workers_.end()) return;
    for (const auto& p : removed) it->second.store_paths.erase(p);
    for (const auto& p : added) it->second.store_paths.insert(p);
}

void Placement::MeasuredNix(const std::string& id, std::uint64_t bytes, double seconds) {
    auto it = workers_.find(id);
    if (it == workers_.end() || bytes == 0 || seconds <= 0) return;
    it->second.nix_throughput = static_cast<double>(bytes) / seconds;
}

void Placement::SetEligible(const std::string& job, std::set<std::string> eligible) {
    for (auto& r : ready_) {
        if (r.job.id != job) continue;
        if (r.heldFor && !eligible.contains(*r.heldFor)) r.heldFor.reset();
        r.job.eligible = std::move(eligible);
        return;
    }
}

void Placement::Forget(const std::string& job) {
    std::erase_if(ready_, [&](const Ready& r) { return r.job.id == job; });
    auto it = running_.find(job);
    if (it == running_.end()) return;
    if (auto w = workers_.find(it->second.worker); w != workers_.end()) {
        w->second.free_cpus += it->second.cpus;
        w->second.free_memory += it->second.memory;
    }
    running_.erase(it);
}

bool Placement::IsReady(const std::string& job) const {
    return std::any_of(ready_.begin(), ready_.end(), [&](const Ready& r) { return r.job.id == job; });
}

const WorkerState* Placement::Worker(const std::string& id) const {
    auto it = workers_.find(id);
    return it == workers_.end() ? nullptr : &it->second;
}

std::optional<std::string> Placement::HeldFor(const std::string& job) const {
    for (const auto& r : ready_) {
        if (r.job.id == job) return r.heldFor;
    }
    return std::nullopt;
}

double Placement::throughputOf(const WorkerState& w) const {
    if (w.throughput && *w.throughput > 0) return *w.throughput;
    std::vector<double> others;
    for (const auto& [id, o] : workers_) {
        if (id != w.id && o.throughput && *o.throughput > 0) others.push_back(*o.throughput);
    }
    return median(others).value_or(defaultThroughput);
}

// Measured and defaulted as the throughput from the shared cache (DIST-003, DIST-005).
double Placement::nixThroughputOf(const WorkerState& w) const {
    if (w.nix_throughput && *w.nix_throughput > 0) return *w.nix_throughput;
    std::vector<double> others;
    for (const auto& [id, o] : workers_) {
        if (id != w.id && o.nix_throughput && *o.nix_throughput > 0) others.push_back(*o.nix_throughput);
    }
    return median(others).value_or(defaultThroughput);
}

double Placement::objectCostOf(const WorkerState& w) const {
    if (w.object_cost) return *w.object_cost;
    std::vector<double> others;
    for (const auto& [id, o] : workers_) {
        if (id != w.id && o.object_cost) others.push_back(*o.object_cost);
    }
    return median(others).value_or(0.0);
}

double Placement::FetchEstimate(const ClusterJob& j, const WorkerState& w) const {
    // What the worker lacks: a subtree it holds is complete in its cache.
    std::uint64_t bytes = 0, objects = 0;
    std::set<Digest> counted;
    std::function<void(const MerkleTree&, const Digest&, bool, std::uint64_t, std::uint64_t)> walk =
        [&](const MerkleTree& t, const Digest& d, bool isTree, std::uint64_t size, std::uint64_t objs) {
            if (w.held.contains(d) || !counted.insert(d).second) return;
            const Tree* tree = isTree ? t.TreeOf(d) : nullptr;
            if (!tree) {
                bytes += size;
                objects += objs;
                return;
            }
            bytes += t.trees.at(d).size();
            ++objects;
            for (const auto& e : tree->entries) {
                if (e.kind == EntryKind::symlink) continue;
                walk(t, e.digest, e.kind == EntryKind::directory, e.size, e.objects);
            }
        };
    for (const MerkleTree* t : j.trees) walk(*t, t->root, true, t->size, t->objects);
    double estimate = static_cast<double>(bytes) / throughputOf(w) + static_cast<double>(objects) * objectCostOf(w);
    // The store paths of its Nix environment that the worker doesn't root,
    // realised from its Nix binary caches, or fetched from the shared cache
    // for the local store paths a client uploaded (DIST-005).
    if (j.closure) {
        std::uint64_t missing = 0, shared = 0;
        for (const auto& p : *j.closure) {
            if (w.store_paths.contains(p.name)) continue;
            (p.shared ? shared : missing) += p.nar_size;
        }
        estimate += static_cast<double>(missing) / nixThroughputOf(w) + static_cast<double>(shared) / throughputOf(w);
    }
    return estimate;
}

// The expected remaining run time of a running job: the moving average of
// its task and kind's past run times, less what it has run; with no
// history, as long again as it has already run.
double Placement::remaining(const Running& r, Clock::time_point now) const {
    double ran = seconds(now - r.started);
    auto it = history_.find({r.task, r.kind});
    if (it == history_.end() || it->second.empty()) return ran;
    double mean = std::accumulate(it->second.begin(), it->second.end(), 0.0) / static_cast<double>(it->second.size());
    return std::max(0.0, mean - ran);
}

std::optional<double> Placement::WaitEstimate(const ClusterJob& j, const WorkerState& w, Clock::time_point now) const {
    int cpus = w.free_cpus;
    std::int64_t memory = w.free_memory;
    if (cpus >= j.cpus && memory >= j.memory) return 0.0;
    std::vector<std::pair<double, const Running*>> frees;
    for (const auto& [id, r] : running_) {
        if (r.worker == w.id) frees.emplace_back(remaining(r, now), &r);
    }
    std::sort(frees.begin(), frees.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [t, r] : frees) {
        cpus += r->cpus;
        memory += r->memory;
        if (cpus >= j.cpus && memory >= j.memory) return t;
    }
    return std::nullopt;
}

// Higher priorities first; within one, the builds take turns, each in the
// order its jobs became ready (DIST-001).
std::vector<std::size_t> Placement::order() const {
    std::map<int, std::map<std::size_t, std::vector<std::size_t>>, std::greater<>> byPriority;  // priority -> build index -> jobs
    for (std::size_t k = 0; k < ready_.size(); ++k) {
        const auto& j = ready_[k].job;
        std::size_t b = static_cast<std::size_t>(std::find(builds_.begin(), builds_.end(), j.build) - builds_.begin());
        byPriority[j.priority][b].push_back(k);
    }
    std::vector<std::size_t> out;
    for (auto& [p, builds] : byPriority) {
        // The turns start with the build after the one last served.
        std::vector<std::vector<std::size_t>*> turns;
        for (auto& [b, jobs] : builds) turns.push_back(&jobs);
        if (auto last = lastServed_.find(p); last != lastServed_.end()) {
            std::size_t lastIndex = static_cast<std::size_t>(std::find(builds_.begin(), builds_.end(), last->second) - builds_.begin());
            std::size_t first = 0;
            for (auto& [b, jobs] : builds) {
                if (b > lastIndex) break;
                ++first;
            }
            std::rotate(turns.begin(), turns.begin() + static_cast<std::ptrdiff_t>(first % turns.size()), turns.end());
        }
        for (std::size_t turn = 0;; ++turn) {
            bool any = false;
            for (auto* jobs : turns) {
                if (turn < jobs->size()) {
                    out.push_back((*jobs)[turn]);
                    any = true;
                }
            }
            if (!any) break;
        }
    }
    return out;
}

std::vector<Placement::Assignment> Placement::Assign(Clock::time_point now) {
    std::vector<Assignment> out;
    std::set<std::size_t> assigned;
    for (std::size_t k : order()) {
        Ready& r = ready_[k];
        const ClusterJob& j = r.job;
        struct Option {
            WorkerState* w;
            double wait, fetch;
            bool free;  // has the job's CPUs and memory now
            double start() const { return wait + fetch; }
        };
        std::vector<Option> options;
        for (const auto& id : j.eligible) {
            auto it = workers_.find(id);
            if (it == workers_.end()) continue;
            auto wait = WaitEstimate(j, it->second, now);
            if (!wait) continue;
            bool free = it->second.free_cpus >= j.cpus && it->second.free_memory >= j.memory;
            options.push_back(Option{&it->second, *wait, FetchEstimate(j, it->second), free});
        }
        if (options.empty()) continue;  // no worker can run it yet (DIST-001)
        auto earliest = [](const std::vector<Option*>& opts) {
            return *std::min_element(opts.begin(), opts.end(), [](const Option* a, const Option* b) {
                if (a->start() != b->start()) return a->start() < b->start();
                if (a->free != b->free) return a->free;  // a free one first
                return a->w->id < b->w->id;
            });
        };
        std::vector<Option*> all, free;
        for (auto& o : options) {
            all.push_back(&o);
            if (o.free) free.push_back(&o);
        }
        Option* best = earliest(all);
        Option* to = nullptr;
        if (best->free) {
            to = best;
        } else {
            // Held for the busy worker with the earliest start, for at most
            // twice the fetch of the best free worker and 30 s; then the
            // best free worker takes it.
            if (r.heldFor != best->w->id) {
                if (!r.heldFor) r.heldSince = now;
                r.heldFor = best->w->id;
            }
            if (!free.empty()) {
                Option* bestFree = earliest(free);
                double cap = std::min(2 * bestFree->fetch, maxHold);
                if (seconds(now - r.heldSince) >= cap) to = bestFree;
            }
        }
        if (!to) continue;  // held: the jobs after it are still assigned
        to->w->free_cpus -= j.cpus;
        to->w->free_memory -= j.memory;
        running_[j.id] = Running{to->w->id, j.task, j.kind, j.cpus, j.memory, now};
        out.push_back(Assignment{j.id, to->w->id});
        lastServed_[j.priority] = j.build;
        assigned.insert(k);
    }
    std::vector<Ready> left;
    for (std::size_t k = 0; k < ready_.size(); ++k) {
        if (!assigned.contains(k)) left.push_back(std::move(ready_[k]));
    }
    ready_ = std::move(left);
    return out;
}

}  // namespace jolt::dist
