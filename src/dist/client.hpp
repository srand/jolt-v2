// The client's side of Builds.Build (contracts/scheduler.proto, DIST-001,
// DIST-004, ADR-0004): one remote build's exchange with the scheduler. It
// opens the build, submits cluster jobs as the build produces them,
// receives their states, output and results, and survives the scheduler's
// restarts and dropped connections as principles.md (Resilience) says: it
// reattaches to a build the scheduler still keeps, and resubmits one it no
// longer knows, with the waits of principles.md between attempts.
//
// It knows nothing of the engine: jolt build (src/engine/session.cpp) turns
// jobs into descriptions (src/dist/wire) and results into job outcomes.
//
//     auto rb = dist::RemoteBuild::Open(options);       // or the error that exits with 2
//     auto id = rb->Toolchain(0);                       // the identity the scheduler chose
//     auto job = rb->Submit(description, false, running);
//     rb->InputsReady(job);                             // once its inputs are pushed
//     auto result = rb->Wait(job);                      // SUCCEEDED, FAILED or CANCELLED
//     rb->Finish();
#pragma once

#include "cache/shared_store.hpp"
#include "ident/hash.hpp"
#include "ident/nix.hpp"

#include "sandbox/sandbox.hpp"
#include "scheduler.pb.hpp"

#include <gopp/ptr.hpp>
#include <gopp/sync.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dist {

namespace pb = ::jolt::scheduler::v1;

// A scheduler's url, "https://host[:port][/]", as "host:port" (443 if it
// names no port), the target of a gRPC client; index 1 an error naming
// the url.
std::variant<std::string, std::string> SchedulerTarget(const std::string& url);

// An installed toolchain that a configuration of the build names, for which
// the scheduler chooses an identity (OpenBuild.toolchains, DIST-001).
struct RemoteToolchainRequest {
    std::string configuration;
    std::string os, arch;  // its execution platform
    std::string kind;      // gcc, clang or msvc
    std::string version;   // the version of the configuration's toolchain definition, empty if unset (DSL-023)
    // The configuration's own arch, which the toolchain compiles for
    // (ToolchainRequest.target_arch, DIST-001 rule 10).
    std::string target_arch;
};

// The scheduler's choice for a toolchain request (ToolchainChoice,
// DIST-001): the identity, and the triple its workers report for it: a
// C/C++ toolchain's target, rustc's host triple for rust (RUST-001 rule 8).
struct RemoteToolchainChoice {
    ident::Digest identity{};
    std::string triple;
};

struct RemoteOptions {
    std::string url;     // https://<host>[:<port>], jolt.workspace's scheduler (DSL-011)
    std::string ca_pem;  // the workspace's ca, if any (SEC-001)
    std::string token;   // never logged or shown (SEC-001)
    cache::BuildId build_id{};  // the build id, also the shared cache's (contracts/scheduler.proto)
    int priority = 0;          // jolt build --priority (DIST-001)
    bool keep_going = false;   // ENGINE-003
    std::vector<RemoteToolchainRequest> toolchains;
    std::uint32_t fingerprint_format_version = 0;  // IDENT-001
    // The build's Nix environment, when jolt.workspace names a Nix shell
    // (OpenBuild.nix_environment, DIST-005).
    std::shared_ptr<const ident::NixEnvironment> nix_environment;
    std::string jolt_version;
    // The waits between attempts to reach the scheduler again
    // (principles.md, Resilience): 1, 4, 10, 15, 20, 25, 35 and 40 s.
    std::vector<std::chrono::milliseconds> backoff = {std::chrono::seconds(1),  std::chrono::seconds(4),  std::chrono::seconds(10),
                                                      std::chrono::seconds(15), std::chrono::seconds(20), std::chrono::seconds(25),
                                                      std::chrono::seconds(35), std::chrono::seconds(40)};
    // How long an open or attach may go unanswered before the attempt
    // counts as failed: as CACHE-002's timeout, 10 s.
    std::chrono::milliseconds answer_timeout{10000};
    // How long after the build is opened a cxx.tidy job waits for the
    // scheduler to choose a clang-tidy identity for its toolchain before it
    // fails, as for a toolchain no worker reports (CXX-010 rule 12,
    // DIST-001 rule 11): 60 s. Tests shorten it.
    std::chrono::milliseconds clang_tidy_wait{60000};
    // Lines for the build's debug level (ENGINE-006): reattaches,
    // resubmits, returns to ready.
    std::function<void(const std::string&)> debug;
};

// A cluster job's final outcome (BuildEvent.job_finished).
struct RemoteResult {
    pb::JobState state = pb::JobState::JOB_STATE_UNSPECIFIED;  // SUCCEEDED, FAILED or CANCELLED
    ident::Digest fingerprint{};  // for SUCCEEDED: the worker's (CACHE-INV-004)
    std::string worker;
    std::string error;  // for FAILED, naming the job; or why the build lost the scheduler
    struct Diff {
        std::string name, client, worker;
    };
    std::vector<Diff> mismatch;  // for a fingerprint mismatch (CACHE-INV-004)
    // What the attempt that finished printed, each part on the stream it
    // was written to (ENGINE-006 rules 7 and 28; JobOutput.stderr).
    std::vector<sandbox::OutputPart> output;
    std::string workspace_dir;   // the worker's workspace directory for it (CommandDetail)
    std::uint64_t run_ms = 0;
    std::uint64_t staging_ms = 0;  // how long it was staging on the worker (ENGINE-006)
    // For SUCCEEDED: what an http.put or github.release job published, for
    // its line (JobFinished.detail, PUBLISH-001 rules 4 and 6).
    std::string detail;
    // Not final: the scheduler assigned the job to the client as this
    // attempt, which the client now stages and runs itself, and reports
    // (DIST-001 rule 25, BuildEvent.client_assign).
    std::uint32_t client_attempt = 0;
};

// What the client offers to take of its build's jobs (ClientOffer,
// DIST-001 rule 26).
struct RemoteOffer {
    std::string os, arch;
    std::uint32_t free_cpus = 0;
    std::uint64_t free_memory = 0;
    std::vector<ident::Digest> toolchains;  // chosen identities its own toolchains have
    std::vector<ident::Digest> clang_tidies;  // chosen clang-tidy identities its own clang-tidy has (CXX-010 rule 12)
    std::vector<std::string> caps;
    // The last event the client had received when it computed the offer
    // (RemoteBuild::Load).
    std::uint64_t last_event_seq = 0;
};

// The jobs assigned to the client that it hasn't reported yet, as of the
// last event it received (DIST-001 rule 26).
struct RemoteLoad {
    std::uint64_t last_event_seq = 0;
    std::uint64_t connection = 0;  // changes with each new call to the scheduler
    std::int64_t cpus = 0;         // their declared CPUs (DSL-014)
    std::int64_t memory = 0;
};

class RemoteBuild {
public:
    // Opens the build (DIST-001): the scheduler's answer, or the error that
    // makes jolt build exit with code 2 before the build starts, such as a
    // priority the token doesn't allow, another fingerprint format version,
    // or a scheduler still unreachable after every attempt.
    static std::variant<std::unique_ptr<RemoteBuild>, std::string> Open(RemoteOptions options);
    ~RemoteBuild();
    RemoteBuild(const RemoteBuild&) = delete;
    RemoteBuild& operator=(const RemoteBuild&) = delete;

    // The identity the scheduler chose for toolchain request i, with its
    // triple, waiting until it is known; an error naming the configuration,
    // the execution platform and the toolchain if no worker reports one
    // within the scheduler's no-worker wait (DIST-001).
    std::variant<RemoteToolchainChoice, std::string> Toolchain(std::size_t i);
    // The clang-tidy identity the scheduler chose for toolchain request i, a
    // gcc or clang toolchain, among the workers that report its chosen
    // identity (ToolchainChoice.clang_tidy), waiting until it is known; an
    // error naming the execution platform, the toolchain and clang-tidy if
    // none is known clang_tidy_wait after the build was opened (CXX-010
    // rule 12).
    std::variant<ident::Digest, std::string> ClangTidy(std::size_t i);

    // Submits a cluster job; its job id. running is called once, when it
    // first runs on a worker (ENGINE-006's job line counts from then).
    // client_only: it reads an artifact only the client's local cache holds
    // (DIST-001 rule 33), which a resubmit says (ClusterJob.client_only).
    // output is called with each JobOutput of the job's current attempt,
    // in order, as it arrives (ENGINE-006 rule 29): its data, whether it is
    // stderr, and the workspace directory of the attempt on its worker
    // (empty before it runs). It is called outside the client's lock, and
    // never for an attempt that was replaced; RemoteResult::output keeps
    // the current attempt's output as before.
    using OutputFn = std::function<void(std::string_view data, bool to_stderr, const std::string& workspace_dir)>;
    // command_succeeded is called with true when the command of the job's
    // current attempt on a worker has succeeded (JobCommandSucceeded), and
    // with false if the job then returns to ready (ENGINE-006 rule 14);
    // outside the client's lock.
    std::uint64_t Submit(gopp::ptr<pb::JobDescription> description, bool inputs_ready, std::function<void()> running = {}, bool client_only = false,
                         OutputFn output = {}, std::function<void(bool)> command_succeeded = {});
    // Every workspace object of the job's input tree is pushed (DIST-001).
    void InputsReady(std::uint64_t job);
    // Waits until the job is final, or assigned to the client
    // (RemoteResult::client_attempt). If the scheduler is lost for good, the
    // job fails with an error saying so.
    RemoteResult Wait(std::uint64_t job);

    // ---- the jobs the scheduler assigns to the client (DIST-001 rules 25 to 33)

    // The identity the scheduler chose for toolchain request i, if it is
    // known yet; without waiting.
    std::optional<ident::Digest> KnownToolchain(std::size_t i);
    // The same for its clang-tidy identity (CXX-010 rule 12).
    std::optional<ident::Digest> KnownClangTidy(std::size_t i);
    // The toolchain requests the build opened with.
    const std::vector<RemoteToolchainRequest>& Requests() const;
    RemoteLoad Load();
    // ClientEvent.offer: replaces the offer before.
    void Offer(const RemoteOffer& offer);
    // The command of the client's attempt succeeded (ClientCommandSucceeded).
    void ClientCommandSucceeded(std::uint64_t job, std::uint32_t attempt, const ident::Digest& fingerprint);
    // The attempt's result (ClientJobResult): the job is final for the
    // client. local_only: its artifact is only in the local cache.
    void ClientResult(std::uint64_t job, std::uint32_t attempt, bool succeeded, const ident::Digest& fingerprint, const std::string& error,
                      std::uint64_t run_ms, std::uint64_t staging_ms, bool local_only);
    // The attempt goes back to ready (ClientJobReturned); Wait waits for
    // the job again.
    void ClientReturned(std::uint64_t job, std::uint32_t attempt, const std::string& cause);

    // StopBuild (ENGINE-003): the build stopped on the client.
    void Stop(bool cancel_running);
    // FinishBuild, once the build has ended on the client; waits for the
    // scheduler to close the stream.
    void Finish();

    struct State;

private:
    explicit RemoteBuild(std::shared_ptr<State> s) : s_(std::move(s)) {}
    std::shared_ptr<State> s_;
};

}  // namespace jolt::dist
