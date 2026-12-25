// The scheduler's core (DIST-001, DIST-002, DIST-003, DIST-004,
// ENGINE-003): builds and their cluster jobs, registered workers, and the
// rules that move jobs between them, in memory only (DIST-004). It speaks
// the messages of contracts/scheduler.proto but does no I/O: the server
// feeds it what arrives on each stream, takes what to send from it, and
// calls Tick after each batch of messages and periodically. Time is passed
// in, so that every rule can be tested on a simulated clock.
#pragma once

#include "dist/placement.hpp"
#include "dist/tree.hpp"
#include "ident/fingerprint.hpp"

#include "scheduler.pb.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::dist {

namespace pb = ::jolt::scheduler::v1;

// The cluster's settings, from the scheduler's configuration file (DIST-004).
struct SchedulerConfig {
    Clock::duration retention = std::chrono::seconds(180);        // a disconnected client's build
    Clock::duration worker_timeout = std::chrono::seconds(60);    // without a message, a worker is lost
    Clock::duration no_worker_wait = std::chrono::seconds(60);    // a job no registered worker can run
    Clock::duration heartbeat_interval = std::chrono::seconds(10);
    int max_returns = 3;  // returns to ready a job may make (ENGINE-003)
    std::uint32_t fingerprint_format_version = ident::FormatVersion;
    std::string jolt_version;
};

// How the scheduler ends a call, as gRPC status codes (contracts/scheduler.proto).
enum class Code { ok, invalid_argument, permission_denied, already_exists, not_found, failed_precondition };

struct Status {
    Code code = Code::ok;
    std::string message;
    bool ok() const { return code == Code::ok; }
};

// Who makes a call, as its token says (SEC-001).
struct Caller {
    std::string token_id;
    std::string role;  // developer, ci, worker or inspect
};

// Whether a worker's toolchain whose reported triple is triple
// (OfferedToolchain.triple) is for the configuration's own arch (DIST-001
// rule 10): a triple whose first part is x86_64 is for amd64, aarch64 or
// arm64 for arm64. An empty triple or arch matches any; so does a triple
// of an architecture that rule doesn't map (such as riscv64), which the
// rule leaves open.
bool TripleForArch(std::string_view triple, std::string_view arch);

class Scheduler {
public:
    // The trees of a job's input tree and dependency artifacts, by digest,
    // for fetch estimates (DIST-003); nothing if it isn't known, in which
    // case only whether a worker holds its root counts.
    using TreeSource = std::function<std::shared_ptr<const MerkleTree>(const Digest&)>;
    // One line of the scheduler's log (DIST-004), without the time.
    using Log = std::function<void(const std::string&)>;

    explicit Scheduler(SchedulerConfig config = {}, TreeSource trees = {}, Log log = {}, bool verbose = false);

    // ---- Builds.Build

    // A call that opened or attached to a build; its connection tells it
    // from earlier calls of the same build.
    struct Connected {
        Status status;
        std::string build;  // the build id
        std::uint64_t connection = 0;
    };
    // The first ClientEvent of a call: open or attach. Anything else is an
    // invalid argument.
    Connected Connect(const Caller& who, const pb::ClientEvent& first, Clock::time_point now);
    // A later ClientEvent of a connected call: jobs, inputs_ready, stop, ack
    // or finish. An error status ends the call with it.
    Status FromClient(const std::string& build, std::uint64_t connection, const pb::ClientEvent& e, Clock::time_point now);
    // The call ended without finish: the build is kept for the retention.
    void ClientGone(const std::string& build, std::uint64_t connection, Clock::time_point now);
    // The events to send on the call, in order: after attach, attached and
    // then every event after the client's last_event_seq.
    std::vector<pb::BuildEvent> TakeEvents(const std::string& build, std::uint64_t connection);
    // Whether the call is over for the scheduler: the build finished, was
    // dropped, or another call attached to it.
    bool ClientCallEnded(const std::string& build, std::uint64_t connection) const;

    // ---- Workers.Work

    // The first WorkerEvent of a call, which must be register. A worker of
    // another fingerprint format version is refused (DIST-002).
    struct Registered {
        Status status;
        std::string worker;
        std::uint64_t connection = 0;
    };
    Registered Connect(const Caller& who, const pb::WorkerEvent& first, Clock::time_point now);
    Status FromWorker(const std::string& worker, std::uint64_t connection, const pb::WorkerEvent& e, Clock::time_point now);
    // The call ended; the worker is lost only after the worker timeout.
    void WorkerGone(const std::string& worker, std::uint64_t connection, Clock::time_point now);
    std::vector<pb::WorkerCommand> TakeCommands(const std::string& worker, std::uint64_t connection);
    bool WorkerCallEnded(const std::string& worker, std::uint64_t connection) const;

    // Applies the rules of time (lost workers, the retention of builds, the
    // no-worker wait, held jobs) and assigns ready jobs (DIST-003).
    void Tick(Clock::time_point now);

    // ---- what it holds, for jolt cluster ls (DIST-008), tests and the log

    // A registered worker: its id, its token's id, platform and logical
    // CPUs, the jobs assigned to it that are staging or running, and
    // whether its stream is connected, it is draining, or its stream is
    // gone and it isn't yet lost (DIST-002, DIST-004).
    struct WorkerSummary {
        enum class State { connected, draining, disconnected };
        std::string id, token_id, os, arch;
        std::uint32_t cpus = 0;
        std::uint32_t running = 0;
        State state = State::connected;
    };
    std::vector<WorkerSummary> Workers() const;  // by worker id
    // A token with builds whose client is connected, and how many.
    struct ClientSummary {
        std::string token_id, role;
        std::uint32_t builds = 0;
    };
    std::vector<ClientSummary> Clients() const;  // by token id

    bool HasBuild(const std::string& build) const;
    bool HasWorker(const std::string& worker) const;
    std::optional<pb::JobState> StateOf(const std::string& build, std::uint64_t job) const;
    // The worker a job is assigned to, and its current attempt.
    std::optional<std::pair<std::string, std::uint32_t>> AttemptOf(const std::string& build, std::uint64_t job) const;
    // The current attempt of a job assigned to the build's client (DIST-001).
    std::optional<std::uint32_t> ClientAttemptOf(const std::string& build, std::uint64_t job) const;
    const SchedulerConfig& Config() const { return config_; }
    // The build's Nix environment as the scheduler holds it (DIST-005).
    std::optional<pb::NixEnvironment> NixEnvironmentOf(const std::string& build) const;

private:
    struct ToolchainWanted {
        pb::ToolchainRequest request;
        std::string identity;  // chosen, empty while none is known
        // The triple the workers reporting identity report for it
        // (ToolchainChoice.triple, DIST-001).
        std::string triple;
        // For a gcc or clang toolchain, the clang-tidy identity chosen among
        // the workers that report identity; empty while none is known
        // (ToolchainChoice.clang_tidy, CXX-010 rule 12).
        std::string clang_tidy;
        bool unavailable = false;
    };
    struct Job {
        std::uint64_t id = 0;
        std::string key;  // in placement
        std::vector<std::uint64_t> deps;
        std::vector<std::uint64_t> dependents;
        bool inputs_ready = false;
        gopp::ptr<pb::JobDescription> description;
        std::string name;
        std::string os, arch;
        std::vector<std::string> toolchains;  // the identities it needs, each of them (JobDescription.toolchains); none for any
        // A cxx.tidy job's clang-tidy identity, which a worker's toolchain
        // of toolchains reports (JobDescription.clang_tidy, CXX-010 rule
        // 12); empty for none.
        std::string clang_tidy;
        std::string nix;          // the identity of the Nix environment it needs, empty for none (DIST-005)
        // The capabilities it needs a worker to offer: all of its own but
        // network, which every worker has (SANDBOX-005, SANDBOX-006,
        // SANDBOX-007).
        std::vector<std::string> caps;
        int cpus = 1;
        std::int64_t memory = 0;
        std::vector<std::shared_ptr<const MerkleTree>> trees;

        pb::JobState state = pb::JobState::PENDING;
        std::uint32_t attempt = 0;
        int returns = 0;
        std::string worker;        // while staging or running
        bool command_done = false; // its command succeeded and the upload continues (DIST-003)
        std::string only_on;       // ready only on this worker, which holds a dependency's local copy
        // DIST-001: staging or running on the build's client, assigned to it
        // in the event of seq client_seq (0 for one a resubmit named).
        bool on_client = false;
        std::uint64_t client_seq = 0;
        // It reads an artifact only the client's local cache holds: only the
        // client may run it, and it never fails for want of a worker.
        bool client_only = false;
        bool local_only_result = false;  // its artifact is one of those
        // Ready only on the client, which holds a dependency's local copy
        // while its upload continues (DIST-001 rule 30, DIST-003).
        bool only_client_now = false;
        Clock::time_point ready_since{}, staging_since{};
        Clock::duration ready_time{}, staging_time{};
        std::optional<Clock::time_point> no_worker_since;
        // Its task instance, keep_going and after_failure
        // (JobDescription.task_instance, keep_going and after_failure,
        // ENGINE-018 rule 11): which jobs a failure spares, and whether it
        // waits for its dependencies to end whatever their end.
        std::string group;
        bool keep_going = false;
        bool after_failure = false;
        // A check job (JobDescription.failure_fails_nothing, DSL-044 rule
        // 7): its failure stops nothing.
        bool failure_fails_nothing = false;
    };
    struct Build {
        std::string id;
        Caller opener;
        int priority = 0;
        bool keep_going = false;
        std::vector<ToolchainWanted> toolchains;
        // Its Nix environment, if its jolt.workspace names a Nix shell, and the
        // closure for placement (DIST-005).
        gopp::ptr<pb::NixEnvironment> nix;
        std::string nix_identity;
        std::shared_ptr<const StoreClosure> closure;
        // The last store path of it a worker couldn't realise, and why.
        std::string unrealised, unrealised_error, unrealised_worker;
        Clock::time_point opened{};
        std::map<std::uint64_t, Job> jobs;
        bool submitted = false; // its first SubmitJobs arrived: no more nix_derivations (DIST-005)
        bool stopping = false;  // no longer scheduling (ENGINE-003)
        // The failures so far, for the jobs a failure spares (ENGINE-018
        // rules 2, 3 and 11): the task instance of every failed job, when
        // they are all of one; whether they were of several, or of a job of
        // none; whether one was of a job without keep_going. A stop of the
        // client's (StopBuild: an interrupt, or a failure of a job only the
        // client knows) spares nothing.
        std::optional<std::string> fail_group;
        bool fail_mixed = false;
        bool fail_plain = false;
        bool unspared = false;
        bool dropped = false;   // forgotten: finished, or past its retention
        bool warned = false;    // logged as exceeding 100,000 jobs
        std::uint64_t connection = 0;  // 0 while its client is away
        Clock::time_point away_since{};
        std::uint64_t last_client_seq = 0;
        std::uint64_t next_seq = 1;
        std::deque<pb::BuildEvent> log;  // not yet acknowledged
        std::uint64_t sent = 0;          // the last seq sent on the connection
        std::vector<pb::BuildEvent> first;  // sent before the log: attached
        // What its client can take of its jobs (ClientEvent.offer, DIST-001),
        // the most CPUs and memory it ever offered, which stand for what it
        // can run at all, and the fingerprints of the artifacts it kept to
        // itself (ClientJobResult.local_only).
        std::optional<pb::ClientOffer> offer;
        std::int64_t offered_cpus = 0, offered_memory = 0;
        std::set<std::string> local_only;
    };
    struct Worker {
        std::string id;
        std::string token_id;  // of the token it registered with
        pb::RegisterWorker reg;
        std::uint64_t connection = 0;  // 0 while away
        Clock::time_point last_seen{};
        bool draining = false;
        std::deque<pb::WorkerCommand> out;
        // DIST-005, since it last registered: the Nix environments it was
        // sent, and those it couldn't prepare.
        std::set<std::string> envs_sent, envs_unavailable;
    };

    SchedulerConfig config_;
    TreeSource trees_;
    Log log_;
    bool verbose_ = false;
    Placement placement_;
    std::map<std::string, Build> builds_;
    std::map<std::string, Worker> workers_;
    std::map<std::string, std::pair<std::string, std::uint64_t>> keys_;  // placement key -> build, job
    std::uint64_t connections_ = 0;

    void log(const std::string& line) const {
        if (log_) log_(line);
    }
    void emit(Build& b, pb::BuildEvent e);
    void command(const std::string& worker, pb::WorkerCommand c);

    Connected open(const Caller& who, const pb::OpenBuild& o, std::uint64_t seq, Clock::time_point now);
    Connected attach(const Caller& who, const pb::AttachBuild& a, std::uint64_t seq, Clock::time_point now);
    Status submit(Build& b, const pb::SubmitJobs& s, Clock::time_point now);
    void chooseToolchains(Build& b, Clock::time_point now, bool atOpen);

    Registered registerWorker(const pb::RegisterWorker& r, std::uint64_t connection, Clock::time_point now);
    void loseWorker(const std::string& id, const std::string& cause, Clock::time_point now);
    Job* current(const pb::AttemptId* a, const std::string& worker, Build** build);

    void becomeReady(Build& b, Job& j, Clock::time_point now);
    void updateReadiness(Build& b, Job& j, Clock::time_point now);
    std::set<std::string> eligible(const Build& b, const Job& j) const;
    void refreshEligibility(Clock::time_point now);
    // counted: whether it counts toward the limit on returns (ENGINE-003).
    // announce: whether the client is told (not for an attempt it ran, DIST-001).
    void returnToReady(Build& b, Job& j, const std::string& cause, Clock::time_point now, bool counted = true, bool announce = true);
    void finish(Build& b, Job& j, pb::JobState state, Clock::time_point now, const pb::AttemptResult* result = nullptr,
                const std::string& error = {});
    void cancelDependents(Build& b, const Job& j, Clock::time_point now);
    // fromClient: a StopBuild of the client's, or the build dropped: it
    // spares no job (ENGINE-018).
    void stop(Build& b, bool cancelRunning, Clock::time_point now, bool fromClient = false);
    // ENGINE-018 rules 2, 3 and 11: whether the failures so far spare the
    // job, so that the stop they applied doesn't cancel it; whether the
    // build stopped for it; and a failure noted.
    static bool spared(const Build& b, const Job& j);
    static bool halted(const Build& b, const Job& j) { return b.stopping && !spared(b, j); }
    static void noteFailure(Build& b, const Job& j);
    void drop(Build& b, const std::string& why, Clock::time_point now);
    void releaseFromWorker(Job& j, bool keepHistory, Clock::time_point now);
    void setWorkerCapacity(const Worker& w);
    void assign(Clock::time_point now);
    // DIST-001 rules 25 to 33: the build's client.
    Status fromClientJob(Build& b, const pb::ClientEvent& e, Clock::time_point now);
    Job* currentOnClient(Build& b, const pb::ClientAttempt* a);
    // Whether the client could run the job at all, as its offers say:
    // platform, toolchains, capabilities, and at most the CPUs and memory
    // it ever offered.
    bool clientCanRun(const Build& b, const Job& j) const;
    // Whether a worker that can run the job has its CPUs and memory free now.
    bool freeWorkerFor(const Build& b, const Job& j) const;
    void assignToClient(Build& b, Clock::time_point now);
    std::string noWorkerError(const Build& b, const Job& j) const;
    // Whether a worker offers every one of the capabilities (SANDBOX-005,
    // SANDBOX-006, SANDBOX-007).
    static bool offersCaps(const pb::RegisterWorker& r, const std::vector<std::string>& caps);
};

}  // namespace jolt::dist
