// The primitive oci.build (DOCKER-001, ADR-0018): Jolt assembles a
// container image from a Dockerfile itself, without a container runtime,
// daemon or command. It executes FROM, COPY, ADD and the instructions that
// set the image's configuration, writing each COPY and ADD as one layer
// with sorted entries and every time 0, so that the same inputs give the
// same digest on any machine. RUN isn't supported yet.
#pragma once

#include "cxx/primitives.hpp"
#include "oci/oci.hpp"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace jolt::oci {

// Its fields, typed like params. Jolt adds the field froms, a map from
// each image name a dependency provides to its archive.
const std::vector<cxx::FieldDecl>& BuildFields();

// An oci.build job's fields, checked.
struct BuildJob {
    bool text = false;       // source is the Dockerfile's text
    std::string source;      // the text, or the Dockerfile's workspace path
    std::string context;     // the context's workspace path, "" for the root
    std::map<std::string, std::string> buildargs, labels, annotations;
    std::string target;
    std::string platform;
    std::vector<std::string> tags;  // the task's name if not given
    std::string compression;        // none, gz, bz2, xz, zst or lz4
    bool extract = false;
    std::map<std::string, dsl::Value> froms;  // image name -> its archive
    // The stage the job builds, and the results of the stages it reads, by
    // index; Jolt adds them as the fields stage and stage_inputs. Without
    // a stage, the job builds every stage the target needs.
    std::optional<std::size_t> stage;
    std::map<std::size_t, dsl::Value> stage_inputs;
};

// Whether a workspace path is a file, or a directory.
struct WorkspaceFiles {
    std::function<bool(const std::string&)> is_file;
    std::function<bool(const std::string&)> is_dir;
};

// The job the fields describe, or the first field that can't be used, in
// a message naming the task. taskDir is the task's recipe directory;
// platform the configuration's <os>/<arch>; tagsGiven whether the task set
// tags, so that an empty list is an error rather than the default.
std::variant<BuildJob, FieldError> CheckBuild(const cxx::FieldValues& fields, const std::string& task, const std::string& taskDir,
                                              const std::string& platform, bool tagsGiven, const WorkspaceFiles& files,
                                              const std::function<std::string(const std::string&)>& names = {});

// A Dockerfile's error: its line (0 if none) and what is wrong.
struct DockerfileError {
    int line = 0;
    std::string message;
};

// One instruction of a Dockerfile.
struct Instruction {
    int line = 0;
    std::string keyword;  // upper case
    std::string args;     // continuation lines joined
};

struct Stage {
    int line = 0;
    std::string from;  // as written, before substitution
    std::string name;  // after AS, lower case
    std::vector<Instruction> instructions;
};

// What a Dockerfile builds: its stages, those built in order (the target
// last), the dependency images they use and the sources their COPY and ADD
// instructions read from the context.
struct Plan {
    std::vector<Instruction> global_args;  // ARG before the first FROM
    std::vector<Stage> stages;
    std::vector<std::size_t> built;
    std::vector<std::string> images;
    struct Source {
        int line = 0;
        std::string pattern;  // relative to the context
        std::size_t stage = 0;
    };
    std::vector<Source> sources;
    // Each built stage's dependency images, and the stages it reads (FROM
    // and COPY --from).
    std::map<std::size_t, std::vector<std::string>> stage_images;
    std::map<std::size_t, std::vector<std::size_t>> stage_deps;
    std::size_t target = 0;
};

// A stage's name, or else its position.
std::string StageLabel(const Plan& plan, std::size_t stage);

// The plan of text for job, whose dependencies provide images; an error
// names the line: a FROM that names what nothing provides, RUN, an
// instruction or flag that isn't supported.
std::variant<Plan, DockerfileError> PlanBuild(const std::string& text, const BuildJob& job, const std::set<std::string>& images);

// The files of the context that the plan's sources read, as paths
// relative to the context, sorted, from listing (every file below the
// context, relative to it, sorted); an error names the line of a source
// that matches nothing.
// With stage, only the sources of that stage.
std::variant<std::vector<std::string>, DockerfileError> ContextFiles(const Plan& plan, const std::vector<std::string>& listing,
                                                                     std::optional<std::size_t> stage = std::nullopt);

// Its outputs, relative to ${out}: for the target stage, the archive
// <task>.oci.tar (with .gz when compressed) or the directory rootfs/, then
// <task>.digest; for another stage, its result stage-<label>.oci.stage, an
// OCI image archive the stages that read it read.
std::vector<std::string> BuildOutputs(const std::string& task, const BuildJob& job, const Plan& plan);

// The command of a job, which runs none: its inputs and outputs. ctx gives
// the Dockerfile's text and the files below the context.
std::variant<cxx::Command, std::string> TranslateBuild(const cxx::FieldValues& fields, const cxx::Context& ctx);

// What a build reads besides the plan.
struct BuildInput {
    std::string context;  // the context directory
    std::map<std::string, std::string> bases;  // image name -> its archive, for the images the plan uses
    std::map<std::size_t, std::string> stages;  // the results of the stages the job's stage reads
    std::string tmp;       // scratch space
    std::string out;       // where its outputs go
    // The job's outputs, as BuildOutputs gave them when it was declared:
    // their names carry the task's, which a worker doesn't know (DIST-001).
    std::vector<std::string> outputs;
};

// Assembles the image: writes the archive (or rootfs/) and the digest
// file into in.out, and returns the files written, relative to in.out, or
// an error naming the Dockerfile's line.
std::variant<std::vector<std::string>, DockerfileError> Build(const BuildJob& job, const Plan& plan, const BuildInput& in);

// An image unpacked as the root file system that a configuration's jobs
// run in (SANDBOX-008).
struct RootFs {
    std::string digest;               // of its image manifest
    std::string os, arch, variant;    // its config's platform
    std::vector<std::pair<std::string, std::string>> env;  // its config's Env, in order
    std::string rootfs;               // the directory its layers are applied in
};

// Unpacks the image of an OCI image archive into dir, which doesn't exist
// yet: its layers applied in order in dir/rootfs, with whiteouts, as
// rule.oci.build's extract applies them (DOCKER-001), and its config in
// dir/config.json. The manifest's digest must be digest, and the config's
// and every layer's digest the manifest's; links' absolute targets are
// rewritten as relative (CACHE-004), so that the root is read through them
// on the machine as in the job. tmp is scratch space. An error names the
// archive, or the layer and what is wrong.
std::variant<RootFs, std::string> UnpackRootFs(const std::string& archive, const std::string& digest, const std::string& dir,
                                               const std::string& tmp);

// The root file system UnpackRootFs left in dir, from its config.
std::variant<RootFs, std::string> ReadRootFs(const std::string& dir, const std::string& digest);

}  // namespace jolt::oci
