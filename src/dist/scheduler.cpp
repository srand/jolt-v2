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

// The kinds whose identity the choice matches to the configuration's arch
// by triple: the C/C++ toolchains (DIST-001 rule 10).
bool byTarget(std::string_view kind) { return kind == "gcc" || kind == "clang" || kind == "msvc"; }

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
    // An inspect token only lists the cluster (SEC-001 rule 10, DIST-008).
    if (who.role == "inspect" && (first.Open || first.Attach)) {
        return {Status{Code::permission_denied, "an inspect token may not submit builds: it may only list the cluster"}, {}, 0};
    }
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
        c.ClangTidy = bytes(b.toolchains[k].clang_tidy);  // CXX-010 rule 12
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
        stop(b, e.Stop->CancelRunning, now, true);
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
    if (e.Offer || e.ClientCommandSucceeded || e.ClientResult || e.ClientReturned) return fromClientJob(b, e, now);
    return Status{Code::invalid_argument, "an empty client event"};
}

// The client's offer, and the jobs it ran for the cluster (DIST-001 rules
// 25 to 33, contracts/scheduler.proto ClientOffer).
Status Scheduler::fromClientJob(Build& b, const pb::ClientEvent& e, Clock::time_point now) {
    if (e.Offer) {
        pb::ClientOffer o = *e.Offer;
        // Only identities the scheduler chose from what workers report,
        // never the client's own (rule 37).
        gopp::slice<gopp::slice<gopp::byte>> chosen;
        for (std::size_t k = 0; k < o.Toolchains.size(); ++k) {
            const std::string id = text(o.Toolchains[k]);
            bool isChosen = false;
            for (const auto& w : b.toolchains) isChosen = isChosen || (!w.identity.empty() && w.identity == id);
            if (isChosen) chosen = gopp::append(std::move(chosen), o.Toolchains[k]);
        }
        o.Toolchains = std::move(chosen);
        // The same for its clang-tidy identities (CXX-010 rule 12).
        gopp::slice<gopp::slice<gopp::byte>> tidies;
        for (std::size_t k = 0; k < o.ClangTidies.size(); ++k) {
            const std::string id = text(o.ClangTidies[k]);
            bool isChosen = false;
            for (const auto& w : b.toolchains) isChosen = isChosen || (!w.clang_tidy.empty() && w.clang_tidy == id);
            if (isChosen) tidies = gopp::append(std::move(tidies), o.ClangTidies[k]);
        }
        o.ClangTidies = std::move(tidies);
        b.offered_cpus = std::max<std::int64_t>(b.offered_cpus, o.FreeCpus);
        b.offered_memory = std::max<std::int64_t>(b.offered_memory, static_cast<std::int64_t>(o.FreeMemory));
        b.offer = std::move(o);
        return Status{};
    }
    if (e.ClientCommandSucceeded) {
        Job* j = currentOnClient(b, e.ClientCommandSucceeded->Attempt.get());
        if (!j || j->command_done) return Status{};
        // Its dependents may start on the client with its local copy while
        // the upload continues (rule 30, DIST-003).
        j->command_done = true;
        for (auto dep : j->dependents) updateReadiness(b, b.jobs.at(dep), now);
        return Status{};
    }
    if (e.ClientResult) {
        const pb::ClientJobResult& r = *e.ClientResult;
        Job* j = currentOnClient(b, r.Attempt.get());
        if (!j) return Status{};  // late or unknown: ignored (principles.md)
        if (r.State != pb::JobState::SUCCEEDED) {
            // It failed on the client (ENGINE-003), which applies the
            // failure policy to what it runs (rule 29).
            finish(b, *j, pb::JobState::FAILED, now, nullptr, str(r.Error).empty() ? j->name + ": failed on the client" : str(r.Error));
            return Status{};
        }
        if (r.LocalOnly) {
            // Only in the client's local cache: every job that reads it goes
            // only to the client (rule 33).
            b.local_only.insert(text(r.Fingerprint));
            j->local_only_result = true;
            for (auto dep : j->dependents) b.jobs.at(dep).client_only = true;
        }
        finish(b, *j, pb::JobState::SUCCEEDED, now);
        return Status{};
    }
    // client_returned: back to ready, counted toward the returns (rule 29).
    Job* j = currentOnClient(b, e.ClientReturned->Attempt.get());
    if (!j) return Status{};
    j->on_client = false;
    j->staging_time += now - j->staging_since;
    returnToReady(b, *j, str(e.ClientReturned->Cause), now, true, false);
    return Status{};
}

Scheduler::Job* Scheduler::currentOnClient(Build& b, const pb::ClientAttempt* a) {
    if (!a) return nullptr;
    auto it = b.jobs.find(a->JobId);
    if (it == b.jobs.end()) return nullptr;
    Job& j = it->second;
    if (!j.on_client || j.attempt != a->Attempt) return nullptr;
    if (j.state != pb::JobState::STAGING && j.state != pb::JobState::RUNNING) return nullptr;
    return &j;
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
        j.group = str(d.TaskInstance);  // ENGINE-018 rule 11
        j.keep_going = d.KeepGoing;
        j.after_failure = d.AfterFailure;
        j.failure_fails_nothing = d.FailureFailsNothing;  // DSL-044 rule 7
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
        // And the credentials of its hosts (DOWNLOAD-003 rule 7), which a
        // worker offers as "credential.<host>" and the client too.
        for (std::size_t k = 0; k < d.CredentialHosts.size(); ++k) j.caps.push_back("credential." + str(d.CredentialHosts[k]));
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
            // A cxx.tidy job's clang-tidy (CXX-010 rule 12).
            if (d.ClangTidy && d.ClangTidy->size() > 0) j.clang_tidy = text(*d.ClangTidy);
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
        // It reads an artifact only the client holds (rule 33): named so in
        // a resubmit, or known from the client's results.
        j.client_only = cj.ClientOnly;
        if (d.Execution) {
            for (std::size_t a = 0; a < d.Execution->Dependencies.size(); ++a) {
                if (d.Execution->Dependencies[a] && b.local_only.contains(text(d.Execution->Dependencies[a]->Producer))) j.client_only = true;
            }
        }
        if (d.Root && b.local_only.contains(text(d.Root->Producer))) j.client_only = true;
        for (auto dep : j.deps) j.client_only = j.client_only || b.jobs.at(dep).local_only_result;
        j.state = pb::JobState::PENDING;
        if (cj.OnClient) {
            // Still staging or running on the client, which resubmits it
            // (rule 31, DIST-004): assigned to no worker.
            j.state = pb::JobState::STAGING;
            j.on_client = true;
            j.attempt = cj.ClientAttempt;
            j.staging_since = now;
            j.client_seq = 0;
        } else if (halted(b, j)) {
            // Added after a failure or stop (ENGINE-003), unless the
            // failures spare it (ENGINE-018 rule 11).
            finish(b, j, pb::JobState::CANCELLED, now);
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

bool TripleForArch(std::string_view triple, std::string_view arch) {
    if (triple.empty() || arch.empty()) return true;
    const std::string_view first = triple.substr(0, triple.find('-'));
    if (first == "x86_64") return arch == "amd64";
    if (first == "aarch64" || first == "arm64") return arch == "arm64";
    return true;
}

bool Scheduler::ClientCallEnded(const std::string& build, std::uint64_t connection) const {
    auto it = builds_.find(build);
    return it == builds_.end() || it->second.connection != connection;
}

// The identity reported by the most registered workers of the request's
// platform, for its kind and version (DIST-001), and, of a C/C++
// toolchain, whose triple is for the configuration's arch (rule 10); ties
// go to the smallest.
// Then, for a gcc or clang toolchain, the clang-tidy identity reported by
// the most of the workers that report that identity, ties to the smallest
// likewise (CXX-010 rule 12).
void Scheduler::chooseToolchains(Build& b, Clock::time_point now, bool atOpen) {
    for (std::size_t k = 0; k < b.toolchains.size(); ++k) {
        ToolchainWanted& w = b.toolchains[k];
        if (w.unavailable) continue;
        const std::string kind = str(w.request.Kind);
        const bool tidy = kind == "gcc" || kind == "clang";
        if (!w.identity.empty() && (!tidy || !w.clang_tidy.empty())) continue;
        bool changed = false;
        if (w.identity.empty()) {
            std::map<std::string, int> counts;
            std::map<std::string, std::string> triples;  // by identity: the first reported
            for (const auto& [id, worker] : workers_) {
                const auto& r = worker.reg;
                if (!r.Platform || !w.request.Platform) continue;
                if (str(r.Platform->Os) != str(w.request.Platform->Os) || str(r.Platform->Arch) != str(w.request.Platform->Arch)) continue;
                std::set<std::string> offered;  // a worker counts once per identity
                for (std::size_t t = 0; t < r.Toolchains.size(); ++t) {
                    const auto& o = r.Toolchains[t];
                    if (!o || str(o->Kind) != kind || !versionMatches(str(w.request.Version), str(o->Version))) continue;
                    // Of a C/C++ toolchain, those for the configuration's
                    // own arch (rule 10).
                    if (byTarget(kind) && !TripleForArch(str(o->Triple), str(w.request.TargetArch))) continue;
                    offered.insert(text(o->Identity));
                    triples.emplace(text(o->Identity), str(o->Triple));
                }
                for (const auto& i : offered) ++counts[i];
            }
            if (counts.empty()) continue;
            auto best = std::max_element(counts.begin(), counts.end(), [](const auto& a, const auto& c) { return a.second < c.second; });
            w.identity = best->first;
            w.triple = triples[w.identity];
            changed = true;
        }
        if (tidy && w.clang_tidy.empty()) {
            std::map<std::string, int> counts;
            for (const auto& [id, worker] : workers_) {
                const auto& r = worker.reg;
                if (!r.Platform || !w.request.Platform) continue;
                if (str(r.Platform->Os) != str(w.request.Platform->Os) || str(r.Platform->Arch) != str(w.request.Platform->Arch)) continue;
                std::set<std::string> offered;  // a worker counts once per identity
                for (std::size_t t = 0; t < r.Toolchains.size(); ++t) {
                    const auto& o = r.Toolchains[t];
                    if (!o || str(o->Kind) != kind || text(o->Identity) != w.identity || o->ClangTidy.size() == 0) continue;
                    offered.insert(text(o->ClangTidy));
                }
                for (const auto& i : offered) ++counts[i];
            }
            if (!counts.empty()) {
                auto best = std::max_element(counts.begin(), counts.end(), [](const auto& a, const auto& c) { return a.second < c.second; });
                w.clang_tidy = best->first;
                changed = true;
            }
        }
        if (changed && !atOpen) {
            pb::BuildEvent e;
            e.Toolchain = make_ptr<pb::ToolchainChoice>();
            e.Toolchain->RequestIndex = static_cast<gopp::uint32>(k);
            e.Toolchain->Identity = bytes(w.identity);
            e.Toolchain->Triple = w.triple;
            e.Toolchain->ClangTidy = bytes(w.clang_tidy);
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
        return {Status{Code::permission_denied, std::format("{} {} token may not register a worker", who.role == "inspect" ? "an" : "a", who.role)}, str(first.Register->WorkerId), 0};
    }
    Registered r = registerWorker(*first.Register, ++connections_, now);
    // Its token, for jolt cluster ls (DIST-008).
    if (r.status.ok()) workers_[r.worker].token_id = who.token_id;
    return r;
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
        ev.JobOutput->Stderr = e.Output->Stderr;  // ENGINE-006 rules 7 and 28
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
        // The client counts it as succeeded from now on (ENGINE-006 rule
        // 14, JobCommandSucceeded).
        pb::BuildEvent ev;
        ev.JobCommandSucceeded = make_ptr<pb::JobCommandSucceeded>();
        ev.JobCommandSucceeded->JobId = j->id;
        ev.JobCommandSucceeded->Attempt = j->attempt;
        emit(*b, std::move(ev));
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
    bool onClient = false;  // ready only on the client, with its local copy (DIST-001 rule 30)
    for (auto d : j.deps) {
        const Job& dep = b.jobs.at(d);
        if (dep.state == pb::JobState::SUCCEEDED) continue;
        if (dep.state == pb::JobState::FAILED || dep.state == pb::JobState::CANCELLED) {
            // A job with after_failure waits for its dependencies to end,
            // whatever their end (ENGINE-018 rules 3 and 11).
            if (j.after_failure) continue;
            finish(b, j, pb::JobState::CANCELLED, now);
            return;
        }
        if (dep.on_client && dep.command_done) {
            onClient = true;
            continue;
        }
        if (dep.state == pb::JobState::RUNNING && dep.command_done && (onlyOn.empty() || onlyOn == dep.worker)) {
            onlyOn = dep.worker;
            continue;
        }
        ready = false;
    }
    // Not both on a worker and on the client; and on the client only if it
    // can run it, or else it waits for the upload.
    if (onClient && (!onlyOn.empty() || !clientCanRun(b, j))) ready = false;
    if (ready && !onlyOn.empty()) {
        // Ready only there, and only if that worker can run it; otherwise
        // it waits for the uploads like a job on any other worker.
        Job probe;
        probe.os = j.os;
        probe.arch = j.arch;
        probe.toolchains = j.toolchains;
        probe.clang_tidy = j.clang_tidy;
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
            j.only_client_now = false;
            j.no_worker_since.reset();
        } else if (onClient != j.only_client_now) {
            j.only_client_now = onClient;
            if (onClient) {
                placement_.Forget(j.key);
                j.no_worker_since.reset();
            } else {
                becomeReady(b, j, now);
            }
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
    j.only_client_now = onClient;
    j.ready_since = now;
    becomeReady(b, j, now);
}

// Hands a ready job whose inputs are in the store to placement.
void Scheduler::becomeReady(Build& b, Job& j, Clock::time_point now) {
    if (!j.inputs_ready || placement_.IsReady(j.key)) return;
    // Only the client may run it (DIST-001 rules 30 and 33).
    if (j.client_only || j.only_client_now) return;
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
        // A cxx.tidy job's clang-tidy, reported with one of those
        // toolchains (CXX-010 rule 12).
        if (!j.clang_tidy.empty()) {
            bool offers = false;
            for (std::size_t k = 0; k < r.Toolchains.size() && !offers; ++k) {
                const auto& o = r.Toolchains[k];
                offers = o && text(o->ClangTidy) == j.clang_tidy &&
                         std::find(j.toolchains.begin(), j.toolchains.end(), text(o->Identity)) != j.toolchains.end();
            }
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
void Scheduler::returnToReady(Build& b, Job& j, const std::string& cause, Clock::time_point now, bool counted, bool announce) {
    j.worker.clear();
    j.on_client = false;
    j.command_done = false;
    j.state = pb::JobState::PENDING;
    if (counted) ++j.returns;
    if (announce) {
        pb::BuildEvent ev;
        ev.JobState = make_ptr<pb::JobStateChanged>();
        ev.JobState->JobId = j.id;
        ev.JobState->State = pb::JobState::READY;
        ev.JobState->Attempt = j.attempt;
        ev.JobState->Cause = cause;
        emit(b, std::move(ev));
    }
    if (verbose_) log(std::format("build {} job {} ready again: {}", hex(b.id), j.name, cause));
    if (j.returns > config_.max_returns) {
        finish(b, j, pb::JobState::FAILED, now, nullptr,
               std::format("{}: returned to ready more than {} times; the last time: {}", j.name, config_.max_returns, cause));
        return;
    }
    if (halted(b, j)) {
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
    if ((was == pb::JobState::STAGING || was == pb::JobState::RUNNING) && state == pb::JobState::CANCELLED && !j.on_client) {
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
    // The client reported an attempt it ran itself: it isn't told again
    // (contracts/scheduler.proto ClientAssign).
    if (!j.on_client) {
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
            f.Detail = result->Detail;  // PUBLISH-001
        }
        if (!error.empty()) f.Error = error;
        emit(b, std::move(ev));
    }
    if (verbose_) {
        log(std::format("build {} job {} {}{}", hex(b.id), j.name, stateName(state),
                        j.on_client ? " on the client" : j.worker.empty() ? "" : " on " + j.worker));
    }
    j.on_client = false;
    j.worker.clear();
    j.no_worker_since.reset();
    switch (state) {
    case pb::JobState::SUCCEEDED:
        for (auto d : j.dependents) updateReadiness(b, b.jobs.at(d), now);
        break;
    case pb::JobState::FAILED:
        // A check job's failure fails nothing by itself (DSL-044 rule 7):
        // the build's other jobs go on, and the client fails the
        // evaluations that read its result.
        if (j.failure_fails_nothing) {
            cancelDependents(b, j, now);
            break;
        }
        noteFailure(b, j);  // ENGINE-018
        cancelDependents(b, j, now);
        if (!b.keep_going) stop(b, false, now);
        break;
    default: cancelDependents(b, j, now); break;
    }
}

// Its dependents that haven't started are cancelled, but those with
// after_failure, which wait for it to end whatever its end (ENGINE-018
// rules 3 and 11).
void Scheduler::cancelDependents(Build& b, const Job& j, Clock::time_point now) {
    for (auto d : j.dependents) {
        Job& dep = b.jobs.at(d);
        if (dep.state != pb::JobState::PENDING && dep.state != pb::JobState::READY) continue;
        if (dep.after_failure) updateReadiness(b, dep, now);
        else finish(b, dep, pb::JobState::CANCELLED, now);
    }
}

// The client's rules (engine::Build::sparedLocked): a failed keep_going
// job spares the keep_going and after_failure jobs of its task instance; a
// failure of a job without keep_going, of the same task instance, spares
// only its after_failure jobs; a failure of another task instance, or a
// stop of the client's, spares none (ENGINE-018 rules 2, 3 and 11).
bool Scheduler::spared(const Build& b, const Job& j) {
    if (b.unspared || b.fail_mixed || !b.fail_group || j.group.empty() || j.group != *b.fail_group) return false;
    return j.after_failure || (j.keep_going && !b.fail_plain);
}

void Scheduler::noteFailure(Build& b, const Job& j) {
    if (j.group.empty() || (b.fail_group && *b.fail_group != j.group)) b.fail_mixed = true;
    if (!b.fail_group) b.fail_group = j.group;
    if (!j.keep_going) b.fail_plain = true;
}

// Stops scheduling, as a failure or a first interrupt does (ENGINE-003):
// running jobs finish and publish, every other job that isn't final is
// cancelled, but those the failures so far spare (ENGINE-018 rule 11);
// with cancelRunning, as a second interrupt, running jobs too. Called
// again after a later failure, which may stop what an earlier one spared.
void Scheduler::stop(Build& b, bool cancelRunning, Clock::time_point now, bool fromClient) {
    b.stopping = true;
    if (fromClient) b.unspared = true;
    for (auto& [jid, j] : b.jobs) {
        if (isFinal(j.state)) continue;
        if (spared(b, j)) continue;
        if (j.state == pb::JobState::RUNNING && !cancelRunning) continue;
        // The client stops those assigned to it by the same policy (DIST-001).
        if (j.on_client) continue;
        finish(b, j, pb::JobState::CANCELLED, now);
    }
}

// The scheduler forgets the build: its client finished it, or stayed away
// longer than the retention (DIST-004). Its running jobs keep running on
// their workers, whose results are then ignored.
void Scheduler::drop(Build& b, const std::string& why, Clock::time_point now) {
    stop(b, false, now, true);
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
    if (!j.clang_tidy.empty()) toolchain += std::format(" with the clang-tidy identity {}", hex(j.clang_tidy));  // CXX-010 rule 12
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
            // Not while the client can run it (DIST-001 rules 15 and 25).
            if (j.state == pb::JobState::READY && j.no_worker_since && now - *j.no_worker_since >= config_.no_worker_wait && !clientCanRun(b, j)) {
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
    // What no worker took at once goes to the build's client, if it can
    // run it (DIST-001 rule 25).
    for (auto& [bid, b] : builds_) assignToClient(b, now);
}

bool Scheduler::clientCanRun(const Build& b, const Job& j) const {
    if (!b.offer || !j.description || !j.description->Influences) return false;
    const pb::ClientOffer& o = *b.offer;
    if (!o.Platform) return false;
    // An oci.run job: only if the client runs them, for its platform or
    // one it emulates (DOCKER-004, DOCKER-006).
    const bool step = str(j.description->Influences->Kind) == "oci.run";
    if (step && !o.OciRun) return false;
    bool emulates = false;
    for (std::size_t k = 0; step && k < o.EmulatedPlatforms.size(); ++k) emulates = emulates || str(o.EmulatedPlatforms[k]) == j.os + "/" + j.arch;
    if ((str(o.Platform->Os) != j.os || str(o.Platform->Arch) != j.arch) && !emulates) return false;
    if (!j.nix.empty() && j.nix != b.nix_identity) return false;
    // Each identity the scheduler chose of the toolchains it needs, which
    // the client's own toolchains have (rule 27).
    for (const auto& t : j.toolchains) {
        bool has = false;
        for (std::size_t k = 0; k < o.Toolchains.size() && !has; ++k) has = text(o.Toolchains[k]) == t;
        if (!has) return false;
    }
    // A cxx.tidy job's clang-tidy, which the client's own has (CXX-010 rule 12).
    if (!j.clang_tidy.empty()) {
        bool has = false;
        for (std::size_t k = 0; k < o.ClangTidies.size() && !has; ++k) has = text(o.ClangTidies[k]) == j.clang_tidy;
        if (!has) return false;
    }
    for (const auto& c : j.caps) {
        bool has = false;
        for (std::size_t k = 0; k < o.Caps.size() && !has; ++k) has = str(o.Caps[k]) == c;
        if (!has) return false;
    }
    return j.cpus <= b.offered_cpus && j.memory <= b.offered_memory;
}

bool Scheduler::freeWorkerFor(const Build& b, const Job& j) const {
    for (const auto& id : eligible(b, j)) {
        const WorkerState* w = placement_.Worker(id);
        if (w && w->free_cpus >= j.cpus && w->free_memory >= j.memory) return true;
    }
    return false;
}

// The build's ready jobs that no worker took, in the order they became
// ready, that fit in what the client offered less what it was assigned
// since (DIST-001 rules 25 and 26, contracts/scheduler.proto ClientOffer).
// A job that a free worker can run waits for it: one whose inputs aren't
// pushed yet, or that is held while a free worker could take it.
void Scheduler::assignToClient(Build& b, Clock::time_point now) {
    if (!b.offer || !b.connection || b.dropped) return;
    std::int64_t cpus = b.offer->FreeCpus, memory = static_cast<std::int64_t>(b.offer->FreeMemory);
    std::vector<Job*> ready;
    for (auto& [jid, j] : b.jobs) {
        if (j.on_client && !isFinal(j.state) && j.client_seq > b.offer->LastEventSeq) {
            cpus -= j.cpus;
            memory -= j.memory;
        }
        if (j.state == pb::JobState::READY) ready.push_back(&j);
    }
    if (cpus <= 0) return;
    std::stable_sort(ready.begin(), ready.end(), [](const Job* x, const Job* y) { return x->ready_since < y->ready_since; });
    pb::BuildEvent ev;
    ev.ClientAssign = make_ptr<pb::ClientAssign>();
    const std::uint64_t seq = b.next_seq;
    for (Job* j : ready) {
        // After a stop, only the jobs the failures spare (ENGINE-018 rule 11).
        if (halted(b, *j)) continue;
        if (j->cpus > cpus || j->memory > memory || !clientCanRun(b, *j)) continue;
        if (!j->client_only && !j->only_client_now && freeWorkerFor(b, *j)) continue;
        placement_.Forget(j->key);
        j->state = pb::JobState::STAGING;
        ++j->attempt;
        j->on_client = true;
        j->client_seq = seq;
        j->command_done = false;
        j->worker.clear();
        j->no_worker_since.reset();
        j->ready_time += now - j->ready_since;
        j->staging_since = now;
        cpus -= j->cpus;
        memory -= j->memory;
        auto a = make_ptr<pb::ClientAttempt>();
        a->JobId = j->id;
        a->Attempt = j->attempt;
        ev.ClientAssign->Attempts = gopp::append(std::move(ev.ClientAssign->Attempts), a);
        if (verbose_) log(std::format("build {} job {} staging on the client", hex(b.id), j->name));
    }
    if (ev.ClientAssign->Attempts.size() > 0) emit(b, std::move(ev));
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

std::vector<Scheduler::WorkerSummary> Scheduler::Workers() const {
    std::vector<WorkerSummary> out;
    for (const auto& [id, w] : workers_) {
        WorkerSummary s;
        s.id = id;
        s.token_id = w.token_id;
        if (w.reg.Platform) {
            s.os = str(w.reg.Platform->Os);
            s.arch = str(w.reg.Platform->Arch);
        }
        s.cpus = w.reg.LogicalCpus;
        s.state = w.connection == 0 ? WorkerSummary::State::disconnected
                  : w.draining      ? WorkerSummary::State::draining
                                    : WorkerSummary::State::connected;
        out.push_back(std::move(s));
    }
    // The jobs assigned to each, staging or running.
    for (const auto& [_, b] : builds_) {
        for (const auto& [__, j] : b.jobs) {
            if (j.on_client || j.worker.empty()) continue;
            if (j.state != pb::JobState::STAGING && j.state != pb::JobState::RUNNING) continue;
            for (auto& s : out) {
                if (s.id == j.worker) ++s.running;
            }
        }
    }
    return out;
}

std::vector<Scheduler::ClientSummary> Scheduler::Clients() const {
    std::map<std::string, ClientSummary> byToken;
    for (const auto& [_, b] : builds_) {
        if (b.dropped || b.connection == 0) continue;
        ClientSummary& c = byToken[b.opener.token_id];
        c.token_id = b.opener.token_id;
        c.role = b.opener.role;
        ++c.builds;
    }
    std::vector<ClientSummary> out;
    for (auto& [_, c] : byToken) out.push_back(std::move(c));
    return out;
}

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

std::optional<std::uint32_t> Scheduler::ClientAttemptOf(const std::string& build, std::uint64_t job) const {
    auto b = builds_.find(build);
    if (b == builds_.end()) return std::nullopt;
    auto j = b->second.jobs.find(job);
    if (j == b->second.jobs.end() || !j->second.on_client) return std::nullopt;
    return j->second.attempt;
}

std::optional<std::pair<std::string, std::uint32_t>> Scheduler::AttemptOf(const std::string& build, std::uint64_t job) const {
    auto b = builds_.find(build);
    if (b == builds_.end()) return std::nullopt;
    auto j = b->second.jobs.find(job);
    if (j == b->second.jobs.end() || j->second.worker.empty()) return std::nullopt;
    return std::pair(j->second.worker, j->second.attempt);
}

}  // namespace jolt::dist
