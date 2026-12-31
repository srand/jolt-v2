// A job's full description on the wire (contracts/scheduler.proto
// JobDescription, ADR-0006): conversions between the messages generated
// from the contract and what the engine fingerprints and runs
// (ident::JobInfluences, engine::RunRequest, dsl::DeclaredJob). Converting
// influences to the wire and back keeps the fingerprint (IDENT-INV-001),
// and a worker names the influences that differ from the client's with
// Mismatch (CACHE-INV-004).
#pragma once

#include "engine/execute.hpp"
#include "ident/fingerprint.hpp"
#include "ident/nix.hpp"

#include "scheduler.pb.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::dist {

namespace pb = ::jolt::scheduler::v1;

// A dependency artifact a job reads (JobExecution.dependencies, DIST-003).
struct DependencyArtifact {
    ident::Digest producer{};  // the producing job's fingerprint
    ident::Digest tree{};      // the artifact's tree in the shared cache
    std::string staged_at;     // under deps: <config>/<task>/<artifact> (CXX-001)
    std::optional<std::uint64_t> job_id;  // the cluster job of the build that produces it, if it isn't a hit
    bool operator==(const DependencyArtifact&) const = default;
};

// A host program its commands may use (JobExecution.host_programs,
// DSL-015): its dirs as the client evaluated its definition, with switch
// applied (DSL-013) and entries as written; empty for a builtin host
// program, whose definition the worker has.
struct HostProgram {
    std::string name;
    std::vector<std::string> dirs;
    std::string path = {};  // where it is, if not on PATH (DSL-046)
    bool operator==(const HostProgram&) const = default;
};

// A workspace file or directory of a dependency artifact that is staged by
// name (JobExecution.staged_by_name, CXX-001): at its workspace path in the
// input tree, and also at deps/<staged_at>.
struct StagedByName {
    std::string workspace_path;
    std::string staged_at;  // <config>/<task>/<artifact>/<path>
    bool operator==(const StagedByName&) const = default;
};

// What staging and running a job need beyond its influences
// (JobExecution): the parts of the client's RunRequest and DeclaredJob that
// fingerprints don't cover.
struct Execution {
    ident::Digest input_tree{};  // DIST-003
    std::vector<DependencyArtifact> dependencies;
    std::string task_dir;        // CXX-001
    std::vector<std::pair<std::string, std::size_t>> steps;  // CMAKE-001
    std::vector<HostProgram> host_programs;                  // DSL-015
    std::vector<std::string> tools;                          // DSL-008
    std::map<std::string, engine::ToolFiles> tool_files;
    std::map<std::string, dsl::Value> fields;  // a primitive's (CXX-004)
    std::string language;
    dsl::Resources resources;                  // DSL-014
    std::optional<engine::TaskToolchain> task_toolchain;  // DSL-016
    // By the producer of the executable (DSL-034).
    std::map<std::string, engine::RunToolchain> run_toolchains;
    std::vector<engine::ExportedEnv> exported_env;        // DSL-016
    // The system libraries the job's task instance sees (DSL-018,
    // PKGCONFIG-002): those with libs, for a link, and those described by a
    // pkg-config module, by name, for the jobs of a kind that
    // UsesSyslibModules.
    std::map<std::string, std::vector<std::string>> syslibs;
    engine::SyslibModules syslib_modules;  // in dependency order
    std::vector<StagedByName> staged_by_name;  // CXX-001
};

// A JobDescription as the engine sees it.
struct Description {
    std::string name;           // as ENGINE-006 shows it
    std::string task_instance;  // ENGINE-002
    std::string configuration;  // DSL-005
    std::string os, arch;       // its execution platform (DIST-001)
    ident::Digest fingerprint{};  // or, for a compile, its base fingerprint (IDENT-002)
    bool is_compile = false;
    ident::JobInfluences influences;
    Execution execution;
    // The producing jobs its influences name by client job id (IDENT-002,
    // CMAKE-002), with their fingerprints (JobDescription.producers).
    std::map<std::string, ident::Digest> producers;
    // The identity of the build's Nix environment, if the job needs it
    // (JobDescription.nix_environment, DIST-005).
    std::optional<ident::Digest> nix_environment;
    // Whether its toolchain is the Nix toolchain of that environment
    // (CXX-005), which the client computed, not one the scheduler chose
    // (JobDescription.nix_toolchain, DIST-005).
    bool nix_toolchain = false;
    // For a job of a configuration with a root (SANDBOX-008): the image
    // artifact it runs in, among its dependencies too, and the digest of
    // the image's manifest (JobDescription.root and root_digest). Placed by
    // its execution platform only; the worker unpacks the image and finds
    // the toolchain and host programs inside it.
    std::optional<DependencyArtifact> root;
    std::string root_digest;  // sha256:<hex>
    // With root, the C/C++ toolchain the client found inside the image, if
    // the job has one (JobDescription.root_toolchain).
    std::optional<engine::RootDrivers> root_toolchain;
    // The identities the scheduler chose of the toolchains the job uses,
    // each of which the worker it is assigned to offers
    // (JobDescription.toolchains, DIST-001), as RunResult.toolchains lists
    // them: its C/C++, go and rust toolchains', and a cross-compiling rust
    // job's host configuration's C/C++ toolchain's, in no particular order.
    std::vector<ident::Digest> toolchains;
    // A cxx.tidy job's clang-tidy identity, the one the scheduler chose
    // (JobDescription.clang_tidy, CXX-010 rule 12); none for a toolchain a
    // task provides, the environment's Nix toolchain or one inside an image.
    std::optional<ident::Digest> clang_tidy;
    // The outputs of the job that form a part of each session artifact
    // (JobDescription.session_artifacts, ENGINE-016 rule 5): the worker
    // uploads them once the job ends, whether it succeeded or failed.
    struct SessionPart {
        std::string artifact;
        std::vector<std::string> paths;  // relative to ${out}; a directory ends with "/"
    };
    std::vector<SessionPart> session_artifacts;
    // The job's keep_going and after_failure (JobDescription.keep_going and
    // after_failure, ENGINE-018 rule 11), outside the fingerprint: the
    // scheduler spares the jobs a failure of task_instance spares, and
    // assigns an after_failure job once its dependencies have ended.
    bool keep_going = false;
    bool after_failure = false;
    // A check job (JobDescription.failure_fails_nothing, DSL-044 rule 7),
    // outside the fingerprint: its failure doesn't stop the scheduling of
    // the build's other jobs.
    bool failure_fails_nothing = false;
    // Whether the job's build audits (JobDescription.audit, SANDBOX-011
    // rule 6), outside the fingerprint: whoever runs the job checks it for
    // sandbox violations exactly when it is set.
    bool audit = false;
    // The hosts of a download job's URLs for which the client has a
    // credential (JobDescription.credential_hosts, DOWNLOAD-003 rule 7),
    // outside the fingerprint: the scheduler assigns it only where each is
    // offered as "credential.<host>". Never a value.
    std::vector<std::string> credential_hosts;
};

// The execution part of what the client's executor receives for a job;
// req.job must be set. Its host programs' dirs are empty: the client sets
// them from their definitions (engine::Executor::HostDirs). For a job of an
// included workspace (DSL-022), its workspace paths are relative to that
// workspace, as its influences name them.
Execution ExecutionOf(const engine::RunRequest& req);
// The producers of req that its influences name by job id: a compile's
// generated candidate headers ("<job id>:<path>", IDENT-002), the files of
// a configure job's artifact that a cmake.edge job reads, and the srcdir
// and configure jobs whose files a depfile edge's candidate summary hashes
// (CMAKE-002).
std::map<std::string, ident::Digest> ProducersNamed(const engine::RunRequest& req, const ident::JobInfluences& inf);
// Sets the parts of a declared job and a run request that an execution
// describes, for the executor of the worker that runs it.
void ApplyExecution(const Execution& e, dsl::DeclaredJob& job, engine::RunRequest& req);

pb::Value ToWire(const dsl::Value& v);
std::variant<dsl::Value, std::string> FromWire(const pb::Value& v);

pb::JobInfluences ToWire(const ident::JobInfluences& j);
// An error names the field that isn't valid, such as a digest that isn't
// 32 bytes.
std::variant<ident::JobInfluences, std::string> FromWire(const pb::JobInfluences& j);

pb::JobExecution ToWire(const Execution& e);
std::variant<Execution, std::string> FromWire(const pb::JobExecution& e);

pb::JobDescription ToWire(const Description& d);
std::variant<Description, std::string> FromWire(const pb::JobDescription& d);

// The build's exported Nix environment (OpenBuild.nix_environment,
// Assign.nix_environment, DIST-005).
pb::NixEnvironment ToWire(const ident::NixEnvironment& e);
std::variant<ident::NixEnvironment, std::string> FromWire(const pb::NixEnvironment& e);

// The influences that differ between the client's description and what
// the worker staged, for AttemptResult.mismatch (CACHE-INV-004).
gopp::slice<gopp::ptr<pb::InfluenceDiff>> Mismatch(const ident::JobInfluences& client, const ident::JobInfluences& worker);

// "No message is larger than 16 MiB; senders batch below it" (DIST-004,
// contracts/scheduler.proto).
inline constexpr std::size_t MaxMessageBytes = 16u << 20;
// The bytes an element of len bytes adds to a message's encoding in a
// field of number below 16 (a tag byte, its length, the element), or that
// a message of len bytes adds in such a field.
std::size_t FieldSize(std::size_t len);
// A heartbeat as WorkerEvents of at most limit bytes each: its digests and
// store paths spread over as many heartbeats as they need, each with the
// same free CPUs and memory (DIST-003, DIST-004).
std::vector<pb::WorkerEvent> SplitHeartbeat(const pb::Heartbeat& h, std::size_t limit = MaxMessageBytes);

// The derivations and input sources of a Nix environment as batches of at
// most limit bytes each (ClientEvent.nix_derivations,
// WorkerCommand.nix_derivations, DIST-005), in their order; the caller
// leaves room in limit for what wraps a batch. An error names one that
// doesn't fit in a batch alone.
std::variant<std::vector<pb::NixDerivations>, std::string> SplitNixDerivations(const pb::NixEnvironment& e, std::size_t limit);
// The most a batch holds: room is left for what wraps it in a ClientEvent
// (seq, tags and lengths) or a WorkerCommand (the environment's identity).
inline constexpr std::size_t NixBatchLimit = MaxMessageBytes - 64;
// Adds a batch's derivations and input sources to an environment.
void AddNixDerivations(pb::NixEnvironment& e, const pb::NixDerivations& batch);
// A copy of an environment without its derivations and input sources.
gopp::ptr<pb::NixEnvironment> WithoutNixDerivations(const pb::NixEnvironment& e);

}  // namespace jolt::dist
