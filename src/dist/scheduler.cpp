#include "dist/scheduler.hpp"

#include "dist/wire.hpp"
#include "dsl/config.hpp"

#include <gopp/proto.hpp>

#include <algorithm>
#include <cstring>
#include <format>

namespace jolt::dist {

namespace {

using gopp::make_ptr;
using gopp::ptr;
using gopp::slice;

std::string str(const gopp::string& s) { return std::string(std::string_view(s)); }

std::string text(const slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }

slice<gopp::byte> bytes(std::string_view s) {
    slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}

std::string hex(std::string_view s) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (unsigned char c : s) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

// A digest of a message, or nothing if it isn't 32 bytes.
std::optional<Digest> digestOf(const slice<gopp::byte>& b) {
    Digest d{};
    if (b.size() != d.size()) return std::nullopt;
    std::memcpy(d.data(), b.data(), d.size());
    return d;
}

bool allZero(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](char c) { return c == 0; });
}

std::uint64_t millis(Clock::duration d) {
    return static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(d).count()));
}

const char* stateName(pb::JobState s) {
    switch (s) {
    case pb::JobState::PENDING: return "pending";
    case pb::JobState::READY: return "ready";
    case pb::JobState::STAGING: return "staging";
    case pb::JobState::RUNNING: return "running";
    case pb::JobState::SUCCEEDED: return "succeeded";
    case pb::JobState::FAILED: return "failed";
    case pb::JobState::CANCELLED: return "cancelled";
    default: return "unspecified";
    }
}

bool isFinal(pb::JobState s) { return s == pb::JobState::SUCCEEDED || s == pb::JobState::FAILED || s == pb::JobState::CANCELLED; }

// A toolchain's version, as its definition sets it, matches the version a
// worker's driver reports when it is equal or a prefix up to a dot: "13"
// matches "13.2.0" (DSL-023, DIST-001).
bool versionMatches(const std::string& wanted, const std::string& offered) { return dsl::ToolchainVersionMatches(wanted, offered); }

std::uint32_t capacity(const pb::RegisterWorker& r) { return r.CpuLimit ? r.CpuLimit : r.LogicalCpus; }

std::int64_t memoryCapacity(const pb::RegisterWorker& r) {
    return static_cast<std::int64_t>(r.TotalMemory) - static_cast<std::int64_t>(std::min(r.MemoryThreshold, r.TotalMemory));
}

}  // namespace

Scheduler::Scheduler(SchedulerConfig config, TreeSource trees, Log log, bool verbose)
    : config_(std::move(config)), trees_(std::move(trees)), log_(std::move(log)), verbose_(verbose) {}

// ---------------------------------------------------------------------------
// Builds.Build
// ---------------------------------------------------------------------------

void Scheduler::emit(Build& b, pb::BuildEvent e) {
    e.Seq = b.next_seq++;
    b.log.push_back(std::move(e));
}

Scheduler::Connected Scheduler::Connect(const Caller& who, const pb::ClientEvent& first, Clock::time_point now) {
    if (first.Open) return open(who, *first.Open, first.Seq, now);
    if (first.Attach) return attach(who, *first.Attach, first.Seq, now);
    if (first.NixDerivations) {
        return {Status{Code::invalid_argument, "nix_derivations before any OpenBuild: a build's derivations follow its open"}, {}, 0};
    }
    return {Status{Code::invalid_argument, "the first message of a build must open it or attach to it"}, {}, 0};
}

Scheduler::Connected Scheduler::open(const Caller& who, const pb::OpenBuild& o, std::uint64_t seq, Clock::time_point now) {
    const std::string id = text(o.BuildId);
    const int priority = o.Priority;
    if (who.role != "developer" && who.role != "ci") {
        return {Status{Code::permission_denied, std::format("a {} token may not submit builds", who.role)}, id, 0};
    }
    if (priority < -10 || priority > 10) {
        return {Status{Code::invalid_argument, std::format("the priority {} is outside -10 to 10", priority)}, id, 0};
    }
    const int most = who.role == "ci" ? 10 : 0;
    if (priority > most) {
        return {Status{Code::permission_denied, std::format("the priority {} is higher than a {} token allows: at most {}", priority, who.role, most)}, id,
                0};
    }
    if (o.FingerprintFormatVersion != config_.fingerprint_format_version) {
        std::string msg = std::format(
            "the scheduler uses fingerprint format version {} (Jolt {}), and this client fingerprint format version {} (Jolt {}): "
            "use a Jolt with the scheduler's version",
            config_.fingerprint_format_version, config_.jolt_version, o.FingerprintFormatVersion, str(o.JoltVersion));
        log(std::format("build {} refused: fingerprint format version {} of Jolt {}, the scheduler's is {}", hex(id), o.FingerprintFormatVersion,
                        str(o.JoltVersion), config_.fingerprint_format_version));
        return {Status{Code::failed_precondition, msg}, id, 0};
    }
    if (id.size() != 16) {
        return {Status{Code::invalid_argument, std::format("a build id is 16 bytes, not {}", id.size())}, id, 0};
    }
    if (builds_.contains(id)) {
        return {Status{Code::already_exists, std::format("the build {} is already open; attach to it", hex(id))}, id, 0};
    }
    Build& b = builds_[id];
    b.id = id;
    b.opener = who;
    b.priority = priority;
    b.keep_going = o.KeepGoing;
    b.opened = now;
    b.connection = ++connections_;
    b.last_client_seq = seq;
    for (std::size_t k = 0; k < o.Toolchains.size(); ++k) {
        ToolchainWanted w;
        if (o.Toolchains[k]) w.request = *o.Toolchains[k];
        b.toolchains.push_back(std::move(w));
    }
    if (o.NixEnvironment) {
        b.nix = o.NixEnvironment;
        b.nix_identity = text(o.NixEnvironment->Identity);
        auto closure = std::make_shared<StoreClosure>();
        for (std::size_t k = 0; k < o.NixEnvironment->Closure.size(); ++k) {
            // A local store path without a derivation is one the client
            // uploaded to the shared cache (DIST-005).
            if (const auto& p = o.NixEnvironment->Closure[k]) closure->push_back(ClosurePath{str(p->Name), p->NarSize, p->Local && p->Deriver.view().empty()});
        }
        b.closure = std::move(closure);
    }
    chooseToolchains(b, now, true);
    pb::BuildEvent e;
    e.Opened = make_ptr<pb::BuildOpened>();
    for (std::size_t k = 0; k < b.toolchains.size(); ++k) {
        pb::ToolchainChoice c;
        c.RequestIndex = static_cast<gopp::uint32>(k);
        c.Identity = bytes(b.toolchains[k].identity);
        c.Triple = b.toolchains[k].triple;
        e.Opened->Toolchains = gopp::append(std::move(e.Opened->Toolchains), make_ptr<pb::ToolchainChoice>(std::move(c)));
    }
    emit(b, std::move(e));
    log(std::format("build {} opened by token {} ({}), priority {}", hex(id), who.token_id, who.role, priority));
    return {Status{}, id, b.connection};
}

Scheduler::Connected Scheduler::attach(const Caller& who, const pb::AttachBuild& a, std::uint64_t seq, Clock::time_point now) {
    const std::string id = text(a.BuildId);
    auto it = builds_.find(id);
    if (it == builds_.end()) {
        return {Status{Code::not_found, std::format("the scheduler doesn't know the build {}; open it again", hex(id))}, id, 0};
    }
    Build& b = it->second;
    if (who.token_id != b.opener.token_id) {
        log(std::format("attach to build {} refused: token {} ({}) didn't open it", hex(id), who.token_id, who.role));
        return {Status{Code::permission_denied, std::format("the build {} was opened by another token", hex(id))}, id, 0};
    }
    b.connection = ++connections_;
    if (seq > b.last_client_seq) b.last_client_seq = seq;
    pb::BuildEvent e;
    e.Attached = make_ptr<pb::BuildAttached>();
    e.Attached->LastClientSeq = b.last_client_seq;
    // attached isn't one of the events attach replays: it has no seq of
    // its own, so that the client's last seq stays that of what it got.
    b.first = {std::move(e)};
    b.sent = a.LastEventSeq;
    log(std::format("build {} attached by token {} ({})", hex(id), who.token_id, who.role));
    return {Status{}, id, b.connection};
}

Status Scheduler::FromClient(const std::string& build, std::uint64_t connection, const pb::ClientEvent& e, Clock::time_point now) {
    auto it = builds_.find(build);
    if (it == builds_.end()) return Status{Code::not_found, std::format("the scheduler doesn't know the build {}", hex(build))};
    Build& b = it->second;
    if (b.connection != connection) return Status{Code::failed_precondition, std::format("another call attached to the build {}", hex(build))};
    if (e.Seq != 0) {
        if (e.Seq <= b.last_client_seq) return Status{};  // already received before a reattach
        b.last_client_seq = e.Seq;
    }
    if (e.Open || e.Attach) return Status{Code::invalid_argument, "a build is opened or attached only by the first message of its call"};
    if (e.NixDerivations) {
        // After the open and before the first SubmitJobs, which then finds
        // them all (DIST-005).
        if (b.submitted) return Status{Code::invalid_argument, "nix_derivations after the build's first SubmitJobs: they come before it"};
        if (!b.nix) return Status{Code::invalid_argument, "nix_derivations for a build whose open has no Nix environment"};
        AddNixDerivations(*b.nix, *e.NixDerivations);
        return Status{};
    }
    if (e.Jobs) {
        b.submitted = true;
        return submit(b, *e.Jobs, now);
    }
    if (e.InputsReady) {
        for (std::size_t k = 0; k < e.InputsReady->JobIds.size(); ++k) {
            auto j = b.jobs.find(e.InputsReady->JobIds[k]);
            if (j == b.jobs.end()) return Status{Code::invalid_argument, std::format("inputs ready for job {}, which isn't submitted", e.InputsReady->JobIds[k])};
            if (j->second.inputs_ready) continue;
            j->second.inputs_ready = true;
            if (j->second.state == pb::JobState::READY) becomeReady(b, j->second, now);
        }
        return Status{};
    }
    if (e.Stop) {
        stop(b, e.Stop->CancelRunning, now);
        return Status{};
    }
    if (e.Ack) {
        while (!b.log.empty() && b.log.front().Seq <= e.Ack->Seq) b.log.pop_front();
        return Status{};
    }
    if (e.Finish) {
        drop(b, "finished", now);
        return Status{};
    }
    return Status{Code::invalid_argument, "an empty client event"};
}

Status Scheduler::submit(Build& b, const pb::SubmitJobs& s, Clock::time_point now) {
    for (std::size_t k = 0; k < s.Jobs.size(); ++k) {
        if (!s.Jobs[k]) return Status{Code::invalid_argument, "an empty cluster job"};
        const pb::ClusterJob& cj = *s.Jobs[k];
        if (b.jobs.contains(cj.JobId)) {
            return Status{Code::invalid_argument, std::format("the job id {} was already submitted in the build", cj.JobId)};
        }
        if (!cj.Description || !cj.Description->Influences) {
            return Status{Code::invalid_argument, std::format("the job {} has no description", cj.JobId)};
        }
        // A Nix toolchain is realised from the environment the job names
        // (DIST-005).
        if (cj.Description->NixToolchain && cj.Description->NixEnvironment.size() == 0) {
            return Status{Code::invalid_argument, std::format("the job {} has nix_toolchain set but names no Nix environment", cj.JobId)};
        }
        for (std::size_t d = 0; d < cj.Deps.size(); ++d) {
            if (!b.jobs.contains(cj.Deps[d])) {
                return Status{Code::invalid_argument, std::format("the job {} depends on the job {}, which isn't submitted", cj.JobId, cj.Deps[d])};
            }
        }
        Job& j = b.jobs[cj.JobId];
        j.id = cj.JobId;
        j.key = hex(b.id) + "/" + std::to_string(cj.JobId);
        keys_[j.key] = {b.id, j.id};
        for (std::size_t d = 0; d < cj.Deps.size(); ++d) {
            j.deps.push_back(cj.Deps[d]);
            b.jobs[cj.Deps[d]].dependents.push_back(j.id);
        }
        j.inputs_ready = cj.InputsReady;
        j.description = cj.Description;
        const pb::JobDescription& d = *j.description;
        j.name = str(d.Name);
        if (d.Platform) {
            j.os = str(d.Platform->Os);
            j.arch = str(d.Platform->Arch);
        }
        if (d.NixEnvironment.size() > 0) {
            j.nix = text(d.NixEnvironment);
        }
        // Placed only on workers that offer its capabilities (SANDBOX-005,
        // SANDBOX-006, SANDBOX-007); every worker offers network and
        // sandbox (SANDBOX-004, SANDBOX-009).
        for (std::size_t k = 0; k < d.Influences->Caps.size(); ++k) {
            std::string c = str(d.Influences->Caps[k]);
            if (c != "network" && c != "sandbox") j.caps.push_back(std::move(c));
        }
        // A worker that reports each identity the scheduler chose of the
        // toolchains the job uses: its C/C++, go and rust toolchains', as
        // the description lists them (JobDescription.toolchains, DIST-001).
        // Not influences.toolchain, which may combine several identities.
        // A toolchain a task provides, the Nix toolchain of the environment
        // (placed by has_nix, DIST-005) and one inside an image (placed by
        // its execution platform only, SANDBOX-008) aren't listed.
        if (!d.Root) {
            for (std::size_t t = 0; t < d.Toolchains.size(); ++t) {
                std::string id = text(d.Toolchains[t]);
                if (id.empty() || allZero(id) || std::find(j.toolchains.begin(), j.toolchains.end(), id) != j.toolchains.end()) continue;
                j.toolchains.push_back(std::move(id));
            }
        }
        if (d.Execution && d.Execution->Resources) {
            j.cpus = std::max<int>(1, static_cast<int>(d.Execution->Resources->Cpus));
            if (d.Execution->Resources->Memory) j.memory = static_cast<std::int64_t>(*d.Execution->Resources->Memory);
        }
        if (d.Execution) {
            std::vector<Digest> roots;
            if (auto r = digestOf(d.Execution->InputTree)) roots.push_back(*r);
            for (std::size_t a = 0; a < d.Execution->Dependencies.size(); ++a) {
                if (!d.Execution->Dependencies[a]) continue;
                if (auto r = digestOf(d.Execution->Dependencies[a]->Tree)) roots.push_back(*r);
            }
            for (const auto& r : roots) {
                std::shared_ptr<const MerkleTree> t = trees_ ? trees_(r) : nullptr;
                if (!t) {
                    // Only its root is known: a worker that holds it lacks nothing.
                    auto stub = std::make_shared<MerkleTree>();
                    stub->root = r;
                    stub->size = 0;
                    stub->objects = 1;
                    t = std::move(stub);
                }
                j.trees.push_back(std::move(t));
            }
        }
        j.state = pb::JobState::PENDING;
        if (b.stopping) {
            finish(b, j, pb::JobState::CANCELLED, now);  // added after a failure or stop (ENGINE-003)
        } else {
            updateReadiness(b, j, now);
        }
    }
    if (!b.warned && b.jobs.size() > 100000) {
        b.warned = true;
        log(std::format("build {} has more than 100,000 jobs ({})", hex(b.id), b.jobs.size()));
    }
    return Status{};
}

void Scheduler::ClientGone(const std::string& build, std::uint64_t connection, Clock::time_point now) {
    auto it = builds_.find(build);
    if (it == builds_.end() || it->second.connection != connection) return;
    it->second.connection = 0;
    it->second.away_since = now;
}

std::vector<pb::BuildEvent> Scheduler::TakeEvents(const std::string& build, std::uint64_t connection) {
    std::vector<pb::BuildEvent> out;
    auto it = builds_.find(build);
    if (it == builds_.end() || it->second.connection != connection) return out;
    Build& b = it->second;
    out = std::move(b.first);
    b.first.clear();
    for (const auto& e : b.log) {
        if (e.Seq > b.sent) out.push_back(e);
    }
    if (!b.log.empty()) b.sent = std::max(b.sent, b.log.back().Seq);
    return out;
}

bool Scheduler::ClientCallEnded(const std::string& build, std::uint64_t connection) const {
    auto it = builds_.find(build);
    return it == builds_.end() || it->second.connection != connection;
}

// The identity reported by the most registered workers of the request's
// platform, for its kind and version (DIST-001); ties go to the smallest.
void Scheduler::chooseToolchains(Build& b, Clock::time_point now, bool atOpen) {
    for (std::size_t k = 0; k < b.toolchains.size(); ++k) {
        ToolchainWanted& w = b.toolchains[k];
        if (!w.identity.empty() || w.unavailable) continue;
        std::map<std::string, int> counts;
        std::map<std::string, std::string> triples;  // by identity: the first reported
        for (const auto& [id, worker] : workers_) {
            const auto& r = worker.reg;
            if (!r.Platform || !w.request.Platform) continue;
            if (str(r.Platform->Os) != str(w.request.Platform->Os) || str(r.Platform->Arch) != str(w.request.Platform->Arch)) continue;
            std::set<std::string> offered;  // a worker counts once per identity
            for (std::size_t t = 0; t < r.Toolchains.size(); ++t) {
                const auto& o = r.Toolchains[t];
                if (!o || str(o->Kind) != str(w.request.Kind) || !versionMatches(str(w.request.Version), str(o->Version))) continue;
                offered.insert(text(o->Identity));
                triples.emplace(text(o->Identity), str(o->Triple));
            }
            for (const auto& i : offered) ++counts[i];
        }
        if (counts.empty()) continue;
        auto best = std::max_element(counts.begin(), counts.end(), [](const auto& a, const auto& c) { return a.second < c.second; });
        w.identity = best->first;
        w.triple = triples[w.identity];
        if (!atOpen) {
            pb::BuildEvent e;
            e.Toolchain = make_ptr<pb::ToolchainChoice>();
            e.Toolchain->RequestIndex = static_cast<gopp::uint32>(k);
            e.Toolchain->Identity = bytes(w.identity);
            e.Toolchain->Triple = w.triple;
            emit(b, std::move(e));
        }
    }
}

// ---------------------------------------------------------------------------
// Workers.Work
// ---------------------------------------------------------------------------

void Scheduler::command(const std::string& worker, pb::WorkerCommand c) {
    auto it = workers_.find(worker);
    if (it != workers_.end()) it->second.out.push_back(std::move(c));
}

Scheduler::Registered Scheduler::Connect(const Caller& who, const pb::WorkerEvent& first, Clock::time_point now) {
    if (!first.Register) return {Status{Code::invalid_argument, "the first message of a worker must register it"}, {}, 0};
    if (who.role != "worker") {
        return {Status{Code::permission_denied, std::format("a {} token may not register a worker", who.role)}, str(first.Register->WorkerId), 0};
    }
    return registerWorker(*first.Register, ++connections_, now);
}

Scheduler::Registered Scheduler::registerWorker(const pb::RegisterWorker& r, std::uint64_t connection, Clock::time_point now) {
    const std::string id = str(r.WorkerId);
    if (id.empty()) return {Status{Code::invalid_argument, "a worker registers with its worker id"}, id, 0};
    if (r.FingerprintFormatVersion != config_.fingerprint_format_version) {
        log(std::format("worker {} refused: fingerprint format version {} of Jolt {}, the scheduler's is {}", id, r.FingerprintFormatVersion,
                        str(r.JoltVersion), config_.fingerprint_format_version));
        return {Status{Code::failed_precondition,
                       std::format("the scheduler uses fingerprint format version {} (Jolt {}), and this worker fingerprint format version {} (Jolt {})",
                                   config_.fingerprint_format_version, config_.jolt_version, r.FingerprintFormatVersion, str(r.JoltVersion))},
                id, 0};
    }
    auto existing = workers_.find(id);
    const bool known = existing != workers_.end();
    const bool sameCall = known && existing->second.connection == connection;
    Worker& w = workers_[id];
    w.id = id;
    w.reg = r;
    w.last_seen = now;
    if (!sameCall) w.draining = false;
    w.connection = connection;
    // Environments are sent again, and tried again, after a registration (DIST-005).
    w.envs_sent.clear();
    w.envs_unavailable.clear();

    // Which of the attempts it still has are current; on a new call, the
    // attempts assigned to it that it no longer has return to ready.
    std::set<std::pair<std::string, std::uint64_t>> listed;
    pb::WorkerCommand reply;
    reply.Registered = make_ptr<pb::WorkerRegistered>();
    reply.Registered->HeartbeatIntervalMs = static_cast<gopp::uint32>(millis(config_.heartbeat_interval));
    for (std::size_t k = 0; k < r.InFlight.size(); ++k) {
        Build* b = nullptr;
        if (Job* j = current(r.InFlight[k].get(), id, &b)) {
            listed.insert({b->id, j->id});
            reply.Registered->Current = gopp::append(std::move(reply.Registered->Current), r.InFlight[k]);
        }
    }
    if (known && !sameCall) {
        for (auto& [bid, b] : builds_) {
            for (auto& [jid, j] : b.jobs) {
                if (j.worker == id && (j.state == pb::JobState::STAGING || j.state == pb::JobState::RUNNING) && !listed.contains({bid, jid})) {
                    releaseFromWorker(j, false, now);
                    returnToReady(b, j, std::format("worker {} no longer has it", id), now);
                }
            }
        }
    }
    setWorkerCapacity(w);
    std::string toolchains;
    for (std::size_t k = 0; k < r.Toolchains.size(); ++k) {
        if (!r.Toolchains[k]) continue;
        toolchains += std::format("{}{} {} ({})", toolchains.empty() ? "" : ", ", str(r.Toolchains[k]->Kind), str(r.Toolchains[k]->Version),
                                  str(r.Toolchains[k]->Path));
        // Its triple (DIST-002).
        if (!str(r.Toolchains[k]->Triple).empty()) toolchains += " for " + str(r.Toolchains[k]->Triple);
    }
    // The names of the capabilities it offers (DIST-002), never a value.
    std::string caps;
    for (std::size_t k = 0; k < r.Caps.size(); ++k) caps += (caps.empty() ? ", capabilities " : ", ") + str(r.Caps[k]);
    log(std::format("worker {} {}: Jolt {}, {}/{}, {} CPUs, toolchains {}{}", id, known ? "re-registered" : "registered", str(r.JoltVersion),
                    r.Platform ? str(r.Platform->Os) : "", r.Platform ? str(r.Platform->Arch) : "", r.LogicalCpus,
                    toolchains.empty() ? "none" : toolchains, caps));
    w.out.push_back(std::move(reply));
    for (auto& [bid, b] : builds_) chooseToolchains(b, now, false);
    refreshEligibility(now);
    return {Status{}, id, connection};
}

// What placement knows of a worker's capacity: its CPU limit and memory
// above its threshold, less what the jobs assigned to it take.
void Scheduler::setWorkerCapacity(const Worker& w) {
    WorkerState s;
    s.id = w.id;
    std::int64_t cpus = capacity(w.reg), memory = memoryCapacity(w.reg);
    for (const auto& [bid, b] : builds_) {
        for (const auto& [jid, j] : b.jobs) {
            if (j.worker == w.id && placement_.IsRunning(j.key)) {
                cpus -= j.cpus;
                memory -= j.memory;
            }
        }
    }
    s.free_cpus = static_cast<int>(cpus);
    s.free_memory = memory;
    if (const WorkerState* old = placement_.Worker(w.id)) {
        s.throughput = old->throughput;
        s.object_cost = old->object_cost;
        s.nix_throughput = old->nix_throughput;
    }
    for (std::size_t k = 0; k < w.reg.StorePaths.size(); ++k) s.store_paths.insert(str(w.reg.StorePaths[k]));
    for (std::size_t k = 0; k < w.reg.Held.size(); ++k) {
        if (auto d = digestOf(w.reg.Held[k])) s.held.insert(*d);
    }
    placement_.SetWorker(std::move(s));
}

Scheduler::Job* Scheduler::current(const pb::AttemptId* a, const std::string& worker, Build** build) {
    if (!a) return nullptr;
    auto b = builds_.find(text(a->BuildId));
    if (b == builds_.end()) return nullptr;  // a build it doesn't know, as after a restart
    auto j = b->second.jobs.find(a->JobId);
    if (j == b->second.jobs.end()) return nullptr;
    Job& job = j->second;
    if (job.attempt != a->Attempt || job.worker != worker) return nullptr;
    if (job.state != pb::JobState::STAGING && job.state != pb::JobState::RUNNING) return nullptr;
    if (build) *build = &b->second;
    return &job;
}

Status Scheduler::FromWorker(const std::string& worker, std::uint64_t connection, const pb::WorkerEvent& e, Clock::time_point now) {
    auto it = workers_.find(worker);
    if (it == workers_.end() || it->second.connection != connection) {
        return Status{Code::failed_precondition, std::format("the worker {} is registered on another call", worker)};
    }
    Worker& w = it->second;
    w.last_seen = now;
    if (e.Register) {
        if (str(e.Register->WorkerId) != worker) return Status{Code::invalid_argument, "a worker registers again with the same worker id"};
        auto r = registerWorker(*e.Register, connection, now);
        return r.status;
    }
    if (e.Heartbeat) {
        std::vector<Digest> added, removed;
        for (std::size_t k = 0; k < e.Heartbeat->Added.size(); ++k) {
            if (auto d = digestOf(e.Heartbeat->Added[k])) added.push_back(*d);
        }
        for (std::size_t k = 0; k < e.Heartbeat->Removed.size(); ++k) {
            if (auto d = digestOf(e.Heartbeat->Removed[k])) removed.push_back(*d);
        }
        placement_.UpdateHeld(worker, added, removed);
        std::vector<std::string> pathsAdded, pathsRemoved;
        for (std::size_t k = 0; k < e.Heartbeat->StorePathsAdded.size(); ++k) pathsAdded.push_back(str(e.Heartbeat->StorePathsAdded[k]));
        for (std::size_t k = 0; k < e.Heartbeat->StorePathsRemoved.size(); ++k) pathsRemoved.push_back(str(e.Heartbeat->StorePathsRemoved[k]));
        placement_.UpdateStorePaths(worker, pathsAdded, pathsRemoved);
        return Status{};
    }
    Build* b = nullptr;
    if (e.Running) {
        Job* j = current(e.Running->Attempt.get(), worker, &b);
        if (!j || j->state != pb::JobState::STAGING) return Status{};
        j->state = pb::JobState::RUNNING;
        j->staging_time += now - j->staging_since;
        if (e.Running->Fetched && e.Running->Fetched->Ms > 0) {
            placement_.Measured(worker, e.Running->Fetched->Bytes, static_cast<double>(e.Running->Fetched->Ms) / 1000.0);
        }
        if (e.Running->Realised && e.Running->Realised->Ms > 0) {
            placement_.MeasuredNix(worker, e.Running->Realised->Bytes, static_cast<double>(e.Running->Realised->Ms) / 1000.0);
        }
        pb::BuildEvent ev;
        ev.JobState = make_ptr<pb::JobStateChanged>();
        ev.JobState->JobId = j->id;
        ev.JobState->State = pb::JobState::RUNNING;
        ev.JobState->WorkerId = worker;
        ev.JobState->Attempt = j->attempt;
        ev.JobState->Command = e.Running->Command;
        emit(*b, std::move(ev));
        if (verbose_) log(std::format("build {} job {} running on {}", hex(b->id), j->name, worker));
        return Status{};
    }
    if (e.Returned) {
        Job* j = current(e.Returned->Attempt.get(), worker, &b);
        if (!j) return Status{};
        releaseFromWorker(*j, false, now);
        returnToReady(*b, *j, str(e.Returned->Cause), now);
        return Status{};
    }
    if (e.Output) {
        Job* j = current(e.Output->Attempt.get(), worker, &b);
        if (!j) return Status{};
        pb::BuildEvent ev;
        ev.JobOutput = make_ptr<pb::JobOutput>();
        ev.JobOutput->JobId = j->id;
        ev.JobOutput->Attempt = j->attempt;
        ev.JobOutput->Data = e.Output->Data;
        emit(*b, std::move(ev));
        return Status{};
    }
    if (e.CommandSucceeded) {
        Job* j = current(e.CommandSucceeded->Attempt.get(), worker, &b);
        if (!j || j->state != pb::JobState::RUNNING || j->command_done) return Status{};
        // Its CPUs are free, and its dependents may start here with its
        // local copy while the upload continues (DIST-003, ENGINE-003).
        j->command_done = true;
        placement_.JobFinished(j->key, now);
        for (auto dep : j->dependents) updateReadiness(*b, b->jobs.at(dep), now);
        return Status{};
    }
    if (e.Result) {
        Job* j = current(e.Result->Attempt.get(), worker, &b);
        if (!j) return Status{};  // late or unknown: ignored (principles.md)
        if (!j->command_done) placement_.JobFinished(j->key, now);
        const auto state = e.Result->State == pb::JobState::SUCCEEDED ? pb::JobState::SUCCEEDED : pb::JobState::FAILED;
        finish(*b, *j, state, now, e.Result.get());
        return Status{};
    }
    if (e.EnvironmentUnavailable) {
        // The worker couldn't realise a store path: the job returns to ready
        // without counting, and the worker gets no job that needs that
        // environment until it registers again (DIST-005).
        Job* j = current(e.EnvironmentUnavailable->Attempt.get(), worker, &b);
        const std::string env = text(e.EnvironmentUnavailable->Environment);
        w.envs_unavailable.insert(env);
        if (!j) {
            refreshEligibility(now);
            return Status{};
        }
        if (b->nix_identity == env) {
            b->unrealised = str(e.EnvironmentUnavailable->StorePath);
            b->unrealised_error = str(e.EnvironmentUnavailable->Error);
            b->unrealised_worker = worker;
        }
        log(std::format("worker {} can't prepare the Nix environment {}: {}{}", worker, hex(env),
                        b->unrealised.empty() ? std::string() : std::format("/nix/store/{}: ", str(e.EnvironmentUnavailable->StorePath)),
                        str(e.EnvironmentUnavailable->Error)));
        releaseFromWorker(*j, false, now);
        returnToReady(*b, *j,
                      std::format("worker {} couldn't prepare the Nix environment{}", worker,
                                  e.EnvironmentUnavailable->StorePath.size() ? std::format(": /nix/store/{}", str(e.EnvironmentUnavailable->StorePath))
                                                                             : std::string()),
                      now, false);
        refreshEligibility(now);
        return Status{};
    }
    if (e.Draining) {
        w.draining = true;
        log(std::format("worker {} draining", worker));
        refreshEligibility(now);
        return Status{};
    }
    if (e.Deregister) {
        log(std::format("worker {} deregistered", worker));
        loseWorker(worker, std::format("worker {} deregistered", worker), now);
        return Status{};
    }
    return Status{Code::invalid_argument, "an empty worker event"};
}

void Scheduler::WorkerGone(const std::string& worker, std::uint64_t connection, Clock::time_point now) {
    auto it = workers_.find(worker);
    if (it == workers_.end() || it->second.connection != connection) return;
    it->second.connection = 0;  // no new jobs; lost after the timeout without a message
    refreshEligibility(now);
}

std::vector<pb::WorkerCommand> Scheduler::TakeCommands(const std::string& worker, std::uint64_t connection) {
    std::vector<pb::WorkerCommand> out;
    auto it = workers_.find(worker);
    if (it == workers_.end() || it->second.connection != connection) return out;
    for (auto& c : it->second.out) out.push_back(std::move(c));
    it->second.out.clear();
    return out;
}

bool Scheduler::WorkerCallEnded(const std::string& worker, std::uint64_t connection) const {
    auto it = workers_.find(worker);
    return it == workers_.end() || it->second.connection != connection;
}

void Scheduler::loseWorker(const std::string& id, const std::string& cause, Clock::time_point now) {
    for (auto& [bid, b] : builds_) {
        for (auto& [jid, j] : b.jobs) {
            if (j.worker == id && (j.state == pb::JobState::STAGING || j.state == pb::JobState::RUNNING)) {
                releaseFromWorker(j, false, now);
                returnToReady(b, j, cause, now);
            }
        }
    }
    placement_.RemoveWorker(id);
    workers_.erase(id);
    refreshEligibility(now);
}

// ---------------------------------------------------------------------------
// Jobs
// ---------------------------------------------------------------------------

// A pending job becomes ready once every dependency has succeeded, or, on
// one worker, once those that haven't have finished their commands there
// (ENGINE-003, DIST-003). A ready job that was ready only on one worker
// may go anywhere once its dependencies have all succeeded.
void Scheduler::updateReadiness(Build& b, Job& j, Clock::time_point now) {
    if (j.state != pb::JobState::PENDING && j.state != pb::JobState::READY) return;
    std::string onlyOn;
    bool ready = true;
    for (auto d : j.deps) {
        const Job& dep = b.jobs.at(d);
        if (dep.state == pb::JobState::SUCCEEDED) continue;
        if (dep.state == pb::JobState::FAILED || dep.state == pb::JobState::CANCELLED) {
            finish(b, j, pb::JobState::CANCELLED, now);
            return;
        }
        if (dep.state == pb::JobState::RUNNING && dep.command_done && (onlyOn.empty() || onlyOn == dep.worker)) {
            onlyOn = dep.worker;
            continue;
        }
        ready = false;
    }
    if (ready && !onlyOn.empty()) {
        // Ready only there, and only if that worker can run it; otherwise
        // it waits for the uploads like a job on any other worker.
        Job probe;
        probe.os = j.os;
        probe.arch = j.arch;
        probe.toolchains = j.toolchains;
        probe.nix = j.nix;
        probe.caps = j.caps;
        probe.cpus = j.cpus;
        probe.memory = j.memory;
        probe.only_on = onlyOn;
        if (eligible(b, probe).empty()) ready = false;
    }
    if (j.state == pb::JobState::READY) {
        if (!ready) {
            // A dependency it counted on went back to ready: so does it, to pending.
            placement_.Forget(j.key);
            j.state = pb::JobState::PENDING;
            j.only_on.clear();
            j.no_worker_since.reset();
        } else if (onlyOn != j.only_on) {
            j.only_on = onlyOn;
            auto e = eligible(b, j);
            if (e.empty() && !j.no_worker_since) j.no_worker_since = now;
            if (!e.empty()) j.no_worker_since.reset();
            placement_.SetEligible(j.key, std::move(e));
        }
        return;
    }
    if (!ready) return;
    j.state = pb::JobState::READY;
    j.only_on = onlyOn;
    j.ready_since = now;
    becomeReady(b, j, now);
}

// Hands a ready job whose inputs are in the store to placement.
void Scheduler::becomeReady(Build& b, Job& j, Clock::time_point now) {
    if (!j.inputs_ready || placement_.IsReady(j.key)) return;
    ClusterJob c;
    c.id = j.key;
    c.build = b.id;
    c.priority = b.priority;
    c.task = str(j.description->Influences->Task);
    c.kind = str(j.description->Influences->Kind);
    c.cpus = j.cpus;
    c.memory = j.memory;
    for (const auto& t : j.trees) c.trees.push_back(t.get());
    if (!j.nix.empty()) c.closure = b.closure;
    c.eligible = eligible(b, j);
    j.no_worker_since.reset();
    if (c.eligible.empty()) j.no_worker_since = now;
    placement_.JobReady(std::move(c), now);
}

// The workers that can run a job (DIST-001): connected and not draining, of
// its execution platform, reporting its toolchain identity (unless a task
// provides its toolchain), with as many CPUs and as much memory as it
// declares (DSL-014), and only the one with a dependency's local copy if
// it is ready only there (DIST-003).
std::set<std::string> Scheduler::eligible(const Build& b, const Job& j) const {
    std::set<std::string> out;
    // An environment the build didn't open with can't be sent to any worker.
    if (!j.nix.empty() && j.nix != b.nix_identity) return out;
    for (const auto& [id, w] : workers_) {
        if (!w.connection || w.draining) continue;
        if (!j.only_on.empty() && id != j.only_on) continue;
        const auto& r = w.reg;
        // A Dockerfile RUN step: only on a worker that can run one, of its
        // platform or emulating it (DOCKER-004 rules 4 and 11).
        const bool step = j.description && j.description->Influences && str(j.description->Influences->Kind) == "oci.run";
        if (step && !r.OciRun) continue;
        bool emulates = false;
        for (std::size_t k = 0; step && k < r.EmulatedPlatforms.size(); ++k) emulates = emulates || str(r.EmulatedPlatforms[k]) == j.os + "/" + j.arch;
        if (!r.Platform || ((str(r.Platform->Os) != j.os || str(r.Platform->Arch) != j.arch) && !emulates)) continue;
        if (static_cast<std::int64_t>(capacity(r)) < j.cpus) continue;
        if (static_cast<std::int64_t>(r.TotalMemory) < j.memory) continue;
        // A job that needs a Nix environment: only workers with Nix that
        // haven't failed to prepare it since they registered (DIST-005).
        if (!j.nix.empty() && (!r.HasNix || w.envs_unavailable.contains(j.nix))) continue;
        // Each toolchain identity it needs, among those the worker reports
        // (RegisterWorker.toolchains): C/C++, go and rust alike (DIST-001).
        bool offersAll = true;
        for (const auto& t : j.toolchains) {
            bool offers = false;
            for (std::size_t k = 0; k < r.Toolchains.size() && !offers; ++k) offers = r.Toolchains[k] && text(r.Toolchains[k]->Identity) == t;
            offersAll = offersAll && offers;
        }
        if (!offersAll) continue;
        // Every capability it needs, among those the worker offers
        // (RegisterWorker.caps; SANDBOX-005, SANDBOX-006, SANDBOX-007).
        if (!offersCaps(r, j.caps)) continue;
        out.insert(id);
    }
    return out;
}

void Scheduler::refreshEligibility(Clock::time_point now) {
    for (auto& [bid, b] : builds_) {
        for (auto& [jid, j] : b.jobs) {
            if (j.state != pb::JobState::READY || !placement_.IsReady(j.key)) continue;
            auto e = eligible(b, j);
            if (e.empty() && !j.no_worker_since) j.no_worker_since = now;
            if (!e.empty()) j.no_worker_since.reset();
            placement_.SetEligible(j.key, std::move(e));
        }
    }
}

// The job's attempt no longer takes the worker's CPUs and memory; with
// keepHistory its run time counts for the estimates (DIST-003).
void Scheduler::releaseFromWorker(Job& j, bool keepHistory, Clock::time_point now) {
    if (j.state == pb::JobState::STAGING) j.staging_time += now - j.staging_since;
    if (keepHistory) {
        placement_.JobFinished(j.key, now);
    } else {
        placement_.Forget(j.key);
    }
}

// An infrastructure failure: the job goes back to ready, unless it has
// already returned as often as allowed (ENGINE-003).
void Scheduler::returnToReady(Build& b, Job& j, const std::string& cause, Clock::time_point now, bool counted) {
    j.worker.clear();
    j.command_done = false;
    j.state = pb::JobState::PENDING;
    if (counted) ++j.returns;
    pb::BuildEvent ev;
    ev.JobState = make_ptr<pb::JobStateChanged>();
    ev.JobState->JobId = j.id;
    ev.JobState->State = pb::JobState::READY;
    ev.JobState->Attempt = j.attempt;
    ev.JobState->Cause = cause;
    emit(b, std::move(ev));
    if (verbose_) log(std::format("build {} job {} ready again: {}", hex(b.id), j.name, cause));
    if (j.returns > config_.max_returns) {
        finish(b, j, pb::JobState::FAILED, now, nullptr,
               std::format("{}: returned to ready more than {} times; the last time: {}", j.name, config_.max_returns, cause));
        return;
    }
    if (b.stopping) {
        finish(b, j, pb::JobState::CANCELLED, now);
        return;
    }
    updateReadiness(b, j, now);
    // Dependents that were ready only on that worker, with its local copy,
    // wait for it again.
    for (auto d : j.dependents) updateReadiness(b, b.jobs.at(d), now);
}

void Scheduler::finish(Build& b, Job& j, pb::JobState state, Clock::time_point now, const pb::AttemptResult* result, const std::string& error) {
    if (isFinal(j.state)) return;
    const pb::JobState was = j.state;
    if (was == pb::JobState::READY) {
        placement_.Forget(j.key);
        j.ready_time += now - j.ready_since;
    }
    if ((was == pb::JobState::STAGING || was == pb::JobState::RUNNING) && state == pb::JobState::CANCELLED) {
        // Stopped on its worker; nothing is published (CACHE-INV-002).
        pb::WorkerCommand c;
        c.Cancel = make_ptr<pb::CancelAttempt>();
        c.Cancel->Attempt = make_ptr<pb::AttemptId>();
        c.Cancel->Attempt->BuildId = bytes(b.id);
        c.Cancel->Attempt->JobId = j.id;
        c.Cancel->Attempt->Attempt = j.attempt;
        command(j.worker, std::move(c));
        releaseFromWorker(j, false, now);
    }
    j.state = state;
    pb::BuildEvent ev;
    ev.JobFinished = make_ptr<pb::JobFinished>();
    auto& f = *ev.JobFinished;
    f.JobId = j.id;
    f.State = state;
    f.WorkerId = j.worker;
    f.ReadyMs = millis(j.ready_time);
    f.StagingMs = millis(j.staging_time);
    if (result) {
        f.Fingerprint = result->Fingerprint;
        f.Error = result->Error;
        f.Mismatch = result->Mismatch;
        f.RunMs = result->RunMs;
        if (result->StagingMs) f.StagingMs = result->StagingMs;
    }
    if (!error.empty()) f.Error = error;
    emit(b, std::move(ev));
    if (verbose_) log(std::format("build {} job {} {}{}", hex(b.id), j.name, stateName(state), j.worker.empty() ? "" : " on " + j.worker));
    j.worker.clear();
    j.no_worker_since.reset();
    switch (state) {
    case pb::JobState::SUCCEEDED:
        for (auto d : j.dependents) updateReadiness(b, b.jobs.at(d), now);
        break;
    case pb::JobState::FAILED:
        if (b.keep_going) {
            cancelDependents(b, j, now);
        } else {
            stop(b, false, now);
        }
        break;
    default: cancelDependents(b, j, now); break;
    }
}

void Scheduler::cancelDependents(Build& b, const Job& j, Clock::time_point now) {
    for (auto d : j.dependents) {
        Job& dep = b.jobs.at(d);
        if (dep.state == pb::JobState::PENDING || dep.state == pb::JobState::READY) finish(b, dep, pb::JobState::CANCELLED, now);
    }
}

// Stops scheduling, as a failure or a first interrupt does (ENGINE-003):
// running jobs finish and publish, every other job that isn't final is
// cancelled; with cancelRunning, as a second interrupt, running jobs too.
void Scheduler::stop(Build& b, bool cancelRunning, Clock::time_point now) {
    b.stopping = true;
    for (auto& [jid, j] : b.jobs) {
        if (isFinal(j.state)) continue;
        if (j.state == pb::JobState::RUNNING && !cancelRunning) continue;
        finish(b, j, pb::JobState::CANCELLED, now);
    }
}

// The scheduler forgets the build: its client finished it, or stayed away
// longer than the retention (DIST-004). Its running jobs keep running on
// their workers, whose results are then ignored.
void Scheduler::drop(Build& b, const std::string& why, Clock::time_point now) {
    stop(b, false, now);
    int succeeded = 0, failed = 0, cancelled = 0, running = 0;
    for (auto& [jid, j] : b.jobs) {
        switch (j.state) {
        case pb::JobState::SUCCEEDED: ++succeeded; break;
        case pb::JobState::FAILED: ++failed; break;
        case pb::JobState::CANCELLED: ++cancelled; break;
        default: ++running; break;
        }
        placement_.Forget(j.key);
        keys_.erase(j.key);
    }
    log(std::format("build {} {}: {} succeeded, {} failed, {} cancelled, {} still running", hex(b.id), why, succeeded, failed, cancelled, running));
    builds_.erase(b.id);
}

bool Scheduler::offersCaps(const pb::RegisterWorker& r, const std::vector<std::string>& caps) {
    for (const auto& c : caps) {
        bool offered = false;
        for (std::size_t k = 0; k < r.Caps.size() && !offered; ++k) offered = str(r.Caps[k]) == c;
        if (!offered) return false;
    }
    return true;
}

std::string Scheduler::noWorkerError(const Build& b, const Job& j) const {
    std::string toolchain;
    for (const auto& t : j.toolchains) {
        // Its kind, as the request the scheduler chose it for names it, or
        // else a request of the job's configuration without a choice.
        std::string kind;
        for (const auto& w : b.toolchains) {
            if (w.identity == t) kind = str(w.request.Kind) + " ";
        }
        for (const auto& w : b.toolchains) {
            if (kind.empty() && w.identity.empty() && str(w.request.Configuration) == str(j.description->Configuration)) kind = str(w.request.Kind) + " ";
        }
        toolchain += std::format(" and the {}toolchain identity {}", kind, hex(t));
    }
    std::string memory;
    bool anyHasIt = false;
    for (const auto& [id, w] : workers_) anyHasIt = anyHasIt || static_cast<std::int64_t>(w.reg.TotalMemory) >= j.memory;
    if (j.memory > 0 && !anyHasIt) memory = std::format(", with {} bytes of memory, more than any registered worker has", j.memory);
    // A Nix environment: why no worker could prepare it (DIST-005).
    std::string nix;
    if (!j.nix.empty()) {
        nix = std::format(" and the Nix environment {}", hex(j.nix));
        bool anyNix = false;
        for (const auto& [id, w] : workers_) {
            anyNix = anyNix || (w.reg.HasNix && w.reg.Platform && str(w.reg.Platform->Os) == j.os && str(w.reg.Platform->Arch) == j.arch);
        }
        if (!b.unrealised.empty()) {
            nix += std::format(": worker {} couldn't realise the store path /nix/store/{}{}", b.unrealised_worker, b.unrealised,
                               b.unrealised_error.empty() ? std::string() : ": " + b.unrealised_error);
        } else if (!b.unrealised_worker.empty()) {
            nix += std::format(": worker {} couldn't prepare it{}", b.unrealised_worker, b.unrealised_error.empty() ? std::string() : ": " + b.unrealised_error);
        } else if (!anyNix) {
            nix += std::format(", which only a worker with Nix can prepare, and no registered {}/{} worker has Nix", j.os, j.arch);
        }
    }
    // The capabilities it needs (SANDBOX-005, SANDBOX-006, SANDBOX-007),
    // and those no registered worker offers.
    std::string caps;
    if (!j.caps.empty()) {
        std::string all, missing;
        for (const auto& c : j.caps) {
            all += (all.empty() ? "" : ", ") + std::string("caps.") + c;
            bool anyOffers = false;
            for (const auto& [id, w] : workers_) anyOffers = anyOffers || offersCaps(w.reg, {c});
            if (!anyOffers) missing += (missing.empty() ? "" : ", ") + std::string("caps.") + c;
        }
        caps = std::format(" and the capabilities {}", all);
        if (!missing.empty()) caps += std::format(", and no registered worker offers {}", missing);
    }
    // A Dockerfile RUN step: a worker that runs them, of its platform or
    // emulating it (DOCKER-004 rules 4 and 11).
    std::string step;
    if (j.description && j.description->Influences && str(j.description->Influences->Kind) == "oci.run") {
        bool any = false;
        for (const auto& [id, w] : workers_) any = any || w.reg.OciRun;
        step = any ? std::string(", natively or emulated, on a worker that runs Dockerfile RUN steps")
                   : std::string(", on a worker that runs Dockerfile RUN steps, and no registered worker does: RUN needs newuidmap, newgidmap and a "
                                 "subordinate uid range");
    }
    return std::format("{}: no registered worker could run it within {} s: it needs {}/{}{}{}{}{}{}", j.name,
                       std::chrono::duration_cast<std::chrono::seconds>(config_.no_worker_wait).count(), j.os, j.arch, step, toolchain, nix, caps, memory);
}

void Scheduler::assign(Clock::time_point now) {
    // Jobs no registered worker could run for the whole wait fail (DIST-001).
    for (auto& [bid, b] : builds_) {
        for (auto& [jid, j] : b.jobs) {
            if (j.state == pb::JobState::READY && j.no_worker_since && now - *j.no_worker_since >= config_.no_worker_wait) {
                finish(b, j, pb::JobState::FAILED, now, nullptr, noWorkerError(b, j));
            }
        }
    }
    for (const auto& a : placement_.Assign(now)) {
        auto k = keys_.find(a.job);
        if (k == keys_.end()) continue;
        Build& b = builds_.at(k->second.first);
        Job& j = b.jobs.at(k->second.second);
        j.state = pb::JobState::STAGING;
        ++j.attempt;
        j.worker = a.worker;
        j.ready_time += now - j.ready_since;
        j.staging_since = now;
        pb::WorkerCommand c;
        c.Assign = make_ptr<pb::Assign>();
        c.Assign->Attempt = make_ptr<pb::AttemptId>();
        c.Assign->Attempt->BuildId = bytes(b.id);
        c.Assign->Attempt->JobId = j.id;
        c.Assign->Attempt->Attempt = j.attempt;
        c.Assign->Description = j.description;
        for (auto d : j.deps) {
            const Job& dep = b.jobs.at(d);
            if (dep.state == pb::JobState::RUNNING && dep.command_done && dep.worker == a.worker) {
                c.Assign->LocalDeps = gopp::append(std::move(c.Assign->LocalDeps), dep.id);
            }
        }
        // The Nix environment with the worker's first job that needs it
        // since it registered (DIST-005): its derivations and input sources
        // with it when they fit below the message limit, or otherwise
        // before it, in batches.
        if (!j.nix.empty() && b.nix) {
            auto w = workers_.find(a.worker);
            if (w != workers_.end() && w->second.envs_sent.insert(j.nix).second) {
                c.Assign->NixEnvironment = b.nix;
                if (static_cast<std::size_t>(gopp::proto::Size(c)) > MaxMessageBytes) {
                    auto batches = SplitNixDerivations(*b.nix, NixBatchLimit);
                    if (auto* batch = std::get_if<std::vector<pb::NixDerivations>>(&batches)) {
                        for (auto& x : *batch) {
                            pb::WorkerCommand n;
                            n.NixDerivations = make_ptr<pb::WorkerNixDerivations>();
                            n.NixDerivations->Environment = b.nix->Identity;
                            n.NixDerivations->Batch = make_ptr<pb::NixDerivations>(std::move(x));
                            command(a.worker, std::move(n));
                        }
                    }
                    c.Assign->NixEnvironment = WithoutNixDerivations(*b.nix);
                }
            }
        }
        command(a.worker, std::move(c));
        pb::BuildEvent ev;
        ev.JobState = make_ptr<pb::JobStateChanged>();
        ev.JobState->JobId = j.id;
        ev.JobState->State = pb::JobState::STAGING;
        ev.JobState->WorkerId = a.worker;
        ev.JobState->Attempt = j.attempt;
        emit(b, std::move(ev));
        if (verbose_) log(std::format("build {} job {} staging on {}", hex(b.id), j.name, a.worker));
    }
}

void Scheduler::Tick(Clock::time_point now) {
    // Workers without a message for the timeout are lost (principles.md).
    std::vector<std::string> lost;
    for (const auto& [id, w] : workers_) {
        if (now - w.last_seen >= config_.worker_timeout) lost.push_back(id);
    }
    for (const auto& id : lost) {
        log(std::format("worker {} lost", id));
        loseWorker(id, std::format("worker {} was lost", id), now);
    }
    // Builds whose client stayed away longer than the retention (DIST-004).
    std::vector<std::string> away;
    for (const auto& [id, b] : builds_) {
        if (!b.connection && now - b.away_since >= config_.retention) away.push_back(id);
    }
    for (const auto& id : away) drop(builds_.at(id), "dropped after its retention", now);
    // Toolchains no worker reported within the wait (DIST-001).
    for (auto& [id, b] : builds_) {
        if (now - b.opened < config_.no_worker_wait) continue;
        for (std::size_t k = 0; k < b.toolchains.size(); ++k) {
            auto& w = b.toolchains[k];
            if (!w.identity.empty() || w.unavailable) continue;
            w.unavailable = true;
            pb::BuildEvent e;
            e.Toolchain = make_ptr<pb::ToolchainChoice>();
            e.Toolchain->RequestIndex = static_cast<gopp::uint32>(k);
            e.Toolchain->Unavailable = true;
            emit(b, std::move(e));
        }
    }
    assign(now);
}

// ---------------------------------------------------------------------------

bool Scheduler::HasBuild(const std::string& build) const { return builds_.contains(build); }

bool Scheduler::HasWorker(const std::string& worker) const { return workers_.contains(worker); }

std::optional<pb::NixEnvironment> Scheduler::NixEnvironmentOf(const std::string& build) const {
    auto b = builds_.find(build);
    if (b == builds_.end() || !b->second.nix) return std::nullopt;
    return *b->second.nix;
}

std::optional<pb::JobState> Scheduler::StateOf(const std::string& build, std::uint64_t job) const {
    auto b = builds_.find(build);
    if (b == builds_.end()) return std::nullopt;
    auto j = b->second.jobs.find(job);
    if (j == b->second.jobs.end()) return std::nullopt;
    return j->second.state;
}

std::optional<std::pair<std::string, std::uint32_t>> Scheduler::AttemptOf(const std::string& build, std::uint64_t job) const {
    auto b = builds_.find(build);
    if (b == builds_.end()) return std::nullopt;
    auto j = b->second.jobs.find(job);
    if (j == b->second.jobs.end() || j->second.worker.empty()) return std::nullopt;
    return std::pair(j->second.worker, j->second.attempt);
}

}  // namespace jolt::dist
