// A cluster job as a worker's local executor runs it (DIST-001, ADR-0006):
// the declared job, configuration and run request rebuilt from the job's
// description, with no recipe to evaluate, so that the executor stages,
// fingerprints and runs it as it would the client's own job, and the
// fingerprint it computes can be compared with the client's
// (CACHE-INV-004).
//
// Producers: the description names producing jobs by fingerprint
// (GeneratedInput, Arg, DependencyArtifact, and the hex of a fingerprint in
// the values of its execution), and the executor by job id. A compile's
// generated candidate headers ("<job id>:<path>", IDENT-002) and a
// cmake.edge job's candidates (CMAKE-002) name them by the client's job
// id, which JobDescription.producers maps to a fingerprint: the worker
// names each producer by that job id, so that those keys and the
// fingerprints are the client's, and producers the map doesn't name by the
// hex of their fingerprints. A job that names a producer the worker can't
// map fails with an error naming it.
#pragma once

#include "dist/wire.hpp"
#include "dsl/config.hpp"
#include "dsl/rules.hpp"
#include "engine/execute.hpp"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace jolt::dist {

struct WorkerJob {
    dsl::DeclaredJob job;
    dsl::Config config;
    engine::RunRequest req;  // req.job and req.config point at job and config
    // The client's job id of a producer, by the hex of its fingerprint,
    // where JobDescription.producers names exactly one.
    std::map<std::string, std::string> names;
    // The name of the producer of fingerprint fp in req: its job id, or the
    // hex of fp, which is then added to req.producers.
    std::string Producer(const ident::Digest& fp);
};

// The job of a description, run with the installed toolchain of kind
// toolchain_kind (gcc or clang; empty for a task's toolchain). req.staged
// isn't set: it depends on the dependency artifacts' files (StageDeps).
std::variant<std::unique_ptr<WorkerJob>, std::string> PrepareJob(const Description& d, const std::string& toolchain_kind);

// Where the files of a dependency artifact are staged, as the client
// describes it: one DependencyArtifact per producer at staged_at = the hex
// of its fingerprint (deps/<fingerprint>, the executor's default), and one
// per location where its files are staged by name
// (deps/<config>/<task>/<artifact>, CXX-001), at which each of its files
// is staged, by StagedKey of the producer and the file's path.
void StageDependency(WorkerJob& w, const DependencyArtifact& dep, const std::vector<std::string>& files);

// Which of the C/C++ toolchains a description lists (cxx, their
// identities, from JobDescription.toolchains, in no particular order,
// DIST-001) is the configuration's, which links the program, and which the
// host configuration's, which links the build scripts of a rust job that
// cross-compiles (RUST-001 rule 8); indexes into cxx. For a rust job, rust
// its rust toolchain's identity, the assignment whose combination with the
// rust toolchain for the job's target (its --target= argument) is the
// job's toolchain identity (influences.toolchain, ident::RustJobIdentity):
// with two listed, either may be either; with one, it is the
// configuration's, both, or the host configuration's alone. Otherwise, or
// if none matches, the first is the configuration's and a second the host
// configuration's. Without config_listed (the configuration's C/C++
// toolchain is a task's, DSL-016, or the build's Nix toolchain, DIST-005,
// neither listed) the one listed is the host configuration's.
struct CxxRoles {
    std::optional<std::size_t> config, host;
};
CxxRoles CxxToolchainRoles(const Description& d, const std::vector<ident::Digest>& cxx, const std::optional<ident::Digest>& rust,
                           bool config_listed);

}  // namespace jolt::dist
