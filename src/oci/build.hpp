// The primitive oci.build (DOCKER-001, ADR-0018): Jolt assembles a
// container image from a Dockerfile itself, without a container runtime,
// daemon or command. It executes FROM, COPY, ADD and the instructions that
// set the image's configuration, writing each COPY and ADD as one layer
// with sorted entries and every time 0, so that the same inputs give the
// same digest on any machine. Each RUN step is a job of its own, oci.run
// (DOCKER-004, ADR-0022), which runs its command in Jolt's sandbox on the
// stage's file system as it is before the step and gives the step's layer;
// the stage's oci.build job assembles the layers in the Dockerfile's order.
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
    // A context in a dependency's artifact or a job's output, as t.dir of
    // t = use rule.tree (DOCKER-001 rule 1): the path, with its producer;
    // context is then "". Its files are known when the job runs.
    dsl::Value context_output;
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
    // An oci.run job's step: the index of its RUN among the stage's
    // instructions (the field run), and the layers of the stage's earlier
    // RUN steps, by their instructions' indexes (run_layers); the stage's
    // oci.build job has every RUN step's layer in run_layers (DOCKER-004).
    std::optional<std::size_t> run;
    std::map<std::size_t, dsl::Value> run_layers;
    // Whether the target stage's own layers are merged into one (DOCKER-005).
    bool squash = false;
    // The ONBUILD triggers of the images froms names, by image name, as
    // the dependency that builds one declares them (the field onbuild,
    // which Jolt adds, DOCKER-005): they run right after a FROM naming it.
    std::map<std::string, std::vector<std::string>> onbuild;
    // DOCKER-006: the configuration's platform, which BUILDPLATFORM names
    // (Jolt adds the field build_platform); the platforms of an index; for
    // the job that assembles the index, each platform's image (the field
    // index); and whether the job builds one platform's image of an index
    // (index_member), which it writes as image-<platform>.oci.image.
    std::string build_platform;
    std::vector<std::string> platforms;
    std::vector<std::pair<std::string, dsl::Value>> index;
    bool index_member = false;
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

// A here-document of an instruction (DOCKER-005): <<NAME or <<-NAME, and
// the lines up to NAME.
struct Heredoc {
    std::string name;
    std::string body;     // its lines, each ending with a newline; <<- strips their leading tabs
    bool expand = true;   // false when the name is quoted: no variables are expanded
};

// One instruction of a Dockerfile.
struct Instruction {
    int line = 0;
    std::string keyword;  // upper case
    std::string args;     // continuation lines joined
    std::vector<Heredoc> heredocs;  // RUN, COPY and ADD
    bool trigger = false;  // an ONBUILD trigger of the stage's base, run after its FROM
};

// What a fingerprint covers of an instruction: its keyword, args and
// here-documents.
std::vector<std::string> InstructionText(const Instruction& ins);

// A mount of a RUN step (DOCKER-004 rule 7).
struct RunMount {
    std::string type;    // bind, tmpfs, secret or cache
    std::string target;  // absolute in the image; "" for a secret given only as env
    std::string from;    // bind: "" for the context, else a stage or an image
    std::string source;  // bind: below from; "." by default
    bool rw = false;     // bind: writable, its writes discarded
    std::string size;    // tmpfs: as mount(8)'s size=, "" for the default
    std::string id;      // secret, cache (the target by default)
    std::string env;     // secret: the variable that holds its value
    bool required = false;           // secret
    std::string sharing = "shared";  // cache: shared, private or locked
    std::optional<int> mode, uid, gid;  // cache
};

// A RUN instruction, parsed: its flags and its command, the exec form's
// argv or the shell form's text, which the SHELL in effect runs.
struct RunStep {
    std::vector<RunMount> mounts;
    std::string network;  // "", "default" or "none"
    bool exec = false;
    std::vector<std::string> argv;
    std::string script;
};

// The RUN instruction's args, with variables in its flags expanded from
// vars; or why it can't be run, naming the flag, option or mount type.
// With here-documents, a shell-form command that is only <<NAME is the
// document's text; otherwise the documents follow the command, for the
// shell to read.
std::variant<RunStep, std::string> ParseRun(const std::string& args, const std::map<std::string, std::string>& vars,
                                            const std::vector<Heredoc>& heredocs = {});

struct Stage {
    int line = 0;
    std::string from;  // as written, before substitution
    std::string name;  // after AS, lower case
    std::vector<Instruction> instructions;
    std::string platform;  // FROM --platform's, else the job's (DOCKER-006)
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
        std::size_t index = 0;  // the instruction's, in its stage
        bool mount = false;     // a RUN step's bind mount, which only its oci.run job reads
        std::vector<std::string> exclude;  // COPY and ADD --exclude (DOCKER-005)
    };
    std::vector<Source> sources;
    // Each RUN step of a built stage, in order (DOCKER-004): its stage,
    // instruction and line, the secrets it mounts, and the stages and images
    // it reads (its stage's FROM, the COPY --from before it and its mounts').
    struct Run {
        std::size_t stage = 0;
        std::size_t index = 0;
        int line = 0;
        std::vector<std::string> secrets;
        std::vector<std::size_t> stages;
        std::vector<std::string> images;
    };
    std::vector<Run> runs;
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
// With stage, only the sources of that stage; with step, the index of a RUN
// of it, only the COPY and ADD sources before it and the step's own bind
// mounts' (its oci.run job's, DOCKER-004). Without step, no bind mount's.
std::variant<std::vector<std::string>, DockerfileError> ContextFiles(const Plan& plan, const std::vector<std::string>& listing,
                                                                     std::optional<std::size_t> stage = std::nullopt,
                                                                     std::optional<std::size_t> step = std::nullopt);

// The .dockerignore file that applies to job, as a workspace path, if
// there is one: <Dockerfile>.dockerignore next to its Dockerfile, else
// .dockerignore at its context's root (DOCKER-005).
std::optional<std::string> IgnoreFile(const BuildJob& job, const std::function<bool(const std::string&)>& isFile);

// The paths of listing (relative to the context) that the .dockerignore
// patterns in text don't exclude, in order: patterns with *, ?, ** and !
// exceptions, the last matching one deciding; one that matches a directory
// excludes what is below it.
std::vector<std::string> Unignored(const std::vector<std::string>& listing, const std::string& text);

// Whether a .dockerignore or --exclude pattern matches path, both relative
// and cleaned, or a directory above it.
bool IgnorePatternMatches(const std::string& pattern, const std::string& path);

// The ONBUILD triggers that the target stage records in the image, as
// written after ONBUILD (DOCKER-005).
std::vector<std::string> OnBuildTriggers(const Plan& plan);

// The RUN step of a stage at an instruction index, if there is one.
const Plan::Run* RunAt(const Plan& plan, std::size_t stage, std::size_t index);

// A platform as a part of a name: linux/arm64/v8 as linux-arm64-v8.
std::string PlatformLabel(const std::string& platform);

// Writes the image index of the images in.index names (DOCKER-006): an
// OCI image archive and the digest file, the outputs of the job, from each
// platform's image archive, in the order of platforms.
std::variant<std::vector<std::string>, DockerfileError> BuildIndex(const BuildJob& job, const std::map<std::string, std::string>& archives,
                                                                   const std::string& tmp, const std::string& out,
                                                                   const std::vector<std::string>& outputs);

// An oci.run job's output, relative to ${out}: the step's layer, an
// uncompressed tar.
std::string RunOutput(const Plan& plan, const Plan::Run& run);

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
    // The layers of the stage's RUN steps, by their instructions' indexes
    // (DOCKER-004): those before an oci.run job's step, every one for the
    // stage's oci.build job.
    std::map<std::size_t, std::string> runs;
    // The .dockerignore patterns, "" if there is none (DOCKER-005).
    std::string ignore;
    // Fetches an ADD's URL into file, checking its SHA-256 (hexadecimal);
    // an error names the URL (DOCKER-005, DOWNLOAD-001).
    std::function<std::optional<std::string>(const std::string& url, const std::string& sha256, const std::string& file)> fetch;
    // Checks a git repository out at a commit into dir, which doesn't exist,
    // with its .git directory if keepGitDir (DOCKER-005, DOWNLOAD-002).
    std::function<std::optional<std::string>(const std::string& url, const std::string& commit, bool keepGitDir, const std::string& dir)> checkout;
};

// Assembles the image: writes the archive (or rootfs/) and the digest
// file into in.out, and returns the files written, relative to in.out, or
// an error naming the Dockerfile's line.
std::variant<std::vector<std::string>, DockerfileError> Build(const BuildJob& job, const Plan& plan, const BuildInput& in);

// The stage's state before a RUN step (DOCKER-004): its layers, in order,
// and what the step's command sees of the configuration.
struct StepState {
    std::vector<std::string> layers;  // tar files, gzip-compressed or not
    std::vector<std::pair<std::string, std::string>> env;  // ENV, then the ARGs ENV doesn't set
    std::string workdir;              // "/" if unset
    std::string user;                 // as USER wrote it; "" for root
    std::vector<std::string> shell;   // SHELL, ["/bin/sh", "-c"] by default
    RunStep step;                     // the RUN instruction
    // The layers of the stages and images its bind mounts read, by the
    // name a mount's from gives.
    std::map<std::string, std::vector<std::string>> mounted;
};

// What the stage of an oci.run job is before its step, from its base image,
// its earlier instructions and the layers of its earlier RUN steps
// (in.runs); in.outputs isn't used.
std::variant<StepState, DockerfileError> PrepareStep(const BuildJob& job, const Plan& plan, const BuildInput& in);

// The variables in effect for a RUN step whose fingerprint they are part
// of: the build args its stage's ARGs and the global ARGs declare, with
// their values (DOCKER-004 rule 8).
std::vector<std::pair<std::string, std::string>> StepArgs(const BuildJob& job, const Plan& plan, std::size_t stage, std::size_t index);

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
// archive, or the layer and what is wrong. From an image index
// (DOCKER-006), the image of platform, whose digest the root has; digest
// is then the index's or that image's.
std::variant<RootFs, std::string> UnpackRootFs(const std::string& archive, const std::string& digest, const std::string& dir,
                                               const std::string& tmp, const std::string& platform = "");

// The root file system UnpackRootFs left in dir, from its config.
std::variant<RootFs, std::string> ReadRootFs(const std::string& dir, const std::string& digest);

}  // namespace jolt::oci
