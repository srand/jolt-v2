// A cluster job as a worker's local executor runs it (DIST-001, ADR-0006):
// the declared job, configuration and run request rebuilt from the job's
// description, with no recipe to evaluate, so that the executor stages,
// fingerprints and runs it as it would the client's own job, and the
// fingerprint it computes can be compared with the client's
// (CACHE-INV-004).
//
// Producers: the description names producing jobs by fingerprint
// (GeneratedInput, Arg, DependencyArtifact), and the executor by job id;
// the worker names each producer by the hex of its fingerprint. Values of
// the job's execution (tool files, exported environment, a task's
// toolchain, a primitive's fields) and a compile's generated candidate
// headers name producers by the client's job id, which the description
// doesn't map to a fingerprint (see the open question in
// requirements/verification/traceability.yaml, DIST-002): a job that names
// a producer the worker can't map fails with an error naming it.
#pragma once

#include "dist/wire.hpp"
#include "dsl/config.hpp"
#include "dsl/rules.hpp"
#include "engine/execute.hpp"

#include <memory>
#include <string>
#include <variant>

namespace jolt::dist {

struct WorkerJob {
    dsl::DeclaredJob job;
    dsl::Config config;
    engine::RunRequest req;  // req.job and req.config point at job and config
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
void StageDependency(engine::RunRequest& req, const DependencyArtifact& dep, const std::vector<std::string>& files);

}  // namespace jolt::dist
