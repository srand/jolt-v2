// The primitives of the Kubernetes rules (K8S-001 to K8S-006):
//
//   k8s.manifests   rule.k8s.manifests: Jolt splits YAML files into their
//                   documents and publishes them as one stream
//   k8s.images      rule.k8s.images: Jolt pins the images that manifests
//                   name to the digests of the images of the dependencies
//   k8s.validate    rule.k8s.validate: Jolt validates manifests against
//                   OpenAPI v3 schemas and CustomResourceDefinitions
//   helm.template   rule.helm.template: runs the host program helm in its
//                   sandbox; its standard output is the manifests
//   kustomize.build rule.kustomize.build: runs the host program kustomize
//                   in its sandbox; its standard output is the manifests
//   helm.pull       rule.helm.pull, and the dependencies of a chart's
//                   jolt.helm.lock: Jolt fetches a chart pinned by digest
//
// The jobs Jolt performs itself run no command and no sandbox, as http
// jobs (DOWNLOAD-001); helm.template and kustomize.build run their host
// program without network (SANDBOX-001).
#pragma once

#include "cxx/primitives.hpp"

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::k8s {

// One of the kinds above.
bool IsPrimitive(const std::string& kind);
// k8s.manifests, k8s.images, k8s.validate and helm.pull.
bool RunsNoCommand(const std::string& kind);
// helm.template and kustomize.build, whose standard output is the
// manifests and which use no toolchain.
bool RunsHost(const std::string& kind);

const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// The command, inputs and outputs of a job of the kind; an error for
// fields it can't run with.
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The manifests stream a job of the task publishes: <task>.yaml.
std::string ManifestsFile(const std::string& task);

// The field of a k8s.images job that Jolt adds with the images of the
// task's direct dependencies (K8S-004 rule 2): a list of maps with task,
// refs (list), pulled (bool), image and digest (the path of the file that
// holds the digest).
inline constexpr const char* ImagesField = "images";
// The field of a helm.template job that Jolt adds with what it stages in
// its copy of the chart (K8S-005 rule 8): a map from a path below the
// chart, charts/<name>-<version>.tgz or charts/<name>/ for a directory, to
// the file or directory placed there.
inline constexpr const char* StagedField = "staged";
// For each directory of StagedField (a key that ends with "/"), the
// workspace directory of the file:// chart staged there.
inline constexpr const char* StagedDirsField = "staged_dirs";
// Where a helm.template job with staged charts has its copy of the chart,
// below its ${tmp}.
inline constexpr const char* ChartCopy = "chart";

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;
    std::string message;
};

// What a check reads of the workspace: whether a workspace path is a file
// or a directory, and the names of the entries of a directory.
struct Workspace {
    std::function<bool(const std::string&)> is_file;
    std::function<bool(const std::string&)> is_dir;
    std::function<std::vector<std::string>(const std::string&)> entries;
};

// The evaluation errors of a job's fields (K8S-001 rule 7, K8S-002 rule
// 8, K8S-003 rule 7, K8S-005 rule 10, K8S-006 rule 8), each naming the
// task and, by names, the param.
std::optional<FieldError> Check(const std::string& kind, const cxx::FieldValues& fields, const std::string& task,
                                const std::function<std::string(const std::string&)>& names, const Workspace& ws);

// The helm.pull job of a chart pinned by a lock's entry or a
// rule.helm.pull: its fields.
cxx::FieldValues PullFields(const std::string& chart, const std::string& version, const std::string& digest);
// Its outputs: <name>-<version>.tgz, then chart/, the chart unpacked.
std::vector<std::string> PullOutputs(const std::string& chart, const std::string& version);

// Whether a kustomization file is in a directory's entries.
bool HasKustomization(const std::vector<std::string>& entries);

}  // namespace jolt::k8s
