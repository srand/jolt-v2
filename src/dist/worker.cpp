#include "dist/worker.hpp"
#include "files/paths.hpp"

#include "builtin/builtin.hpp"
#include "cache/client.hpp"
#include "cache/local.hpp"
#include "cxx/primitives.hpp"
#include "dist/remote_store.hpp"
#include "dist/server.hpp"
#include "dist/stage.hpp"
#include "dist/wire.hpp"
#include "dist/worker_job.hpp"
#include "dsl/parser.hpp"
#include "engine/cpus.hpp"
#include "engine/execute.hpp"
#include "oci/oci.hpp"
#include "oci/run.hpp"
#include "sandbox/sandbox.hpp"
#include "sec/client.hpp"

#include "scheduler_grpc.pb.hpp"

#include <gopp/context.hpp>
#include <gopp/crypto/rand.hpp>
#include <gopp/fmt.hpp>
#include <gopp/grpc.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/proto.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>

namespace jolt::dist {

OutputBatcher::OutputBatcher(std::function<void(std::string, bool)> send, std::chrono::milliseconds every, std::size_t max)
    : send_(std::move(send)), every_(every), max_(max), stop_(gopp::make_chan<bool>()), wake_(gopp::make_chan<bool>(1)) {
    fiber_.Add(1);
    gopp::go([this] {
        for (bool done = false; !done;) {
            gopp::select(gopp::recv(stop_, [&](bool) { done = true; }), gopp::recv(wake_, [&](bool) { flushPending(); }),
                         gopp::recv(gopp::time::After(gopp::time::Duration(every_)), [&](gopp::time::Time) { flushPending(); }));
        }
        fiber_.Done();
    });
}

OutputBatcher::~OutputBatcher() { Stop(); }

void OutputBatcher::Write(std::string_view data, bool to_stderr) {
    if (data.empty()) return;
    bool wake = false;
    {
        std::lock_guard g(mu_);
        if (stopped_) return;
        if (!pending_.empty() && pending_.back().second == to_stderr) pending_.back().first.append(data);
        else pending_.emplace_back(std::string(data), to_stderr);
        size_ += data.size();
        written_ += data.size();
        wake = size_ >= max_;
    }
    if (wake) wake_.trySend(true);
}

std::size_t OutputBatcher::Written() {
    std::lock_guard g(mu_);
    return written_;
}

void OutputBatcher::flushPending() {
    std::lock_guard sg(sendMu_);
    std::vector<std::pair<std::string, bool>> take;
    {
        std::lock_guard g(mu_);
        if (stopped_) return;
        take.swap(pending_);
        size_ = 0;
    }
    for (auto& [data, err] : take) send_(std::move(data), err);
}

void OutputBatcher::Flush() { flushPending(); }

void OutputBatcher::Stop() {
    {
        std::lock_guard g(mu_);
        if (stopped_) return;
        stopped_ = true;
        pending_.clear();
    }
    stop_.close();
    fiber_.Wait();
    // A send in flight ends before this returns.
    std::lock_guard sg(sendMu_);
}

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
using gopp::chan;
using gopp::make_chan;
using gopp::make_ptr;
using gopp::ptr;
namespace grpc = gopp::grpc;
namespace codes = gopp::grpc::codes;
namespace context = gopp::context;

std::string NixToolchainMismatch(const std::string& job, const ident::Digest& wanted, const ident::Digest& environment,
                                 const std::vector<WorkerToolchain>& found) {
    std::string has;
    for (const auto& t : found) {
        has += std::format("{}{} {} ({}) of identity {}", has.empty() ? "" : ", ", t.kind, t.version, t.path, ident::Hex(t.identity));
    }
    return std::format("{}: its toolchain identity {} isn't the Nix toolchain of the Nix environment {}, {}", job, ident::Hex(wanted),
                       ident::Hex(environment), has.empty() ? std::string("which has no Nix toolchain") : "whose Nix toolchain is " + has);
}

std::vector<std::chrono::milliseconds> DefaultBackoff() {
    using namespace std::chrono_literals;
    return {1s, 4s, 10s, 15s, 20s, 25s, 35s, 40s};
}

namespace {

using WorkStream = grpc::BidiStreamingClient<pb::WorkerEvent, pb::WorkerCommand>;

gopp::slice<gopp::byte> bytes(std::string_view s) {
    gopp::slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}
gopp::slice<gopp::byte> bytes(const Digest& d) { return bytes(std::string_view(reinterpret_cast<const char*>(d.data()), d.size())); }
std::string text(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }
template <class T>
std::string str(const T& s) {
    return std::string(s.view());
}

// How long a worker that deregistered waits for the scheduler to end the
// call, which confirms that Deregister arrived (DIST-002).
constexpr std::chrono::milliseconds DeregisterWait{5000};

std::uint64_t millis(std::chrono::steady_clock::duration d) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(d).count());
}

// MemTotal and MemAvailable of /proc/meminfo, in bytes.
std::pair<std::uint64_t, std::uint64_t> memory() {
    auto [data, err] = os::ReadFile("/proc/meminfo");
    std::istringstream f(std::string(gopp::asStringView(data)));
    std::string key, unit;
    std::uint64_t v = 0, total = 0, avail = 0;
    while (f >> key >> v >> unit) {
        if (key == "MemTotal:") total = v * 1024;
        if (key == "MemAvailable:") avail = v * 1024;
    }
    return {total, avail};
}

std::string archName() {
#if defined(__x86_64__) || defined(_M_X64)
    return "amd64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#else
    return "unknown";
#endif
}

std::string osName() {
#if defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "macos";
#else
    return "windows";
#endif
}

// The host programs of Jolt's builtin rules (DSL-015, CMAKE-001,
// MESON-001), by name.
const dsl::HostDef* BuiltinHost(const std::string& name) {
    static const std::map<std::string, dsl::HostDef> hosts = [] {
        std::map<std::string, dsl::HostDef> out;
        for (const auto& [file, text] : builtin::RuleFiles()) {
            dsl::ParseResult pr = dsl::Parse(dsl::SourceFile{file, text, dsl::FileKind::rules});
            if (pr.error) continue;
            auto rf = dsl::CollectRules(std::make_shared<const dsl::File>(std::move(*pr.file)));
            if (auto* r = std::get_if<dsl::RuleFile>(&rf)) {
                for (auto& h : r->hosts) out.emplace(h.name, std::move(h));
            }
        }
        return out;
    }();
    auto it = hosts.find(name);
    return it != hosts.end() ? &it->second : nullptr;
}

std::string keyOf(const pb::AttemptId& a) { return std::format("{}:{}:{}", text(a.BuildId), a.JobId, a.Attempt); }

std::string randomSuffix() {
    std::uint32_t v = 0;
    gopp::rand::Read(std::span<gopp::byte>(reinterpret_cast<gopp::byte*>(&v), sizeof v));
    return std::format("{:08x}", v);
}

// An attempt the worker has: staging, running, or finished with a result
// it hasn't been able to report yet.
struct Attempt {
    ptr<pb::AttemptId> id;
    std::shared_ptr<sandbox::Cancel> cancel = std::make_shared<sandbox::Cancel>();
    bool finished = false;  // its fiber is done
    bool stopped = false;   // cancelled: it publishes and reports nothing more
    std::optional<pb::WorkerEvent> unsent;  // its result, while the scheduler is unreachable
};

enum class Outcome { reconnect, fatal, done };

class Worker {
public:
    Worker(const WorkerOptions& o, gopp::io::Writer& log, chan<bool> stops) : o_(o), log_(log), stops_(std::move(stops)) {
        toolchains_ = o.toolchains;
        if (o_.backoff.empty()) o_.backoff = DefaultBackoff();
        if (!o_.identify) {
            std::string dir = o_.cache_dir, path = o_.path;
            o_.identify = [dir, path](const WorkerToolchain& t) { return IdentifyToolchain(ConfiguredToolchain{t.kind, t.path}, dir, path); };
        }
    }

    int Run();

private:
    WorkerOptions o_;
    gopp::io::Writer& log_;
    chan<bool> stops_;

    std::unique_ptr<cache::LocalCache> local_;
    std::unique_ptr<cache::Client> cache_;
    std::unique_ptr<DirStore> objects_;
    std::unique_ptr<Stager> stager_;
    std::unique_ptr<engine::CpuSlots> cpus_;
    // What it offers jobs with capabilities, and their names, which it
    // registers with (SANDBOX-005, SANDBOX-006, SANDBOX-007, DIST-002).
    std::shared_ptr<const engine::Machine> machine_;
    // Checked with each heartbeat and before each registration, from the
    // fiber of Run only; caps_ follows it, under mu_ (DIST-002).
    std::unique_ptr<engine::CapsWatch> capsWatch_;
    std::string capsError_;  // the last error of a check, said once
    ptr<grpc::ClientConn> cc_;

    gopp::sync::Mutex mu_;  // what follows
    std::vector<WorkerToolchain> toolchains_;
    std::vector<std::string> caps_;
    std::map<std::string, Attempt> attempts_;
    std::set<Digest> held_, reported_;
    // DIST-005: the roots of the store paths it keeps, the Nix environments
    // it was sent, by identity, the store paths last reported, and the Nix
    // toolchains found in environments, by environment and version.
    std::unique_ptr<NixRoots> roots_;
    std::unique_ptr<NixPathSource> nixPaths_;  // the shared cache's store paths
    std::map<Digest, std::shared_ptr<const ident::NixEnvironment>> envs_;
    // Derivations and input sources sent before the Assign that carries
    // their environment, by its identity (WorkerCommand.nix_derivations).
    std::map<std::string, pb::NixDerivations> nixBatches_;
    std::set<std::string> reportedPaths_;
    std::map<std::pair<Digest, std::string>, std::vector<WorkerToolchain>> nixToolchains_;
    bool draining_ = false;
    int stopRequests_ = 0;

    gopp::sync::Mutex sendMu_;
    ptr<WorkStream> stream_;  // while connected

    chan<bool> jobDone_ = make_chan<bool>(1024);
    gopp::sync::WaitGroup jobs_;

    void say(const std::string& line) { gopp::fmt::Println(log_, "{}", line); }

    // Sends on the current connection; false if there is none or it failed.
    bool send(const pb::WorkerEvent& e) {
        std::lock_guard g(sendMu_);
        if (!stream_) return false;
        if (auto err = stream_->Send(e)) {
            stream_ = nullptr;
            return false;
        }
        return true;
    }

    // The registration, of at most MaxMessageBytes (DIST-004). What it
    // holds or roots beyond that isn't in it, and complete is false: the
    // heartbeats that follow report it.
    pb::WorkerEvent registration(bool* complete = nullptr);
    // The heartbeat, in as many messages as it needs (DIST-004).
    std::vector<pb::WorkerEvent> heartbeat();
    void sendHeartbeat() {
        for (const auto& e : heartbeat()) send(e);
    }
    void heldChanged() { sendHeartbeat(); }
    // Whether the capabilities it offers changed since it last looked
    // (DIST-002); caps_ then holds the new list.
    bool capsChanged();
    std::size_t running();

    Outcome connect(int& code);
    bool registered_ = false;  // the last connect registered
    // A first or second request to stop. Whether the worker is done.
    bool onStop(int& code);
    void onCommand(const pb::WorkerCommand& c);

    // An attempt's fiber.
    void runAttempt(ptr<pb::Assign> a, std::string key);
    // The Nix toolchains of an environment: the C++ drivers g++ and clang++
    // on the environment's PATH that lie in the Nix store, identified with
    // its variables (CXX-005, DIST-005).
    std::vector<WorkerToolchain> nixToolchains(const Description& d, const ident::NixEnvironment& env);
    // Reports an attempt's final event, now or once reconnected; nothing if
    // it was stopped.
    void finish(const std::string& key, std::optional<pb::WorkerEvent> e);
    // A non-final event of a live attempt.
    void report(const std::string& key, const pb::WorkerEvent& e) {
        {
            std::lock_guard g(mu_);
            auto it = attempts_.find(key);
            if (it == attempts_.end() || it->second.stopped) return;
        }
        send(e);
    }
    bool stopped(const std::string& key) {
        std::lock_guard g(mu_);
        auto it = attempts_.find(key);
        return it == attempts_.end() || it->second.stopped;
    }
};

pb::WorkerEvent Worker::registration(bool* complete) {
    pb::WorkerEvent e;
    auto& r = e.Register = make_ptr<pb::RegisterWorker>();
    r->WorkerId = o_.id;
    r->Platform = make_ptr<pb::Platform>();
    r->Platform->Os = osName();
    r->Platform->Arch = archName();
    r->LogicalCpus = static_cast<gopp::uint32>(engine::LogicalCpus());
    auto [total, avail] = memory();
    r->TotalMemory = total;
    // The machine's recorded CPU limit, if it isn't this worker's own
    // (ENGINE-005).
    int limit = cpus_ ? cpus_->Limit() : o_.cpus.value_or(0);
    r->CpuLimit = static_cast<gopp::uint32>(cpus_ && limit != cpus_->Configured() ? limit : o_.cpus.value_or(0));
    r->MemoryThreshold = o_.memory_threshold.value_or(total / 10);
    r->FingerprintFormatVersion = static_cast<gopp::uint32>(ident::FormatVersion);
    r->JoltVersion = o_.version;
    r->HasNix = o_.has_nix && roots_ != nullptr;
    // Whether it runs Dockerfile RUN steps, and the platforms it emulates
    // (DOCKER-004 rules 4 and 11).
    {
        const engine::Machine& m = o_.machine;
        const unsigned uid = static_cast<unsigned>(os::Getuid());
        r->OciRun = !oci::CheckRunSupport(m.path ? *m.path : os::Getenv("PATH").str(), m.subuid_file, m.subgid_file, oci::UserName(uid), uid).missing;
        for (const auto& p : oci::EmulatedPlatforms(m.binfmt_dir)) r->EmulatedPlatforms = gopp::append(std::move(r->EmulatedPlatforms), gopp::string(p));
    }
    std::vector<std::string> paths = roots_ ? roots_->Names() : std::vector<std::string>{};
    std::lock_guard g(mu_);
    // The names of the capabilities it offers, never a secret's value
    // (DIST-002, SANDBOX-007).
    for (const auto& c : caps_) r->Caps = gopp::append(std::move(r->Caps), gopp::string(c));
    for (const auto& t : toolchains_) {
        auto ot = make_ptr<pb::OfferedToolchain>();
        ot->Kind = t.kind;
        ot->Version = t.version;
        ot->Path = t.path;
        ot->Identity = bytes(t.identity);
        // A C/C++ toolchain's target, rustc's host triple, nothing for go
        // and python (DIST-002, RUST-001 rule 8).
        ot->Triple = t.rust ? t.rust->host : t.go || t.zig || t.python || t.perl || t.java || t.dotnet || t.node ? std::string() : t.spec.target;
        // A gcc or clang toolchain's clang-tidy (CXX-010 rule 12).
        if (t.clang_tidy) ot->ClangTidy = bytes(t.clang_tidy->identity);
        r->Toolchains = gopp::append(std::move(r->Toolchains), ot);
    }
    for (const auto& [key, a] : attempts_) {
        if (!a.stopped && (!a.finished || a.unsent)) r->InFlight = gopp::append(std::move(r->InFlight), a.id);
    }
    // The held digests and rooted store paths while the message stays
    // below the limit (with the WorkerEvent's tag and length); the rest
    // goes in heartbeats.
    std::size_t size = static_cast<std::size_t>(gopp::proto::Size(*r));
    bool all = true;
    reported_.clear();
    for (const auto& d : held_) {
        std::size_t n = FieldSize(d.size());
        if (FieldSize(size + n) > MaxMessageBytes) {
            all = false;
            break;
        }
        r->Held = gopp::append(std::move(r->Held), bytes(d));
        reported_.insert(d);
        size += n;
    }
    reportedPaths_.clear();
    for (const auto& p : paths) {
        std::size_t n = FieldSize(p.size());
        if (!all || FieldSize(size + n) > MaxMessageBytes) {
            all = false;
            break;
        }
        r->StorePaths = gopp::append(std::move(r->StorePaths), gopp::string(p));
        reportedPaths_.insert(p);
        size += n;
    }
    if (complete) *complete = all;
    return e;
}

std::vector<pb::WorkerEvent> Worker::heartbeat() {
    auto h = make_ptr<pb::Heartbeat>();
    auto [total, avail] = memory();
    std::uint64_t threshold = o_.memory_threshold.value_or(total / 10);
    h->FreeMemory = avail > threshold ? avail - threshold : 0;
    std::vector<std::string> names = roots_ ? roots_->Names() : std::vector<std::string>{};
    std::set<std::string> paths(names.begin(), names.end());
    std::lock_guard g(mu_);
    // The store paths it roots now and no longer roots (DIST-005).
    for (const auto& p : paths) {
        if (!reportedPaths_.contains(p)) h->StorePathsAdded = gopp::append(std::move(h->StorePathsAdded), gopp::string(p));
    }
    for (const auto& p : reportedPaths_) {
        if (!paths.contains(p)) h->StorePathsRemoved = gopp::append(std::move(h->StorePathsRemoved), gopp::string(p));
    }
    reportedPaths_ = std::move(paths);
    std::size_t busy = 0;
    for (const auto& [_, a] : attempts_) busy += a.finished ? 0 : 1;
    int limit = cpus_ ? cpus_->Limit() : o_.cpus.value_or(engine::LogicalCpus());
    h->FreeCpus = static_cast<gopp::uint32>(limit > static_cast<int>(busy) ? limit - static_cast<int>(busy) : 0);
    for (const auto& d : held_) {
        if (!reported_.contains(d)) h->Added = gopp::append(std::move(h->Added), bytes(d));
    }
    for (const auto& d : reported_) {
        if (!held_.contains(d)) h->Removed = gopp::append(std::move(h->Removed), bytes(d));
    }
    reported_ = held_;
    return SplitHeartbeat(*h);
}

bool Worker::capsChanged() {
    std::string error;
    bool changed = capsWatch_->Check(&error);
    if (!error.empty()) {
        // It keeps offering what it offered; a job that needs a refused
        // secret fails with the same error (SANDBOX-007).
        if (error != capsError_) say(std::format("worker {} keeps its capabilities: {}", o_.id, error));
        capsError_ = error;
        return false;
    }
    capsError_.clear();
    if (!changed) return false;
    std::lock_guard g(mu_);
    caps_ = capsWatch_->Caps();
    return true;
}

std::size_t Worker::running() {
    std::lock_guard g(mu_);
    std::size_t n = 0;
    for (const auto& [_, a] : attempts_) n += a.finished ? 0 : 1;
    return n;
}

void Worker::finish(const std::string& key, std::optional<pb::WorkerEvent> e) {
    bool deliver = false;
    {
        std::lock_guard g(mu_);
        auto it = attempts_.find(key);
        if (it == attempts_.end()) return;
        it->second.finished = true;
        if (it->second.stopped || !e) {
            attempts_.erase(it);
        } else {
            it->second.unsent = e;
            deliver = true;
        }
    }
    if (deliver && send(*e)) {
        std::lock_guard g(mu_);
        attempts_.erase(key);
    }
}

void Worker::onCommand(const pb::WorkerCommand& c) {
    if (c.NixDerivations && c.NixDerivations->Batch) {
        // Kept for the Assign that follows them (DIST-005).
        std::lock_guard g(mu_);
        auto& kept = nixBatches_[text(c.NixDerivations->Environment)];
        for (std::size_t k = 0; k < c.NixDerivations->Batch->Derivations.size(); ++k) {
            kept.Derivations = gopp::append(std::move(kept.Derivations), c.NixDerivations->Batch->Derivations[k]);
        }
        for (std::size_t k = 0; k < c.NixDerivations->Batch->Sources.size(); ++k) {
            kept.Sources = gopp::append(std::move(kept.Sources), c.NixDerivations->Batch->Sources[k]);
        }
        return;
    }
    if (c.Assign && c.Assign->Attempt) {
        // The environment it carries gets the derivations and input sources
        // sent before it.
        if (c.Assign->NixEnvironment) {
            std::lock_guard g(mu_);
            auto it = nixBatches_.find(text(c.Assign->NixEnvironment->Identity));
            if (it != nixBatches_.end()) {
                AddNixDerivations(*c.Assign->NixEnvironment, it->second);
                nixBatches_.erase(it);
            }
        }
        // Known before any attempt's fiber runs: the scheduler sends the
        // environment once, with the first of the worker's jobs that needs
        // it (DIST-005), and the attempts assigned right after that one may
        // run first. One that isn't valid fails its attempt in runAttempt.
        if (c.Assign->NixEnvironment) {
            auto parsed = FromWire(*c.Assign->NixEnvironment);
            if (auto* e = std::get_if<ident::NixEnvironment>(&parsed)) {
                auto env = std::make_shared<const ident::NixEnvironment>(std::move(*e));
                std::lock_guard g(mu_);
                envs_[env->identity] = std::move(env);
            }
        }
        std::string key = keyOf(*c.Assign->Attempt);
        bool refuse = false;
        {
            std::lock_guard g(mu_);
            if (attempts_.contains(key)) return;
            refuse = draining_;
            Attempt a;
            a.id = c.Assign->Attempt;
            attempts_.emplace(key, std::move(a));
        }
        if (refuse) {
            pb::WorkerEvent r;
            r.Returned = make_ptr<pb::AttemptReturned>();
            r.Returned->Attempt = c.Assign->Attempt;
            r.Returned->Cause = std::format("worker {} is draining and takes no new jobs", o_.id);
            finish(key, r);
            return;
        }
        jobs_.Add(1);
        auto assign = c.Assign;
        gopp::go([this, assign, key] {
            runAttempt(assign, key);
            // A wake-up, before Done: once Done lets jobs_.Wait return, the
            // worker may be gone, and this fiber mustn't touch it again.
            // Without waiting, as every receiver checks what is left anyway.
            jobDone_.trySend(true);
            jobs_.Done();
        });
        return;
    }
    if (c.Cancel && c.Cancel->Attempt) {
        std::shared_ptr<sandbox::Cancel> cancel;
        {
            std::lock_guard g(mu_);
            auto it = attempts_.find(keyOf(*c.Cancel->Attempt));
            if (it == attempts_.end()) return;
            it->second.stopped = true;
            it->second.unsent.reset();
            cancel = it->second.cancel;
        }
        cancel->Stop();
    }
}

bool Worker::onStop(int& code) {
    int n = 0;
    {
        std::lock_guard g(mu_);
        n = ++stopRequests_;
        draining_ = true;
    }
    if (n == 1) {
        say(std::format("stopping: worker {} takes no new jobs and lets {} running jobs finish", o_.id, running()));
        pb::WorkerEvent d;
        d.Draining = make_ptr<pb::Draining>();
        send(d);
        return false;
    }
    // A second request: stop the running jobs at once; they publish
    // nothing and return to ready (CACHE-INV-002).
    say(std::format("stopping at once: worker {} stops its {} running jobs", o_.id, running()));
    std::vector<std::pair<ptr<pb::AttemptId>, std::shared_ptr<sandbox::Cancel>>> live;
    {
        std::lock_guard g(mu_);
        for (auto& [_, a] : attempts_) {
            if (a.finished || a.stopped) continue;
            a.stopped = true;
            live.emplace_back(a.id, a.cancel);
        }
    }
    for (const auto& [id, cancel] : live) {
        cancel->Stop();
        pb::WorkerEvent r;
        r.Returned = make_ptr<pb::AttemptReturned>();
        r.Returned->Attempt = id;
        r.Returned->Cause = std::format("worker {} was stopped a second time", o_.id);
        send(r);
    }
    jobs_.Wait();
    code = 1;
    return true;
}

Outcome Worker::connect(int& code) {
    auto [ctx, cancel] = context::WithCancel(context::Background());
    auto [stream, err] = pb::NewWorkersClient(cc_)->Work(ctx);
    if (err) {
        cancel();
        say(std::format("the scheduler {} can't be reached: {}", o_.scheduler, err.Error().str()));
        return Outcome::reconnect;
    }
    // Capabilities that changed while it was away are in this registration
    // (DIST-002).
    capsChanged();
    bool registeredAll = true;
    if (auto e = stream->Send(registration(&registeredAll))) {
        cancel();
        say(std::format("the scheduler {} can't be reached: {}", o_.scheduler, e.Error().str()));
        return Outcome::reconnect;
    }
    auto [first, rerr] = stream->Recv();
    if (rerr || !first || !first->Registered) {
        cancel();
        auto s = grpc::status::Convert(rerr);
        auto c = rerr ? s->Code() : codes::Internal;
        std::string msg = rerr ? std::string(s->Message().view()) : std::string("no registration answer");
        if (c == codes::FailedPrecondition || c == codes::Unimplemented || c == codes::Unauthenticated || c == codes::PermissionDenied) {
            // Refused: another fingerprint format version or protocol, or
            // its token (DIST-002, SEC-001).
            if (c == codes::Unimplemented) {
                msg = std::format("it speaks another version of contracts/scheduler.proto than this worker's Jolt {}", o_.version);
            }
            say(std::format("jolt worker: the scheduler {} refused worker {}: {}", o_.scheduler, o_.id, msg));
            code = 1;
            return Outcome::fatal;
        }
        say(std::format("the scheduler {} can't be reached: {}", o_.scheduler, msg));
        return Outcome::reconnect;
    }
    registered_ = true;
    {
        // The scheduler sends environments again after a registration.
        std::lock_guard g(mu_);
        nixBatches_.clear();
    }
    std::uint32_t interval = first->Registered->HeartbeatIntervalMs;
    if (interval == 0) interval = 10000;
    say(std::format("worker {} registered with the scheduler {}", o_.id, o_.scheduler));
    // Which attempts it still has are current; the others are dropped.
    std::set<std::string> current;
    for (const auto& a : first->Registered->Current) {
        if (a) current.insert(keyOf(*a));
    }
    std::vector<std::pair<std::string, pb::WorkerEvent>> pending;
    std::vector<std::shared_ptr<sandbox::Cancel>> drop;
    {
        std::lock_guard g(mu_);
        for (auto it = attempts_.begin(); it != attempts_.end();) {
            Attempt& a = it->second;
            if (!current.contains(it->first) && !a.stopped) {
                a.stopped = true;
                drop.push_back(a.cancel);
            }
            if (a.stopped && a.finished) {
                it = attempts_.erase(it);
                continue;
            }
            if (a.unsent && !a.stopped) pending.emplace_back(it->first, *a.unsent);
            ++it;
        }
    }
    for (auto& c : drop) c->Stop();
    {
        std::lock_guard g(sendMu_);
        stream_ = stream;
    }
    if (!registeredAll) sendHeartbeat();  // what didn't fit in the registration
    bool drainingNow = false;
    {
        std::lock_guard g(mu_);
        drainingNow = draining_;
    }
    if (drainingNow) {
        pb::WorkerEvent d;
        d.Draining = make_ptr<pb::Draining>();
        send(d);
    }
    for (const auto& [key, e] : pending) {
        if (send(e)) {
            std::lock_guard g(mu_);
            attempts_.erase(key);
        }
    }

    auto cmds = make_chan<ptr<pb::WorkerCommand>>(64);
    auto ended = make_chan<gopp::error>(1);
    gopp::go([stream, cmds, ended] {
        for (;;) {
            auto [c, e] = stream->Recv();
            if (e) {
                ended.send(e);
                return;
            }
            cmds.send(c);
        }
    });
    auto ticker = gopp::time::NewTicker(gopp::time::Duration(std::chrono::milliseconds(interval)));
    Outcome out = Outcome::reconnect;
    bool over = false;
    bool deregistered = false;  // Deregister was sent and the sending side closed
    auto finishIfDrained = [&] {
        bool d = false;
        {
            std::lock_guard g(mu_);
            d = draining_ && stopRequests_ == 1;
        }
        if (!d || running() > 0) return;
        // Every running job has finished and uploaded: deregister and exit.
        {
            std::lock_guard g(mu_);
            for (const auto& [_, a] : attempts_) {
                if (a.unsent) return;  // a result not reported yet
            }
        }
        pb::WorkerEvent e;
        e.Deregister = make_ptr<pb::Deregister>();
        bool sent = send(e);
        {
            std::lock_guard g(sendMu_);
            if (stream_) stream_->CloseSend();
            stream_ = nullptr;
        }
        deregistered = sent;
        if (!sent) {
            say(std::format("worker {} stopped without deregistering: the connection to the scheduler {} was lost", o_.id, o_.scheduler));
        }
        code = 0;
        out = Outcome::done;
        over = true;
    };
    finishIfDrained();
    while (!over) {
        gopp::select(gopp::recv(cmds, [&](ptr<pb::WorkerCommand> c) {
                         if (c) onCommand(*c);
                     }),
                     gopp::recv(ended, [&](gopp::error e) {
                         auto s = grpc::status::Convert(e);
                         if (s->Code() == codes::FailedPrecondition) {
                             // Another call registered this worker id (DIST-004): don't retry.
                             say(std::format("jolt worker: the scheduler {} ended the call: {}", o_.scheduler, str(s->Message())));
                             code = 1;
                             out = Outcome::fatal;
                         } else {
                             say(std::format("lost the connection to the scheduler {}: {}", o_.scheduler, str(s->Message())));
                         }
                         over = true;
                     }),
                     gopp::recv(stops_, [&](bool) {
                         if (onStop(code)) {
                             out = Outcome::done;
                             over = true;
                         } else {
                             finishIfDrained();
                         }
                     }),
                     gopp::recv(jobDone_, [&](bool) { finishIfDrained(); }),
                     gopp::recv(ticker->C, [&](gopp::time::Time) {
                         // When its capabilities changed, it registers again
                         // with the new list; the jobs it runs are kept, as
                         // the scheduler keeps them on the same call
                         // (DIST-002).
                         if (capsChanged()) {
                             std::string list;
                             {
                                 std::lock_guard g(mu_);
                                 for (const auto& c : caps_) list += (list.empty() ? "" : ", ") + c;
                             }
                             say(std::format("the capabilities of worker {} changed to {}: registering again", o_.id, list.empty() ? "none" : list));
                             send(registration());
                         }
                         sendHeartbeat();  // also what didn't fit in a registration
                     }));
    }
    ticker->Stop();
    {
        std::lock_guard g(sendMu_);
        stream_ = nullptr;
    }
    if (deregistered) {
        // Send only hands Deregister to the connection: canceling the call
        // now would reset the stream and could drop it unsent. The
        // scheduler ends the call once it has taken Deregister in, so wait
        // for that end, for at most DeregisterWait (DIST-002).
        auto timer = gopp::time::After(gopp::time::Duration(DeregisterWait));
        std::optional<gopp::error> end;
        bool waiting = true;
        while (waiting) {
            gopp::select(gopp::recv(cmds, [](ptr<pb::WorkerCommand>) {}),  // draining: nothing more to do
                         gopp::recv(ended, [&](gopp::error e) {
                             end = e;
                             waiting = false;
                         }),
                         gopp::recv(timer, [&](gopp::time::Time) { waiting = false; }));
        }
        if (!end) {
            say(std::format("worker {} deregistered, but the scheduler {} didn't end the call within {} s", o_.id, o_.scheduler,
                            std::chrono::duration_cast<std::chrono::seconds>(DeregisterWait).count()));
        } else if (*end != gopp::io::EOF_) {
            say(std::format("worker {} deregistered; the scheduler {} ended the call: {}", o_.id, o_.scheduler,
                            str(grpc::status::Convert(*end)->Message())));
        } else {
            say(std::format("worker {} deregistered", o_.id));
        }
    }
    cancel();
    return out;
}

void Worker::runAttempt(ptr<pb::Assign> a, std::string key) {
    const auto staging = std::chrono::steady_clock::now();
    ptr<pb::AttemptId> id = a->Attempt;
    auto returned = [&](std::string cause) {
        pb::WorkerEvent r;
        r.Returned = make_ptr<pb::AttemptReturned>();
        r.Returned->Attempt = id;
        r.Returned->Cause = cause;
        finish(key, r);
    };
    auto failed = [&](std::string error, gopp::slice<ptr<pb::InfluenceDiff>> mismatch = {}) {
        pb::WorkerEvent r;
        r.Result = make_ptr<pb::AttemptResult>();
        r.Result->Attempt = id;
        r.Result->State = pb::JobState::FAILED;
        r.Result->Error = error;
        r.Result->Mismatch = mismatch;
        r.Result->StagingMs = millis(std::chrono::steady_clock::now() - staging);
        finish(key, r);
    };
    if (!a->Description) return failed("the assignment has no job description");
    auto parsed = FromWire(*a->Description);
    if (auto* e = std::get_if<std::string>(&parsed)) return failed(*e);
    const Description d = std::get<Description>(std::move(parsed));
    auto build = cache::BuildIdFromBytes(text(id->BuildId));
    if (!build) return failed(std::format("{}: the build id isn't 16 bytes", d.name));

    // ---- the build's Nix environment (DIST-005): prepared once, when the
    // first job that needs it comes, and not again while its store paths
    // stay rooted; a store path it can't realise hands the job back.
    std::shared_ptr<const ident::NixEnvironment> env;
    std::optional<NixRoots::Realised> realised;
    struct ReleaseEnv {
        NixRoots* roots = nullptr;
        std::shared_ptr<const ident::NixEnvironment> env;
        ~ReleaseEnv() {
            if (roots && env) roots->Release(*env);
        }
    } releaseEnv;
    if (d.nix_environment) {
        auto unavailable = [&](const std::string& path, const std::string& error) {
            pb::WorkerEvent u;
            u.EnvironmentUnavailable = make_ptr<pb::EnvironmentUnavailable>();
            u.EnvironmentUnavailable->Attempt = id;
            u.EnvironmentUnavailable->Environment = a->Description->NixEnvironment;
            u.EnvironmentUnavailable->StorePath = path;
            u.EnvironmentUnavailable->Error = error;
            finish(key, u);
        };
        if (!roots_) {
            say(std::format("worker {} can't prepare the Nix environment {}: it has no Nix", o_.id, ident::Hex(*d.nix_environment)));
            return unavailable("", std::format("worker {} has no Nix", o_.id));
        }
        // A valid environment it carries was recorded when it was assigned.
        if (a->NixEnvironment) {
            auto parsed = FromWire(*a->NixEnvironment);
            if (auto* e = std::get_if<std::string>(&parsed)) return failed(std::format("{}: its Nix environment: {}", d.name, *e));
        }
        {
            std::lock_guard g(mu_);
            if (auto it = envs_.find(*d.nix_environment); it != envs_.end()) env = it->second;
        }
        if (!env) return returned(std::format("worker {} wasn't sent the Nix environment {}", o_.id, ident::Hex(*d.nix_environment)));
        roots_->Acquire(*env);
        releaseEnv.roots = roots_.get();
        releaseEnv.env = env;
        if (!roots_->Holds(*env)) {
            auto p = roots_->Prepare(*env, nixPaths_.get());
            if (auto* f = std::get_if<NixStore::Failure>(&p)) {
                say(std::format("worker {} can't prepare the Nix environment {}: {}{}", o_.id, ident::Hex(env->identity),
                                f->store_path.empty() ? std::string() : "/nix/store/" + f->store_path + ": ", f->error));
                return unavailable(f->store_path, f->error);
            }
            realised = std::get<NixRoots::Realised>(p);
            if (realised->rooted) {
                std::string more;
                if (realised->imported > 0) more += std::format(", imported {} from the shared cache", realised->imported);
                if (realised->built > 0) more += std::format(", built {} from their derivations", realised->built);
                say(std::format("worker {} prepared the Nix environment {}: realised {} store paths ({} bytes) of {}{}", o_.id,
                                ident::Hex(env->identity), realised->objects, realised->bytes, env->closure.size(), more));
            }
            heldChanged();
        }
        if (stopped(key)) return finish(key, std::nullopt);
    }

    // The toolchains whose identities the job needs. A job whose
    // description says its toolchain is the environment's Nix toolchain
    // gets it from the environment, never from the worker's own toolchains
    // (CXX-005, DIST-005). Each identity the description lists
    // (JobDescription.toolchains), C/C++, go, rust or python, is one of the
    // installed toolchains the worker reported, still the same (DIST-001,
    // DIST-002): the configuration's C/C++ toolchain, its go, rust and
    // python toolchains (PYTHON-001), and a further C/C++ toolchain, the host configuration's,
    // which links a cross-compiling rust job's build scripts (RUST-001 rule
    // 8), listed in no particular order (CxxToolchainRoles). A job that
    // uses no toolchain, such as a download (DOWNLOAD-001), or the
    // toolchains inside its image (SANDBOX-008), lists none.
    std::optional<WorkerToolchain> tc, hostTc, goTc, rustTc, zigTc, pyTc, perlTc, javaTc, dotnetTc, nodeTc;
    std::vector<WorkerToolchain> cxxTcs;
    if (d.nix_toolchain && !d.execution.task_toolchain) {
        if (!env) return failed(std::format("{}: its toolchain is a Nix toolchain, but it names no Nix environment", d.name));
        auto found = nixToolchains(d, *env);
        for (const auto& t : found) {
            if (t.identity == d.influences.toolchain) tc = t;
        }
        if (!tc) return failed(NixToolchainMismatch(d.name, d.influences.toolchain, env->identity, found));
    }
    for (const auto& wanted : d.toolchains) {
        if (d.root) break;  // in an image, the image's (SANDBOX-008)
        WorkerToolchain reported;
        bool found = false;
        {
            std::lock_guard g(mu_);
            for (const auto& t : toolchains_) {
                if (t.identity == wanted) {
                    reported = t;
                    found = true;
                }
            }
        }
        if (!found) return returned(std::format("worker {} has no toolchain of identity {}", o_.id, ident::Hex(wanted)));
        auto now = o_.identify(reported);
        if (auto* e = std::get_if<std::string>(&now)) return returned(std::format("the toolchain {}: {}", reported.path, *e));
        const WorkerToolchain& t = std::get<WorkerToolchain>(now);
        // A cxx.tidy job's clang-tidy too, as its toolchain's (CXX-010 rule
        // 12, DIST-002 rule 8).
        if (t.identity != reported.identity || (d.clang_tidy && t.clang_tidy != reported.clang_tidy)) {
            {
                std::lock_guard g(mu_);
                for (auto& x : toolchains_) {
                    if (x.path == reported.path && x.kind == reported.kind) x = t;
                }
            }
            if (t.identity != reported.identity) say(std::format("toolchain {} {} {} changed identity: registering again", t.kind, t.version, t.path));
            else say(std::format("the clang-tidy of toolchain {} {} {} changed identity: registering again", t.kind, t.version, t.path));
            bool all = true;
            if (send(registration(&all)) && !all) sendHeartbeat();
            if (t.identity != reported.identity) return returned(std::format("the toolchain {} {} ({}) of worker {} changed", t.kind, t.version, t.path, o_.id));
            return returned(std::format("the clang-tidy of the toolchain {} {} ({}) of worker {} changed", t.kind, t.version, t.path, o_.id));
        }
        if (t.go) goTc = t;
        else if (t.rust) rustTc = t;
        else if (t.zig) zigTc = t;
        else if (t.python) pyTc = t;
        else if (t.perl) perlTc = t;  // PERL-001
        else if (t.java) javaTc = t;  // JAVA-001
        else if (t.dotnet) dotnetTc = t;  // DOTNET-001
        else if (t.node) nodeTc = t;      // NODE-001
        else cxxTcs.push_back(t);
    }
    {
        std::vector<Digest> ids;
        for (const auto& t : cxxTcs) ids.push_back(t.identity);
        const CxxRoles roles = CxxToolchainRoles(d, ids, rustTc ? std::optional<Digest>(rustTc->identity) : std::nullopt,
                                                 !tc && !d.execution.task_toolchain);
        if (roles.config) tc = cxxTcs[*roles.config];
        if (roles.host) hostTc = cxxTcs[*roles.host];
    }
    // A cxx.tidy job's clang-tidy, of the identity the scheduler chose
    // (JobDescription.clang_tidy), is its toolchain's here (CXX-010 rule 12).
    std::optional<WorkerToolchain::ClangTidy> tidy;
    if (d.clang_tidy && !d.root) {
        if (!tc || !tc->clang_tidy || tc->clang_tidy->identity != *d.clang_tidy) {
            return returned(std::format("worker {} has no clang-tidy of identity {} with the job's toolchain", o_.id, ident::Hex(*d.clang_tidy)));
        }
        tidy = tc->clang_tidy;
    }

    // A go, rust or python job whose configuration's C/C++ toolchain the
    // worker isn't asked for: its configuration names none of the
    // worker's, and the job links with none (GO-001, RUST-001, PYTHON-001).
    std::string kind = tc ? tc->kind : std::string();
    // A toolchain from a task: its kind, gcc, clang or msvc (DSL-016 rule
    // 12).
    if (!tc && d.execution.task_toolchain) kind = d.execution.task_toolchain->kind;
    if (!tc && !d.execution.task_toolchain && !d.nix_toolchain && (goTc || rustTc || zigTc || pyTc || perlTc || javaTc || dotnetTc || nodeTc)) {
        kind = goTc ? "go" : rustTc ? "rust" : zigTc ? "zig" : pyTc ? "python" : perlTc ? "perl" : javaTc ? "java" : dotnetTc ? "dotnet" : "node";
    }
    auto prepared = PrepareJob(d, kind);
    if (auto* e = std::get_if<std::string>(&prepared)) return failed(*e);
    std::unique_ptr<WorkerJob> wj = std::move(std::get<std::unique_ptr<WorkerJob>>(prepared));

    // ---- staging (DIST-003): the input tree and the dependency artifacts,
    // by tree, into the local copies; the inputs placed read-only.
    RemoteStore remote(*cache_, *build);
    pb::FetchStats stats;
    std::string jobDir = filepath::Join(o_.cache_dir, "worker", "jobs", std::format("{}-{}", ident::Hex(d.fingerprint).substr(0, 16), randomSuffix())).str();
    // Held while the job runs, and removed when it ends; one a killed worker
    // left is removed when the local cache is next opened (CACHE-001).
    auto stageMade = local_->NewStage(jobDir, {"ws"});
    if (auto* e = std::get_if<std::string>(&stageMade)) return returned(std::format("staging {} failed: {}: {}", d.name, jobDir, *e));
    const std::unique_ptr<cache::Stage> stageHeld = std::move(std::get<0>(stageMade));
    std::string ws = filepath::Join(jobDir, "ws").str();
    auto fetch = [&](const Digest& root) -> std::optional<std::string> {
        FetchResult r = stager_->Fetch(root, remote);
        stats.Bytes += r.fetched_bytes;
        stats.Objects += r.fetched;
        if (r.error) {
            if (auto le = remote.LastError()) return std::format("{}: {}", *r.error, le->String());
            return r.error;
        }
        {
            std::lock_guard g(mu_);
            held_.insert(root);
        }
        return std::nullopt;
    };
    if (d.execution.input_tree != Digest{}) {
        if (auto e = fetch(d.execution.input_tree)) return returned(std::format("staging {} failed: {}", d.name, *e));
        if (auto e = stager_->Place(d.execution.input_tree, ws)) return returned(std::format("staging {} failed: {}", d.name, *e));
    }
    // An after_failure job that runs after a failure (ENGINE-018 rules 5
    // and 11): what it gets of each producer that didn't succeed, by the
    // producer's id; unset for any other run.
    std::optional<std::map<std::string, std::optional<std::string>>> afterFailure;
    for (const auto& dep : d.execution.dependencies) {
        const std::string hex = ident::Hex(dep.producer);
        std::vector<std::string> files;
        if (!local_->Contains(hex)) {
            auto m = cache_->GetArtifact(dep.producer);
            if (auto* e = std::get_if<cache::CallError>(&m); e && d.after_failure && e->code == gopp::grpc::codes::NotFound) {
                // A producer that failed or was cancelled, which published
                // nothing: the client gives the tree of what its task
                // exports into session artifacts, which a failed one
                // uploaded to the shared cache (ENGINE-016 rule 5), or none
                // for a cancelled one, whose outputs are then absent. Kept
                // only for this job, never stored in the local cache
                // (CACHE-INV-002).
                if (!afterFailure) afterFailure.emplace();
                std::optional<std::string> at;
                if (dep.tree != Digest{}) {
                    if (auto fe = fetch(dep.tree)) return returned(std::format("staging {} failed: {}", d.name, *fe));
                    std::string dir = filepath::Join(jobDir, "after-failure", hex).str();
                    if (auto pe = stager_->Place(dep.tree, dir)) return returned(std::format("staging {} failed: {}", d.name, *pe));
                    auto listed = files::ListDirectory(dir, false, false);
                    if (auto* le = std::get_if<std::string>(&listed)) return returned(std::format("staging {} failed: {}", d.name, *le));
                    for (const auto& item : std::get<std::vector<files::Item>>(listed)) files.push_back(item.path);
                    at = dir;
                }
                (*afterFailure)[wj->Producer(dep.producer)] = at;
                StageDependency(*wj, dep, files);
                continue;
            }
            if (auto* e = std::get_if<cache::CallError>(&m)) {
                return returned(std::format("staging {} failed: the dependency artifact {} from the shared cache: {}", d.name, hex, e->String()));
            }
            const auto& manifest = std::get<cache::SharedArtifact>(m);
            if (auto e = fetch(manifest.root)) return returned(std::format("staging {} failed: {}", d.name, *e));
            std::string tmp = filepath::Join(jobDir, "dep", hex).str();
            if (auto e = stager_->Place(manifest.root, tmp)) return returned(std::format("staging {} failed: {}", d.name, *e));
            std::string output;
            if (manifest.output) {
                if (auto e = cache_->ReadObject(manifest.output->digest, [&](std::string_view c) { output.append(c); })) {
                    return returned(std::format("staging {} failed: the output of {}: {}", d.name, hex, e.String()));
                }
            }
            // Its symbolic links as links, by their targets (CACHE-004); its
            // empty directories, which Place created, by their paths
            // (CACHE-005).
            std::map<std::string, std::string> links;
            for (const auto& f : manifest.files) {
                files.push_back(f.path);
                if (f.IsLink()) links.emplace(f.path, f.link_target);
            }
            if (auto e = local_->Store(hex, tmp, files, output, links)) return returned(std::format("staging {} failed: {}", d.name, *e));
        } else {
            auto art = local_->Read(hex);
            if (auto* e = std::get_if<std::string>(&art)) return returned(std::format("staging {} failed: {}", d.name, *e));
            for (const auto& f : std::get<cache::Artifact>(art).files) files.push_back(f.path);
        }
        StageDependency(*wj, dep, files);
    }
    wj->req.after_failure = std::move(afterFailure);
    stats.Ms = millis(std::chrono::steady_clock::now() - staging);
    heldChanged();
    if (stopped(key)) return finish(key, std::nullopt);

    // ---- the fingerprint, recomputed from what was staged (ADR-0006).
    // What the job printed, each part on its stream (ENGINE-006 rules 7
    // and 28), and what its commands wrote, if they ran.
    std::vector<sandbox::OutputPart> printed;
    std::optional<std::vector<sandbox::OutputPart>> commandOutput;
    gopp::sync::Mutex printMu;
    engine::Executor exec(
        ws, *local_, *cpus_,
        [&d](const std::string&, const std::string& name) -> std::optional<dsl::HostDef> {
            // The builtin host programs, such as cmake, by Jolt's own
            // definitions, which no workspace may define again (DSL-015,
            // CMAKE-001). Others are found on the worker's PATH by name,
            // with the dirs the client evaluated (JobExecution.host_programs).
            if (const dsl::HostDef* b = BuiltinHost(name)) return *b;
            const auto& hp = d.execution.host_programs;
            auto it = std::find_if(hp.begin(), hp.end(), [&](const HostProgram& h) { return h.name == name; });
            if (it == hp.end()) return std::nullopt;
            dsl::HostDef h;
            h.name = name;
            h.file = "<description>";
            h.evaluated_dirs = it->dirs;
            return h;
        },
        [&](const std::string& line) {
            std::lock_guard g(printMu);
            sandbox::AppendOutput(printed, line, false);
        });
    exec.SetJobLines([&](const std::string& line, const std::string&, const std::vector<sandbox::OutputPart>& output, bool) {
        std::lock_guard g(printMu);
        sandbox::AppendOutput(printed, line, false);
        for (const auto& p : output) sandbox::AppendOutput(printed, p.data, p.to_stderr);
        commandOutput = output;
    });
    exec.KeepIndexUnchanged();
    exec.LeavePublishedLines();  // the client prints them with AttemptResult.detail (PUBLISH-001)
    exec.SetHttp(o_.http);
    exec.SetMachine(machine_);  // SANDBOX-005, SANDBOX-006, SANDBOX-007
    if (env) exec.SetNixEnvironment(env, true);  // its variables, not the worker's (DIST-005)
    // The C/C++ toolchains: the configuration's, and the host
    // configuration's, which is the configuration's when the description
    // lists one C/C++ identity for both (RUST-001 rule 8).
    std::optional<ident::ToolchainSpec> spec, hostSpec;
    if (tc) spec = tc->spec;
    if (hostTc) hostSpec = hostTc->spec;
    else if (tc && !d.nix_toolchain) hostSpec = tc->spec;
    if (spec || hostSpec) {
        exec.SetToolchainLookup([spec, hostSpec](const dsl::Config& c) -> std::optional<std::variant<ident::ToolchainSpec, std::string>> {
            const auto& s = c.host ? hostSpec : spec;
            if (!s) return std::nullopt;
            return *s;
        });
    }
    dsl::Config hostConfig;
    if (hostSpec) {
        hostConfig.name = "host";
        hostConfig.host = true;
        hostConfig.attrs["os"] = dsl::Value::String(d.os);
        hostConfig.attrs["arch"] = dsl::Value::String(d.arch);
        hostConfig.exec_os = d.os;
        hostConfig.exec_arch = d.arch;
        const std::string hk = hostTc ? hostTc->kind : tc->kind;
        hostConfig.attrs["toolchain"] = dsl::Value::String(hk);
        if (auto b = dsl::BuiltinToolchains().find(hk); b != dsl::BuiltinToolchains().end()) hostConfig.toolchains.push_back(b->second);
    }
    // The job's execution platform is the worker's: the host configuration
    // of the description, for any platform the executor asks for.
    exec.SetHostConfig([&hostConfig, has = hostSpec.has_value(),
                        &d](const std::string&, const std::string&) -> std::variant<const dsl::Config*, std::string> {
        if (!has) return std::format("the description of {} names no C/C++ toolchain for the configuration host", d.name);
        return &hostConfig;
    });
    if (tidy) {
        engine::Executor::GivenClangTidy g{tidy->exe, tidy->identity};
        exec.SetClangTidyLookup([g](const dsl::Config&) -> std::optional<engine::Executor::GivenClangTidy> { return g; });
    }
    // The go, rust and python toolchains of the identities the job needs
    // (GO-001, RUST-001, PYTHON-001), not those on the worker's PATH.
    if (goTc) {
        ident::GoToolchain g = *goTc->go;
        exec.SetGoLookup([g](const dsl::Config&) -> std::optional<ident::GoToolchain> { return g; });
    }
    if (rustTc) {
        ident::RustToolchain r = *rustTc->rust;
        exec.SetRustLookup([r](const dsl::Config&) -> std::optional<ident::RustToolchain> { return r; });
    }
    if (zigTc) {
        ident::ZigToolchain z = *zigTc->zig;
        exec.SetZigLookup([z](const dsl::Config&) -> std::optional<ident::ZigToolchain> { return z; });
    }
    if (pyTc) {
        ident::PythonToolchain p = *pyTc->python;
        exec.SetPythonLookup([p](const dsl::Config&) -> std::optional<ident::PythonToolchain> { return p; });
    }
    if (perlTc) {
        ident::PerlToolchain p = *perlTc->perl;
        exec.SetPerlLookup([p](const dsl::Config&) -> std::optional<ident::PerlToolchain> { return p; });
    }
    if (javaTc) {
        ident::JavaToolchain j = *javaTc->java;
        exec.SetJavaLookup([j](const dsl::Config&) -> std::optional<ident::JavaToolchain> { return j; });
    }
    if (nodeTc) {
        ident::NodeToolchain n = *nodeTc->node;
        exec.SetNodeLookup([n](const dsl::Config&) -> std::optional<ident::NodeToolchain> { return n; });
    }
    if (dotnetTc) {
        ident::DotnetToolchain t = *dotnetTc->dotnet;
        exec.SetDotnetLookup([t](const dsl::Config&) -> std::optional<ident::DotnetToolchain> { return t; });
    }
    cache::Client* client = cache_.get();
    std::vector<cache::NewIncludeRecord> records;
    gopp::sync::Mutex recordsMu;
    engine::RunRequest probe = wj->req;
    probe.inspect = true;
    probe.lookup_only = true;
    engine::RunResult r0 = exec.Run(probe);
    if (r0.error) return failed(*r0.error);
    const Digest computed = d.is_compile && r0.base ? *r0.base : r0.fingerprint;
    if (computed != d.fingerprint) {
        auto mismatch = r0.influences ? Mismatch(d.influences, *r0.influences) : gopp::slice<ptr<pb::InfluenceDiff>>{};
        std::string names;
        for (const auto& m : mismatch) names += std::format("{}{}", names.empty() ? "" : ", ", str(m->Name));
        return failed(std::format("{}: fingerprint mismatch on worker {}: {}", d.name, o_.id, names.empty() ? std::string("the fingerprints differ") : names),
                      mismatch);
    }

    // ---- running (SANDBOX-001)
    std::chrono::steady_clock::time_point started{};
    engine::RunRequest req = wj->req;
    req.cancel = [&] {
        std::lock_guard g(mu_);
        auto it = attempts_.find(key);
        return it != attempts_.end() ? it->second.cancel : std::make_shared<sandbox::Cancel>();
    }();
    bool runningSent = false;
    req.started = [&] {
        started = std::chrono::steady_clock::now();
        runningSent = true;
        pb::WorkerEvent e;
        e.Running = make_ptr<pb::AttemptRunning>();
        e.Running->Attempt = id;
        e.Running->Command = make_ptr<pb::CommandDetail>();
        e.Running->Command->WorkspaceDir = ws;
        e.Running->Fetched = make_ptr<pb::FetchStats>(stats);
        if (realised && realised->objects > 0) {
            e.Running->Realised = make_ptr<pb::FetchStats>();
            e.Running->Realised->Bytes = realised->bytes;
            e.Running->Realised->Objects = realised->objects;
            e.Running->Realised->Ms = realised->ms;
        }
        report(key, e);
    };
    exec.SetSharedIncludeRecords(engine::Executor::SharedIncludeRecords{
        .get =
            [client](const Digest& base) {
                std::vector<engine::Executor::SharedIncludeRecords::Record> out;
                auto r = client->GetIncludeRecords(base);
                if (auto* recs = std::get_if<std::vector<cache::SharedIncludeRecord>>(&r)) {
                    for (const auto& rec : *recs) out.emplace_back(rec.id, rec.headers);
                }
                return out;
            },
        .matched = {},
        .added =
            [&](const std::string&, const Digest& base, const std::vector<ident::ReadHeader>& headers) {
                std::lock_guard g(recordsMu);
                records.push_back(cache::NewIncludeRecord{base, headers});
            },
    });
    // What the command writes goes on as it is written, in events of at
    // most 1 MiB (DIST-004), each on its stream (ENGINE-006 rules 16, 29).
    // It is sent as the sandbox wrote it, with the fixed workspace path
    // /jolt/ws as it is: the client maps that and the worker's directory to
    // its own root (rule 17).
    auto sendOutput = [&](std::string data, bool to_stderr) {
        constexpr std::size_t chunk = 1u << 20;
        for (std::size_t at = 0; at < data.size(); at += chunk) {
            pb::WorkerEvent e;
            e.Output = make_ptr<pb::AttemptOutput>();
            e.Output->Attempt = id;
            e.Output->Data = bytes(std::string_view(data).substr(at, chunk));
            e.Output->Stderr = to_stderr;
            report(key, e);
        }
    };
    OutputBatcher batcher(sendOutput);
    req.output = [&](std::string_view text, bool to_stderr) { batcher.Write(text, to_stderr); };
    // The parts of session artifacts it produces (ENGINE-016 rule 5),
    // uploaded from its ${out} once its commands have ended, whether they
    // succeeded or failed, before its result is reported; a job that ran no
    // command of its own uploads them from its artifact below. A failed
    // upload is a warning, and changes no result.
    bool sessionUploaded = false;
    auto uploadSession = [&](const std::string& from) {
        sessionUploaded = true;
        auto listed = files::ListDirectory(from, true, false);
        for (const auto& part : d.session_artifacts) {
            std::vector<cache::FileEntry> entries;
            std::optional<std::string> problem;
            if (auto* e = std::get_if<std::string>(&listed)) problem = *e;
            for (const auto& item : problem ? std::vector<files::Item>{} : std::get<std::vector<files::Item>>(listed)) {
                bool wanted = false;
                for (const auto& p : part.paths) wanted = wanted || item.path == p || (p.ends_with("/") && item.path.starts_with(p));
                if (!wanted) continue;
                cache::FileEntry f;
                f.path = item.path;
                if (item.kind == files::Item::Kind::link) {
                    f.link_target = item.target;
                } else if (item.kind == files::Item::Kind::dir) {
                    f.directory = true;
                } else {
                    auto [info, serr] = os::Stat(item.from);
                    auto hash = ident::HashFile(item.from);
                    if (serr || !hash) {
                        problem = std::format("can't read {}", item.path);
                        break;
                    }
                    f.size = static_cast<std::uint64_t>(info->Size());
                    f.hash = *hash;
                    f.executable = item.executable;
                }
                entries.push_back(std::move(f));
            }
            if (!problem) {
                if (auto e = cache_->UploadSessionArtifact(*build, cache::SessionKey{*build, d.task_instance, part.artifact}, d.name, from, entries)) {
                    problem = e.String();
                }
            }
            if (problem) say(std::format("warning: {}: the session artifact {} can't be uploaded to the shared cache {}: {}", d.name, part.artifact, o_.cache, *problem));
        }
    };
    if (!d.session_artifacts.empty()) req.session_out = [&](const std::string& out) { uploadSession(out); };
    engine::RunResult res = exec.Run(req);
    const auto ended = std::chrono::steady_clock::now();
    // Nothing is sent after a cancel (CACHE-INV-002); otherwise what was
    // written goes before the command's result.
    if (stopped(key)) {
        batcher.Stop();
        return finish(key, std::nullopt);
    }
    batcher.Flush();
    batcher.Stop();
    const bool streamed = batcher.Written() > 0;
    // In chunks of at most 1 MiB, well below the limit (DIST-004).
    // Each part on its stream (ENGINE-006 rules 7 and 28).
    auto output = [&](const std::vector<sandbox::OutputPart>& parts) {
        constexpr std::size_t chunk = 1u << 20;
        for (const auto& p : parts) {
            for (std::size_t at = 0; at < p.data.size(); at += chunk) {
                pb::WorkerEvent e;
                e.Output = make_ptr<pb::AttemptOutput>();
                e.Output->Attempt = id;
                e.Output->Data = bytes(p.data.substr(at, chunk));
                e.Output->Stderr = p.to_stderr;
                report(key, e);
            }
        }
    };
    // What goes after the streamed output: what the executor added after
    // its command; the output of a job that ran with nothing streamed (a
    // builtin job's); and, of a job that failed before its command, what it
    // printed. The client prints the job's line itself, so the worker's own
    // never follows the output (ENGINE-006 rules 7, 8 and 16).
    auto rest = [&]() -> std::vector<sandbox::OutputPart> {
        std::lock_guard g(printMu);
        if (!commandOutput) return printed;
        return streamed ? res.added : *commandOutput;
    };
    if (res.error) {
        output(rest());
        return failed(*res.error);
    }
    // After a failure, its outputs went only into the session artifacts it
    // uploaded: nothing is published (ENGINE-018 rule 5, CACHE-INV-002).
    // Nor is anything of an http.put or github.release job, which has no
    // artifact (PUBLISH-001 rule 2).
    if (req.after_failure || (req.job && oci::NeverCached(req.job->kind))) {
        if (!runningSent) req.started();
        output(rest());
        pb::WorkerEvent e;
        e.Result = make_ptr<pb::AttemptResult>();
        e.Result->Attempt = id;
        e.Result->State = pb::JobState::SUCCEEDED;
        e.Result->Fingerprint = bytes(res.fingerprint);
        e.Result->RunMs = started == std::chrono::steady_clock::time_point{} ? 0 : millis(ended - started);
        e.Result->StagingMs = stats.Ms;
        // What an http.put or github.release job published, for the
        // client's line (PUBLISH-001 rules 4 and 6).
        e.Result->Detail = gopp::string(res.detail);
        finish(key, e);
        return;
    }
    const std::string hex = ident::Hex(res.fingerprint);
    // A local hit runs no command; it is running all the same (ENGINE-003).
    if (!runningSent) req.started();
    {
        pb::WorkerEvent e;
        e.CommandSucceeded = make_ptr<pb::AttemptCommandSucceeded>();
        e.CommandSucceeded->Attempt = id;
        e.CommandSucceeded->Fingerprint = bytes(res.fingerprint);
        report(key, e);
    }
    // ---- publishing (DIST-001, CACHE-002): the artifact, then a compile's
    // include record.
    auto art = local_->Read(hex);
    if (auto* e = std::get_if<std::string>(&art)) return returned(std::format("the artifact of {} isn't in the local cache: {}", d.name, *e));
    const cache::Artifact& artifact = std::get<cache::Artifact>(art);
    // What its commands wrote, on their streams; a local hit's stored
    // output, which keeps no streams, as stdout.
    if (commandOutput) {
        output(rest());
    } else {
        std::vector<sandbox::OutputPart> stored;
        sandbox::AppendOutput(stored, artifact.output, false);
        output(stored);
    }
    std::string outDir = filepath::Join(jobDir, "publish").str();
    if (auto e = local_->Extract(hex, outDir)) return returned(std::format("the artifact of {} can't be read: {}", d.name, *e));
    if (!d.session_artifacts.empty() && !sessionUploaded) uploadSession(outDir);  // ENGINE-016 rule 5
    if (auto e = cache_->UploadArtifact(*build, res.fingerprint, outDir, artifact.files, artifact.output)) {
        return returned(std::format("the upload of the artifact of {} to the shared cache {} failed: {}", d.name, o_.cache, e.String()));
    }
    if (!records.empty()) cache_->AddIncludeRecords(records);
    auto published = cache_->GetArtifact(res.fingerprint);
    if (auto* m = std::get_if<cache::SharedArtifact>(&published)) {
        std::lock_guard g(mu_);
        held_.insert(m->root);
    }
    heldChanged();
    pb::WorkerEvent e;
    e.Result = make_ptr<pb::AttemptResult>();
    e.Result->Attempt = id;
    e.Result->State = pb::JobState::SUCCEEDED;
    e.Result->Fingerprint = bytes(res.fingerprint);
    e.Result->RunMs = started == std::chrono::steady_clock::time_point{} ? 0 : millis(ended - started);
    e.Result->StagingMs = stats.Ms;
    // A check job's answer, for the client's line (DSL-044 rule 9).
    e.Result->Detail = gopp::string(res.detail);
    finish(key, e);
}

std::vector<WorkerToolchain> Worker::nixToolchains(const Description&, const ident::NixEnvironment& env) {
    // The drivers of the environment's PATH: the job's toolchain is the one
    // whose identity it needs, whatever the version of its definition
    // (DSL-023).
    const std::string version;
    const auto key = std::pair(env.identity, version);
    {
        std::lock_guard g(mu_);
        if (auto it = nixToolchains_.find(key); it != nixToolchains_.end()) return it->second;
    }
    std::vector<WorkerToolchain> out;
    for (std::string kind : {"gcc", "clang"}) {
        std::string driver = kind == "gcc" ? "g++" : "clang++";
        auto exe = ident::FindOnPath(driver, env.Variable("PATH").value_or(""));
        if (!exe) continue;
        std::string cxx = filepath::Abs(*exe).first.str();
        if (!ident::InNixStore(cxx)) continue;
        auto spec = ident::CachedDiscoverGnuToolchain(kind, cxx, &env.variables, {}, local_->Dir());  // IDENT-003
        if (!std::holds_alternative<ident::ToolchainSpec>(spec)) continue;
        auto nix = ident::DiscoverNixToolchain(std::get<ident::ToolchainSpec>(spec), env.variables);
        if (!std::holds_alternative<ident::NixToolchain>(nix)) continue;
        WorkerToolchain t;
        t.kind = kind;
        t.spec = std::get<ident::ToolchainSpec>(spec);
        t.version = t.spec.version;
        t.path = cxx;
        t.identity = ident::NixToolchainIdentity(t.spec, std::get<ident::NixToolchain>(nix));
        out.push_back(std::move(t));
    }
    std::lock_guard g(mu_);
    nixToolchains_[key] = out;
    return out;
}

int Worker::Run() {
    auto why = o_.sandbox_unavailable ? o_.sandbox_unavailable() : sandbox::Unavailable();
    if (why) {
        say(std::format("jolt worker: the sandbox can't be set up, so worker {} doesn't register: {}", o_.id, *why));
        return 1;
    }
    // With its clang-tidy, if it has one (CXX-010 rule 12).
    for (const auto& t : toolchains_) {
        say(std::format("toolchain {} {} {}{}", t.kind, t.version, t.path, t.clang_tidy ? " with clang-tidy " + t.clang_tidy->exe : std::string()));
    }
    auto lc = cache::LocalCache::Open(o_.cache_dir, o_.cache_size);
    if (auto* e = std::get_if<std::string>(&lc)) {
        say(std::format("jolt worker: the local cache {}: {}", o_.cache_dir, *e));
        return 1;
    }
    local_ = std::move(std::get<std::unique_ptr<cache::LocalCache>>(lc));
    auto cc = cache::Client::Dial({o_.cache, o_.ca_pem, o_.token, o_.cache_timeout});
    if (auto* e = std::get_if<std::string>(&cc)) {
        say(std::format("jolt worker: the shared cache {}: {}", o_.cache, *e));
        return 1;
    }
    cache_ = std::move(std::get<std::unique_ptr<cache::Client>>(cc));
    objects_ = std::make_unique<DirStore>(filepath::Join(o_.cache_dir, "worker", "objects").str());
    // The store paths it keeps rooted for Nix environments (DIST-005).
    if (o_.has_nix) {
        auto store = o_.nix_store ? o_.nix_store : SystemNixStore(filepath::Join(o_.cache_dir, "worker", "nix-roots").str(), o_.nix_caches);
        roots_ = std::make_unique<NixRoots>(store, filepath::Join(o_.cache_dir, "worker", "nix-roots.state").str(), o_.nix_store_size.value_or(DefaultNixStoreSize()));
        nixPaths_ = SharedCacheNixPaths(*cache_);
        // Importing from the shared cache and building from derivations
        // need a user the Nix daemon trusts (DIST-005).
        if (store->Trusted() == std::optional<bool>(false)) {
            say(std::format("worker {}: its user isn't among the Nix daemon's trusted-users, so it can only prepare Nix environments whose store "
                            "paths all come from its Nix configuration's caches",
                            o_.id));
        }
    }
    stager_ = std::make_unique<Stager>(*objects_);
    cpus_ = std::make_unique<engine::CpuSlots>(o_.cpu_slots_dir.empty() ? engine::CpuSlots::DefaultDir() : o_.cpu_slots_dir, o_.cpus);
    if (cpus_->Warning()) say(*cpus_->Warning());  // another process's limit is used (ENGINE-005)
    // The capabilities it offers (DIST-002): a secrets directory or file
    // that others can read or write stops it (SANDBOX-007).
    {
        auto m = std::make_shared<engine::Machine>(o_.machine);
        if (m->name.empty()) m->name = o_.id;
        auto caps = engine::OfferedCaps(*m);
        if (auto* e = std::get_if<std::string>(&caps)) {
            say(std::format("jolt worker: {}", *e));
            return 1;
        }
        caps_ = std::get<std::vector<std::string>>(caps);
        capsWatch_ = std::make_unique<engine::CapsWatch>(*m, caps_);
        machine_ = std::move(m);
    }

    auto tlsConfig = sec::ClientTLS(o_.ca_pem);
    if (auto* e = std::get_if<std::string>(&tlsConfig)) {
        say(std::format("jolt worker: the ca: {}", *e));
        return 1;
    }
    std::string target = o_.scheduler.substr(std::string_view("https://").size());
    while (target.ends_with('/')) target.pop_back();
    bool hasPort = target.starts_with("[") ? target.find("]:") != std::string::npos : target.find(':') != std::string::npos;
    if (!hasPort) target += ":443";
    auto [conn, err] = grpc::NewClient(target, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(std::get<gopp::tls::Config>(tlsConfig))),
                                                grpc::WithPerRPCCredentials(sec::BearerCredentials(o_.token)),
                                                grpc::WithDefaultCallOptions_MaxCallRecvMsgSize(MaxMessageSize)});
    if (err) {
        say(std::format("jolt worker: the scheduler {}: {}", o_.scheduler, err.Error().str()));
        return 1;
    }
    cc_ = conn;

    std::size_t failures = 0;
    int code = 0;
    for (;;) {
        registered_ = false;
        Outcome out = connect(code);
        if (out != Outcome::reconnect) break;
        if (registered_) failures = 0;  // a successful attempt resets the count (principles.md)
        // Reconnect with the backoff, running jobs meanwhile (DIST-002).
        if (running() == 0) {
            std::lock_guard g(mu_);
            if (draining_) {
                code = stopRequests_ > 1 ? 1 : 0;
                break;
            }
        }
        auto wait = o_.backoff[std::min(failures, o_.backoff.size() - 1)];
        ++failures;
        bool done = false;
        auto timer = gopp::time::After(gopp::time::Duration(wait));
        bool waiting = true;
        while (waiting) {
            gopp::select(gopp::recv(timer, [&](gopp::time::Time) { waiting = false; }), gopp::recv(jobDone_, [&](bool) {}),
                         gopp::recv(stops_, [&](bool) {
                             if (onStop(code)) {
                                 done = true;
                                 waiting = false;
                             }
                         }));
        }
        if (done) break;
    }
    jobs_.Wait();
    cc_->Close();
    return code;
}

}  // namespace

int RunWorker(const WorkerOptions& o, gopp::io::Writer& log, chan<bool> stops) {
    Worker w(o, log, std::move(stops));
    return w.Run();
}

}  // namespace jolt::dist
