// Fingerprinting, looking up and executing the jobs rules declare
// (IDENT-001, ENGINE-004, ENGINE-005, ENGINE-006), on the client's machine.
#pragma once

#include "cache/local.hpp"
#include "cmake/native.hpp"
#include "engine/client_work.hpp"
#include "engine/cpus.hpp"
#include "engine/machine.hpp"
#include "engine/shared_map.hpp"
#include "engine/terminal.hpp"
#include "engine/whole_dirs.hpp"
#include "dsl/config.hpp"
#include "dsl/rules.hpp"
#include "dsl/task.hpp"
#include "oci/build.hpp"
#include "oci/oci.hpp"
#include "download/download.hpp"
#include "download/git.hpp"
#include "files/files.hpp"
#include "ident/fingerprint.hpp"
#include "ident/go.hpp"
#include "ident/msvc.hpp"
#include "ident/perl.hpp"
#include "ident/python.hpp"
#include "ident/rust.hpp"
#include "ident/zig.hpp"
#include "ident/dotnet.hpp"
#include "ident/java.hpp"
#include "ident/node.hpp"
#include "ident/nix.hpp"
#include "pkgconfig/pkgconfig.hpp"
#include "sandbox/sandbox.hpp"
#include "sbom/sbom.hpp"

#include <gopp/context.hpp>
#include <gopp/sync.hpp>

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <unordered_map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::keep {
class Store;
}

namespace jolt::engine {

// What is kept of a compile's fingerprint (IDENT-004): the fingerprint, the
// base fingerprint and the include record that gave it, and which file held
// that record first.
struct KeptFingerprint {
    ident::Digest base{};
    ident::Digest fingerprint{};
    ident::Digest record{};
    cache::LocalCache::RecordsMark mark;
    bool operator==(const KeptFingerprint&) const = default;
};
// A task instance's kept fingerprints, in one file of the local cache: for
// each of its jobs by name, those of at most MostKeptFingerprints keys, the
// most recently used first (rule 9).
inline constexpr std::size_t MostKeptFingerprints = 4;
using KeptFingerprints = std::map<std::string, std::vector<std::pair<ident::Digest, KeptFingerprint>>>;
// Nothing if none are kept, or what is there can't be read.
std::optional<KeptFingerprints> ReadKeptFingerprints(const keep::Store& store, const std::string& instance);
void WriteKeptFingerprints(const keep::Store& store, const std::string& instance, const KeptFingerprints& kept);
// The file they are in.
std::string KeptFingerprintsFile(const keep::Store& store, const std::string& instance);

// One thing that computing a job's fingerprint read of the machine, with
// the answer it got (IDENT-005 rule 2): an option of the command, a
// variable of the client's environment, the identity of a configuration's
// toolchain, a system library of it, a workspace file's content, or the
// fingerprint of a job of another task instance.
struct KeptRead {
    enum class Kind : std::uint8_t { option, variable, toolchain, syslib, file, producer };
    Kind kind = Kind::option;
    // The option, the variable's name, the configuration's name, the
    // library's name after the configuration's and a newline, the file's
    // path in the workspace, or the job's id after its task instance's
    // name and a newline.
    std::string what;
    ident::Digest answer{};
    bool operator==(const KeptRead&) const = default;
    auto operator<=>(const KeptRead&) const = default;
};
// The answer of a read that found nothing: an unset variable, a missing
// file.
inline constexpr ident::Digest NoAnswer{};

// What one computation of a job's fingerprint read (IDENT-005): filled in
// by Executor::Run for the request that names it.
struct ReadTrace {
    std::vector<KeptRead> reads;
    // For a compile: the hash of its candidate headers' paths and contents
    // (IDENT-004 rule 2).
    std::optional<ident::Digest> candidates;
    // It read something that rule 2 doesn't name (rule 7): what, for the
    // first such read.
    std::string unsupported;
    void Note(KeptRead::Kind kind, std::string what, const ident::Digest& answer) { reads.push_back(KeptRead{kind, std::move(what), answer}); }
    void Unsupported(std::string_view what) {
        if (unsupported.empty()) unsupported = std::string(what);
    }
};

// A task instance's kept fingerprints (IDENT-005): those of all its jobs,
// in the order its evaluation declares them, with the record of what
// computing them read.
struct InstanceJobFingerprint {
    std::string id;    // the job's id
    std::string name;  // as the build's output names it
    ident::Digest fingerprint{};
    // For a compile: the hash of its candidate headers (rule 2 b), and the
    // include record its fingerprint came from (rule 8).
    std::optional<ident::Digest> candidates;
    std::optional<KeptFingerprint> record;
    bool operator==(const InstanceJobFingerprint&) const = default;
};
struct InstanceFingerprints {
    ident::Digest evaluation{};  // of the kept evaluation its jobs were declared from (rule 2 a)
    std::vector<KeptRead> reads;  // sorted, each once
    std::vector<InstanceJobFingerprint> jobs;
    bool operator==(const InstanceFingerprints&) const = default;
};
// At most this many records are kept for a task instance, the most
// recently used first (rule 11).
inline constexpr std::size_t MostInstanceFingerprints = 4;
// Nothing if none are kept, or what is there can't be read.
std::optional<std::vector<InstanceFingerprints>> ReadInstanceFingerprints(const keep::Store& store, const std::string& instance);
void WriteInstanceFingerprints(const keep::Store& store, const std::string& instance, const std::vector<InstanceFingerprints>& kept);
// The file they are in.
std::string InstanceFingerprintsFile(const keep::Store& store, const std::string& instance);

// The records whose lists of candidate headers a build found the same as
// the workspace index's files (IDENT-005 rule 3), each with the workspace
// directories that hold its lists' files and what those directories were
// in the workspace index then: while they are that, no file of the lists
// changed, and a later build doesn't go through them again. Kept with the
// kept fingerprints.
struct VerifiedLists {
    struct Record {
        ident::Digest record{};           // which record (ListsRecord)
        std::vector<std::uint32_t> dirs;  // in dirs below, in the order of their paths
        ident::Digest content{};          // DirectoriesContent of them, as they were
        // The fingerprints of the jobs that generate files of its lists,
        // which were read in their artifacts, each with what its artifact
        // held (Executor::ArtifactContent): a later build has to find the
        // same in the local cache, where an artifact that was removed may
        // be stored again with other files.
        std::vector<std::pair<ident::Digest, ident::Digest>> producers;
        bool operator==(const Record&) const = default;
    };
    // Relative to the workspace's root; "" is the root.
    std::vector<std::string> dirs;
    std::map<std::string, Record> records;  // by task instance
    bool operator==(const VerifiedLists&) const = default;
};
// What directories are, together: each with its path and the digest of its
// tree object, which changes with any file below it.
ident::Digest DirectoriesContent(std::span<const std::pair<std::string_view, ident::Digest>> dirs);
// Which record one is, for its lists: its kept evaluation, what computing
// its jobs' fingerprints read, with the fingerprints of the jobs that
// generate some of the headers, and each job's hash of its list.
ident::Digest ListsRecord(const InstanceFingerprints& record);
// Nothing if none are kept, or what is there can't be read.
std::optional<VerifiedLists> ReadVerifiedLists(const keep::Store& store);
void WriteVerifiedLists(const keep::Store& store, const VerifiedLists& lists);
// The file they are in.
std::string VerifiedListsFile(const keep::Store& store);

// The bin artifact of a tool's task (DSL-008): every file in it, the
// executable among them.
struct ToolFiles {
    std::optional<dsl::Value> program;          // a path: a workspace file or another job's output
    std::map<std::string, dsl::Value> programs; // named programs, by name
    std::vector<dsl::Value> files;              // the programs and every other file of the artifact
    // For a Java program's launcher (JAVA-003 rule 6): the configuration of
    // the tool task, whose java toolchain the job that runs it gets.
    const dsl::Config* java_config = nullptr;
    // On the client: where its files, and those of its task's lib artifact
    // among them, are staged by name, by StagedKey, when that artifact has
    // files (DSL-037 rules 10 to 12); added to the job's staged map, from
    // which a worker gets them too.
    std::map<std::string, std::string> staged;
};

// An environment variable a dependency exports (DSL-016), with the outputs of
// the exporting task's jobs, which ${root} stands for once staged.
struct ExportedEnv {
    std::string name;
    std::string op;  // "=" or "+="
    std::vector<dsl::Value> values;
    std::string instance;                // the exporting task instance
    std::string root;                    // where its outputs are staged, under deps
    std::vector<dsl::Value> root_files;  // its jobs' outputs
};

// A toolchain that a task provides (DSL-016): its drivers and archiver, and
// optionally its sysroot, as outputs of the task's jobs. For msvc, cc and
// cxx are its cl and ar its lib, and it names its link and the include and
// library directories of the msvc CRT and the Windows SDK.
struct TaskToolchain {
    std::string kind;  // gcc, clang or msvc
    std::string task;  // the task instance that provides it
    dsl::Value cc, cxx, ar;
    std::optional<dsl::Value> sysroot;
    std::vector<ExportedEnv> env;  // what the toolchain task exports, for every job of the configuration
    // msvc: cc and cxx are its cl, ar its lib; its link, and the include and
    // library directories of the msvc CRT and the Windows SDK (DSL-016).
    std::optional<dsl::Value> link = {};
    std::vector<dsl::Value> incpaths = {}, libpaths = {};
    // gcc's gcov, clang's llvm-profdata and llvm-cov, if the export names
    // them: the coverage tools of a test job of a coverage configuration
    // (COVERAGE-001 rule 4).
    std::optional<dsl::Value> gcov = {}, llvm_profdata = {}, llvm_cov = {};
    // gcc and clang: the clang-tidy that rule.cxx.tidy runs, if the export
    // names it (CXX-010, DSL-016 rule 1); no part of the toolchain's
    // identity.
    std::optional<dsl::Value> clang_tidy = {};
    // gcc and clang: the objcopy, dsymutil and strip that split a
    // program's debug information, if the export names them (CXX-015,
    // DSL-016 rule 1). A link that splits names them in its command as
    // placeholders, which the machine that runs it resolves in the
    // staged artifact, as cc, cxx and ar (DSL-016 rule 12).
    std::optional<dsl::Value> objcopy = {}, dsymutil = {}, strip = {};
    // gcc, clang and msvc: the resource compiler, windres, llvm-rc or
    // rc.exe, if the export names it (CXX-017 rule 10, DSL-016 rule 1);
    // part of the toolchain's identity. The machine that runs a job
    // resolves it in the staged toolchain artifact, as cc.
    std::optional<dsl::Value> rc = {};
    // gcc and clang: the directories of the shared libraries that programs
    // built with it need at run time, if the export names them (DSL-034
    // rule 6); part of the toolchain's identity.
    std::vector<dsl::Value> runtime_libpaths = {};
};

// The gcc or clang toolchain from a task that built an executable which
// starts a job's command (DSL-034): what finds its dynamic loader and its
// run-time library directories in the toolchain artifact.
struct RunToolchain {
    std::string task;                          // the task instance that provides it
    dsl::Value cxx;                            // its C++ driver, which reports its library directories
    std::optional<dsl::Value> sysroot;
    std::vector<dsl::Value> runtime_libpaths;  // as the export names them
};

// The image a configuration's root names (SANDBOX-008): the image artifact
// of its root task, whose archive and digest file are outputs of the job
// that publishes it.
struct RootImage {
    std::string task;      // the root task's instance
    std::string platform;  // as its image artifact gives it: <os>/<arch>[/<variant>]
    dsl::Value archive;    // the OCI image archive
    dsl::Value digest;     // the file that holds the digest of its manifest
    // On a worker (DIST-001): the digest as the job's description gives it
    // (JobDescription.root_digest), instead of a digest file, and an
    // archive without a path, which is the artifact's file of a name that
    // ends in .oci.tar or .oci.tar.<compression>.
    std::string known_digest = {};
    // Whether the archive holds an image index (DOCKER-006), whose image
    // of platform the root is.
    bool index = false;
};

// The C/C++ toolchain a job in an image uses (SANDBOX-008): its kind, gcc
// or clang, and its drivers' paths inside the image.
struct RootDrivers {
    std::string kind, cc, cxx, ar;
    bool operator==(const RootDrivers&) const = default;
};

// The key of a path in RunRequest::staged: its producer and its text.
inline std::string StagedKey(const std::string& producer, const std::string& text) { return producer + "\n" + text; }

// System libraries described by a pkg-config module, each name with its
// module, in dependency order (PKGCONFIG-002, CXX-002 rule 5).
using SyslibModules = std::vector<std::pair<std::string, std::string>>;

// Adds a system library to the list unless it has it.
inline void AddSyslibModule(SyslibModules& to, const std::string& name, const std::string& module) {
    for (const auto& [n, _] : to) {
        if (n == name) return;
    }
    to.emplace_back(name, module);
}

// jolt compdb (IDE-002): where a compile's entry names the files it reads
// that lie at fixed paths in its job (CXX-001 rule 2), placed below the
// workspace's .jolt/compdb (rule 6).
struct CompdbRequest {
    std::string dir;  // the workspace's .jolt/compdb, as the entries name it
    // The compile's task instance's directory below dir: <config>/<task>,
    // named and percent-encoded as in ENGINE-004 rules 11 and 12.
    std::string own;
    // The name of the compile's temp directory below <own>/.tmp: one per
    // compile of the task instance.
    std::string tmp;
    // Where each producer's artifact is placed below dir, by the
    // producer's job id: <config>/<task>/.out, the directory of its task
    // instance's outputs, or <config>/<task>/toolchain for a job that
    // produces a toolchain artifact (DSL-016).
    std::map<std::string, std::string> producers;
};

// A file or directory that a compilation database's entry names, placed
// below .jolt/compdb once every needed job has succeeded (IDE-002 rule 6).
struct CompdbPlacement {
    enum class Kind {
        artifact,  // an artifact's files (fp)
        file,      // one file of an artifact (fp, path), or a directory output
        link,      // a symbolic link to a workspace file (path, its real path)
        text,      // a file Jolt writes (path, its contents)
        dir,       // an empty directory
        tree,      // a directory of the client's, such as an image's root (path), its files cloned, linked or copied
    };
    Kind kind = Kind::dir;
    std::string at;    // below .jolt/compdb
    std::string fp;    // the artifact's fingerprint, in hex
    std::string path;
    bool operator==(const CompdbPlacement&) const = default;
};

// An entry of the JSON Compilation Database (IDE-002 rule 5), with what it
// names below .jolt/compdb.
struct CompdbEntry {
    std::string directory;
    std::string file;
    std::vector<std::string> arguments;
    std::string output;
    std::vector<CompdbPlacement> placements;
};

// The coverage tools of a C/C++ toolchain (COVERAGE-001 rule 4): gcc's gcov,
// or clang's llvm-profdata and llvm-cov; empty if it has none, and missing
// says which it lacks.
struct CoverageTools {
    std::string gcov, llvm_profdata, llvm_cov;
    std::string missing;
};

// Whether a build audits when neither its command line nor its workspace
// says (SANDBOX-011 rule 1): it doesn't. Jolt's test program makes its
// builds audit instead (SetAuditByDefault(true)), as its tests of the
// sandbox's rules and of the builtin rules' jobs expect every job to be
// checked for violations; jolt itself never calls it.
bool AuditByDefault();
void SetAuditByDefault(bool audit);

struct RunRequest {
    const dsl::DeclaredJob* job = nullptr;
    // The configuration of a .NET program the job runs as a tool, whose
    // dotnet toolchain the job gets (DOTNET-003 rule 7).
    const dsl::Config* dotnet_config = nullptr;
    // jolt compdb (IDE-002): stage the compile without its CPUs and return
    // its entry instead of looking it up or running it.
    std::shared_ptr<const CompdbRequest> compdb;
    // Whether the job's build audits (SANDBOX-011): on a worker, what the
    // job's description says (JobDescription.audit). Unset, the
    // executor's own setting (SetAudit).
    std::optional<bool> audit;
    // Called when its command starts, once it has its CPUs: from then on it
    // is running (ENGINE-003, ENGINE-006). Not called for a lookup or a hit.
    std::function<void()> started;
    // Called, after started, when the sandboxed commands of a job that
    // executes them are about to run, and command_ended when they have all
    // ended, before its line is printed (ENGINE-006 rule 30). Not called
    // for the work Jolt performs itself, nor for the setup before the
    // commands.
    std::function<void()> command_started;
    std::function<void()> command_ended;
    // Called once its commands have ended, after command_ended, whether
    // they succeeded or failed, unless it was cancelled, with the
    // directory of its outputs (${out}) on this machine, before anything of
    // them is stored: it keeps the parts of the session artifacts the job
    // produces (ENGINE-016 rule 2). Not called for a lookup, a hit, or the
    // work Jolt performs itself.
    std::function<void(const std::string& out)> session_out;
    // Called with what its command writes, as it writes it, secrets masked
    // and an msvc compile's /showIncludes lines dropped, each text on its
    // stream, while it runs: on the executor's thread that runs the command (and
    // at its end, when the filter's last text is emitted), one call at a
    // time, in order (ENGINE-006 rule 29). It must be quick, must not block
    // and must not call into the executor. The workspace path /jolt/ws
    // isn't replaced, and text the executor adds after the command (a failed
    // configure's config.log) isn't passed. Not called for a lookup or a hit.
    std::function<void(std::string_view text, bool to_stderr)> output;
    std::string name;     // as ENGINE-006 shows it: <task instance> <kind> <first output>
    std::string task;
    // Its task instance, which its kept fingerprint is kept with (IDENT-004).
    std::string instance;
    // The task's name in its own workspace, which its fingerprint holds,
    // when task is named under an include entry's namespace (DSL-030);
    // empty when that is task.
    std::string fingerprint_task;
    std::string FingerprintTask() const { return fingerprint_task.empty() ? task : fingerprint_task; }
    std::string task_dir;  // its recipe's directory in the workspace, where its commands start (CXX-001)
    // For a job of a task of an included workspace (DSL-022): that
    // workspace's directory, relative to the workspace root. Its job runs
    // and is fingerprinted with every workspace path relative to that
    // directory, as if built in the included workspace on its own
    // (IDENT-001); its host programs are its workspace's. Empty for a task of
    // the workspace root.
    std::string workspace;
    dsl::BoundParams params;
    std::vector<std::pair<std::string, dsl::Value>> config_reads;
    const dsl::Config* config = nullptr;
    std::vector<std::string> env;                 // declared variables (DSL-003)
    // For a test job of a coverage configuration: the directory, relative
    // to the workspace root, of the workspace of each compile whose notes
    // file it reads, by the compile's job id ("" for the root's, DSL-022);
    // for a coverage.report job, the directories of the workspaces the
    // workspace root includes (COVERAGE-001 rules 7 and 11); for a
    // cxx.tidy job, those below its own workspace, relative to it, whose
    // files it doesn't report (CXX-010 rule 5).
    std::map<std::string, std::string> coverage_workspaces = {};
    std::vector<std::string> included_workspaces = {};
    std::map<std::string, ident::Digest> producers;  // fingerprints of the jobs it reads outputs of, by job id
    std::map<std::string, ToolFiles> tools;          // the tools its commands run, by name
    bool lookup_only = false;  // fingerprint and look up, but don't execute (ENGINE-004)
    // If set, what computing its fingerprint reads of the machine is noted
    // there (IDENT-005 rule 2).
    ReadTrace* trace = nullptr;
    // Fingerprint and return the influences (and a compile's base
    // fingerprint), without looking up or executing: the description of a
    // job sent to the cluster (DIST-001).
    bool describe = false;
    // As describe, for the version of a task instance in a bill of
    // materials (SBOM-001 rule 4): nothing of a producer's artifact is
    // read, and a compile's fingerprint covers every candidate header, a
    // workspace file by its content and a generated one by its producer's
    // fingerprint and path, as IDENT-001 covers every input; with the
    // toolchains it runs in the result.
    bool version = false;
    // For an sbom job: what the session found of its closure (SBOM-001).
    std::shared_ptr<const sbom::Plan> sbom;
    std::string salt;   // jolt build --salt (ENGINE-008)
    // jolt inspect (ENGINE-009): look up without counting a use or
    // reordering include records, and return the influences.
    bool inspect = false;
    // Where its complete stdout and stderr are logged, if anywhere (ENGINE-006).
    std::optional<std::string> log_file;
    std::string taint;  // jolt build --force, for a requested task instance's job (ENGINE-007)
    // With --remote, a job of a local task instance (DIST-006): fingerprinted
    // with the client's own toolchain, as in a local build, not with the
    // identity the scheduler chose.
    bool own_toolchain = false;
    // With --remote, a cluster job the scheduler assigned to the client
    // (DIST-001 rule 25): its CPUs aren't counted among those the client's
    // other jobs hold (CpusHeldByOthers).
    bool for_cluster = false;
    // For a C/C++ primitive in a configuration whose toolchain a task
    // provides (DSL-016, DSL-023).
    std::optional<TaskToolchain> task_toolchain;
    // The toolchains from a task that built the executables its commands
    // may start with, its tools' programs and the outputs its command
    // names first, by the id of the job that produced the executable
    // (DSL-034).
    std::map<std::string, RunToolchain> run_toolchains;
    // The environment variables its task's dependencies export, in
    // dependency order (DSL-016).
    std::vector<ExportedEnv> exported_env;
    // Where the files and directories of its dependencies' artifacts are
    // staged, under deps: <config>/<task>/<artifact>/<path> (CXX-001), by
    // StagedKey of the path. The jobs of a task instance share one map.
    SharedMap<std::string, std::string> staged;
    // For a link job: the system libraries it links, by name, with their
    // libs (DSL-018).
    std::map<std::string, std::vector<std::string>> syslibs;
    // The values of its declared variables (DSL-003), as the client that
    // described the job had them: a worker runs and fingerprints it with
    // these (DIST-001, ADR-0006). This process's environment if unset.
    std::optional<std::map<std::string, std::string>> env_values;
    // Stops its command at once when stopped (DIST-002): the job fails and
    // publishes nothing (CACHE-INV-002). On the client, a second interrupt
    // (ENGINE-003): the result says it was cancelled.
    std::shared_ptr<sandbox::Cancel> cancel;
    // Whether the job is cancelled before it is staged: asked once it has
    // its CPUs, which it waits for while ready (ENGINE-005 rule 21). On the
    // client, whether the build stopped scheduling meanwhile, after a
    // failure or an interrupt (ENGINE-003). Never if unset. For a lookup
    // (lookup_only), asked between the files whose contents it hashes: it
    // is then cancelled (ENGINE-003 rule 14).
    std::function<bool()> abandon;
    // If set, the CPUs the job took on this machine (ENGINE-005) go to it
    // when the job's run ends, whatever its end, instead of back to the CPU
    // limits: its caller gives them back once the build has recorded the
    // job's end, so that a failure stops the build before another job can
    // start on them (ENGINE-003 rule 8). Not called for a job that took
    // none: a lookup, a hit, or one cancelled before it got them.
    std::function<void(CpuGrant)> hold_cpus;
    // The system libraries described by a pkg-config module that its task
    // instance sees, by name, with their modules, in dependency order
    // (PKGCONFIG-002, CXX-002 rule 5), for a job of a kind that
    // UsesSyslibModules: for a link, those it sees as archive artifacts;
    // for the others, as headers artifacts.
    SyslibModules syslib_modules;
    // For a job that runs a command in a configuration with a root
    // (SANDBOX-008): the image whose root file system it runs in, as /,
    // read-only; its toolchain, host programs and system libraries are
    // found inside it, and its fingerprint includes the image's digest.
    std::optional<RootImage> root;
    // On a worker, for a job in an image (SANDBOX-008): the C/C++ toolchain
    // the client found inside the image (JobDescription.root_toolchain),
    // whose drivers it uses there as they are, so that it finds the
    // client's toolchain whatever drivers the configuration's toolchain
    // definition names (DSL-023); with root_toolchain_given and none, the
    // job uses none. Otherwise the configuration's is found in the image.
    std::optional<RootDrivers> root_toolchain;
    bool root_toolchain_given = false;
    // For a job with after_failure = true that runs after a failure
    // (ENGINE-018 rule 5): what it gets of each producer that didn't
    // succeed, by job id: the directory that holds the outputs a failed
    // producer's task exports into a session artifact, at their paths
    // relative to its ${out}, or nothing for a cancelled one. An input it
    // doesn't get is absent from its sandbox. It isn't looked up, its
    // outputs aren't stored (session_out gets them), and its line says it
    // ran after a failure. The producers that succeeded are staged as
    // usual. Unset for any other run.
    std::optional<std::map<std::string, std::optional<std::string>>> after_failure;
};

// The llvm-tools of a rust toolchain, which a rust.test job of a coverage
// configuration converts its test binaries' profiles with (COVERAGE-001
// rule 6): llvm-profdata and llvm-cov in lib/rustlib/<host triple>/bin of
// its sysroot, inside the image fs if it is an image's. Sets profdata and
// llvm_cov to their paths; an error naming the toolchain (name), the two
// tools and the llvm-tools component if the sysroot lacks either.
std::string RustCoverageTools(const ident::RustToolchain& t, const oci::RootFs* fs, const std::string& name, std::string& profdata,
                              std::string& llvm_cov);

// Whether a job of kind executes commands, in a sandbox on the client's
// machine or a worker, as opposed to the work Jolt performs itself (a
// download, a tree, an archive, a report...): only such jobs get running
// lines (ENGINE-006 rule 30).
bool ExecutesCommands(const std::string& kind);

// Whether jobs of the kind get the system libraries described by a
// pkg-config module (PKGCONFIG-002): compiles and scans their cflags, links
// their libs, and the jobs of rule.cmake and rule.meson both, which their
// import jobs pass to the jobs they create.
bool UsesSyslibModules(const std::string& kind);

// Whether jobs of the kind run the project's commands of rule.cmake or
// rule.meson, and so find Jolt's pkg-config first on their PATH
// (PKGCONFIG-001): the opaque jobs, the configure jobs and the imported
// jobs.
bool RunsPkgConfig(const std::string& kind);

// Whether the job installs the tree of a rule.cmake or rule.meson task that
// sets pkgconfig (cmake, cmake.install, meson or meson.install): after its
// command, Jolt's pkg-config resolves the task's libraries from its
// installed modules, with its dependencies' and the modules of its system
// libraries (PKGCONFIG-002), into pkgconfig::LibsFile (CMAKE-001,
// MESON-001).
bool ResolvesLibraries(const dsl::DeclaredJob& job);

struct RunResult {
    ident::Digest fingerprint{};
    bool hit = false;
    // Cancelled, not failed (ENGINE-003): abandon said so before it was
    // staged, or cancel stopped its command. It published nothing.
    bool cancelled = false;
    // A lookup of a compile that no include record matches: its fingerprint
    // is known only once it has run (IDENT-002).
    bool unknown = false;
    std::optional<std::string> error;
    // What an http.put or github.release job published, as its line names
    // it after the job's name: the URL and the status code, or the
    // release's URL and "N uploaded, N replaced, N kept" (PUBLISH-001 rules
    // 4 and 6). On a worker it goes to the client in AttemptResult.detail.
    std::string detail;
    // What the executor added to the job's printed output after its command
    // (the config.log tail of a failed configure step, AUTOTOOLS-001 rule
    // 18), each part on its stream: not passed to RunRequest::output.
    std::vector<sandbox::OutputPart> added;
    // With inspect: what the fingerprint was computed from, and for a
    // compile its base fingerprint and the include record that matched.
    std::optional<ident::JobInfluences> influences;
    std::optional<ident::Digest> base;
    std::vector<ident::ReadHeader> include_record;
    // Its toolchain is a Nix toolchain (CXX-005): with the build's Nix
    // environment, the job needs it on the cluster (DIST-005).
    bool nix_toolchain = false;
    // With version: the toolchains the job runs (SBOM-001 rule 7); for a
    // toolchain from a task, task_instance holds the id of the job that
    // produces its cc.
    std::vector<sbom::ToolchainUse> toolchains_used;
    // With describe, for a job in an image that has the configuration's
    // C/C++ toolchain: that toolchain, found inside the image
    // (JobDescription.root_toolchain, SANDBOX-008).
    std::optional<RootDrivers> root_toolchain;
    // With --remote, the identities the scheduler chose of the toolchains
    // the job uses (JobDescription.toolchains, DIST-001): its C/C++
    // toolchain's, its go toolchain's, its rust toolchain's, and, for a
    // rust job that cross-compiles, the host configuration's C/C++
    // toolchain's (RUST-001 rule 8), in that order and each once. Not a
    // toolchain a task provides, a Nix toolchain of the build's Nix
    // environment, or one inside an image.
    std::vector<ident::Digest> toolchains;
    // With --remote, a cxx.tidy job's clang-tidy identity, the one the
    // scheduler chose for its toolchain (JobDescription.clang_tidy, CXX-010
    // rule 12); none when the client computes it, as for a toolchain a
    // task provides, a Nix toolchain of the build's Nix environment or one
    // inside an image.
    std::optional<ident::Digest> clang_tidy;
    // With RunRequest::compdb: the compile's entry (IDE-002).
    std::optional<CompdbEntry> compdb;
};

// The prerequisites a make-style dependency file lists, such as gcc's -MD
// output (IDENT-002).
std::vector<std::string> DependencyFile(const std::string& file);

// The prerequisites a dependency file in the Makefile format of gcc -MD
// lists: "target: dep dep ...", with backslash line continuations and
// backslash-escaped spaces, several rules possible. An error says why text
// isn't such a file (IDENT-002).
std::variant<std::vector<std::string>, std::string> ParseDependencyFile(std::string_view text);

// The pseudo-arguments after a job's command in its influences, each
// followed by its text: where a step starts, with its name and command
// count; a file written before the job runs, with its name and line count,
// then its lines; a link an edge job makes (MESON-002); and, ending a plain
// job's command, the path of the depfile it declares (IDENT-002). Their
// bytes are fingerprinted, so they never change: FileMarker was first
// written "\x01file ", in which \x01f is one character, 0x1f.
inline const std::string StepMarker = "\x01" "step ";
inline const std::string FileMarker = "\x1f" "ile ";
inline const std::string LinkMarker = "\x01" "link ";
inline const std::string DepfileMarker = "\x01" "depfile ";
// A check job's (CXX-019 rule 14): the version of how its answer is read,
// its language and its function, then its arguments.
inline const std::string CheckMarker = "\x01" "check ";

// A time limit as recipes write it: 30 s, 90 s, 30 min, 1 h (SANDBOX-003).
std::string TimeLimitText(std::int64_t seconds);

// The C++ drivers a gcc or clang toolchain is looked for by, in order: its
// definition's cxx; or g++ or clang++ on PATH, and with a version, also
// with that version as a suffix, as g++-13 (DSL-023, DIST-002).
std::vector<std::string> CxxDriverCandidates(const dsl::Toolchain& t);

// The request with every workspace path in it, those of its job included,
// relative to req.workspace instead of the workspace root (DSL-022): paths
// below it lose that prefix, and others get ../ for each of its parts.
// The returned request points to the returned job.
struct RelocatedRequest {
    dsl::DeclaredJob job;
    RunRequest req;
};
std::unique_ptr<RelocatedRequest> Relocate(const RunRequest& req);

// The files that the job whose artifact is fp (in hex) added beside its
// file path when it finished, which go wherever path is placed or staged:
// those rule.autotools's build job adds to its shared artifact
// (autotools::AddedFile, AUTOTOOLS-001 rule 9). Empty for most artifacts.
std::vector<std::string> AddedWith(cache::LocalCache& cache, const std::string& fp, const std::string& path);

// Whether a job's sandbox shows its dependency artifacts as read-only views
// of the local cache's own files (SANDBOX-001, ADR-0020): on Linux.
// Elsewhere they are linked into the job's staging directory.
bool ViewsDependencies();

// The most jobs of this process that held their staging at once since the
// last reset: the contents of their candidate headers and the files their
// sandboxes show, which a job gathers only once it has its CPUs (ENGINE-005,
// IDENT-002), so that ready jobs waiting for CPUs hold none. For tests.
std::size_t PeakStagingJobs();
void ResetPeakStagingJobs();

struct LanguageSpec;  // execute.cpp: a language toolchain to discover

class Executor {
public:
    // A host program's definition, by the workspace whose rules directory
    // defines it (DSL-022; "" for the workspace root's) and its name.
    using HostLookup = std::function<std::optional<dsl::HostDef>(const std::string&, const std::string&)>;

    Executor(std::string root, cache::LocalCache& cache, CpuSlots& cpus, HostLookup hosts,
             std::function<void(const std::string&)> print, std::function<void(const std::string&)> debug = {})
        : root_(std::move(root)), cache_(cache), cpus_(cpus), hosts_(std::move(hosts)), print_(std::move(print)), debug_(std::move(debug)),
          index_(root_, ident::IndexFileOf(cache.Dir(), root_)) {
        index_.SetDebug(debug_);
    }
    // Keeps the hashes of the files it read for the next build (DIST-001),
    // unless told not to, as jolt inspect, which changes nothing in the
    // local cache's directory (ENGINE-009).
    ~Executor() { SaveIndex(); }
    // Saves the index now, as the destructor would, once: for a process
    // that exits without destroying the executor (SessionOptions::exits_after).
    void SaveIndex() {
        if (save_index_) index_.Save();
        save_index_ = false;
    }
    void KeepIndexUnchanged() { save_index_ = false; }
    // An http.put or github.release job prints no line of its own: the
    // caller prints it with RunResult::detail, as a worker's client does
    // (PUBLISH-001 rules 4 and 6, AttemptResult.detail).
    void LeavePublishedLines() { print_published_ = false; }
    // The build's -j limit (ENGINE-005), on top of the machine's CPU limit,
    // for the jobs this executor runs; none if unset.
    void SetBuildCpus(int n) { build_cpus_ = std::make_unique<BuildCpus>(n); }
    // The external jobserver its jobs take slots from, and pass to make and
    // other jobserver clients inside them (ENGINE-005); none if unset.
    void SetJobserver(std::unique_ptr<Jobserver> js) { jobserver_ = std::move(js); }
    // Done when the build stops (ENGINE-003 rule 14): the client's own
    // work for jobs, such as toolchain discovery, stops at once, its
    // programs killed, and is reported as cancelled. Never if unset.
    void SetStop(gopp::ptr<gopp::context::Context> ctx) { stop_ = std::move(ctx); }
    // How http, oci.pull and oci.push jobs send their requests
    // (DOWNLOAD-001, DOCKER-002, DOCKER-003); tests give a transport that
    // trusts their server.
    void SetHttp(download::Options o) { http_ = std::move(o); }
    // Whether it discovers the toolchains again, ignoring the discoveries
    // the local cache keeps, and keeps the new ones: jolt build
    // --probe-toolchains (IDENT-003).
    void SetProbeToolchains(bool probe) { probe_toolchains_ = probe; }
    // Whether the jobs it runs are checked for sandbox violations
    // (SANDBOX-011), unless a request says for itself (RunRequest.audit).
    void SetAudit(bool audit) { audit_ = audit; }
    // What the search for an installed msvc reads of the machine (CXX-009):
    // this one's on Windows, unless set; tests give fake trees.
    void SetMsvcMachine(std::optional<ident::MsvcMachine> m) { msvcMachine_ = std::move(m); }
    // Whether it searches for an installed msvc: on Windows, or with a
    // machine set.
    bool SearchesInstalledMsvc() const {
#if defined(_WIN32)
        return true;
#else
        return msvcMachine_.has_value();
#endif
    }
    // How git jobs run git (DOWNLOAD-002); tests give the environment that
    // trusts their server.
    void SetGit(git::Options o) { git_ = std::move(o); }
    // What the machine offers jobs with capabilities: /dev/kvm, its named
    // devices and its secrets (SANDBOX-005, SANDBOX-006, SANDBOX-007); a
    // machine with no devices or secrets directory, and this process's
    // environment, if unset.
    void SetMachine(std::shared_ptr<const Machine> m) { machine_ = std::move(m); }
    // Reports its work that isn't a job's command as jobs of their own
    // kinds: toolchain.discover, image.unpack and stage (ENGINE-006); not
    // reported if unset.
    void SetWork(StartWork start) { work_ = std::move(start); }
    // Where the line of a job that executed commands goes, as it reads at
    // the default level and at the verbose level, which adds its staging
    // time (ENGINE-006), each with its newline, and then its output, each
    // part on the stream its command wrote it to (rules 7 and 28), and
    // whether it succeeded, whose output --mute leaves out (rule 31); to
    // print, at the default level, the line and the output after it, if
    // unset.
    using JobLines =
        std::function<void(const std::string& line, const std::string& verbose, const std::vector<sandbox::OutputPart>& output, bool succeeded)>;
    void SetJobLines(JobLines lines) { job_lines_ = std::move(lines); }
    // Where the JUnit XML report that a failed test job wrote goes, with the
    // job's name, for the email report's failed tests (ENGINE-015 rule 9):
    // a failed job's outputs are never placed. Nowhere if unset.
    using FailedReport = std::function<void(const std::string& job, const std::string& xml)>;
    void SetFailedReport(FailedReport f) { failed_report_ = std::move(f); }
    // Where the downloads of http, git, go.modules and rust.crates jobs and
    // the blobs of oci.pull and oci.push jobs report their progress, for
    // the transfer lines of a terminal (ENGINE-006 rule 26); nowhere if
    // null. Each ends before the job's line is printed.
    void SetTransfers(Transfers* t) { transfers_ = t; }

    // The shared cache's include records (IDENT-002, CACHE-002): get gives
    // a base fingerprint's records (id and headers), tried after the local
    // cache's; matched is told which one gave a compile's fingerprint; added
    // is given the record of a compile that ran and succeeded, unless forced.
    struct SharedIncludeRecords {
        using Record = std::pair<ident::Digest, std::vector<ident::ReadHeader>>;
        std::function<std::vector<Record>(const ident::Digest& base)> get;
        std::function<void(const ident::Digest& fingerprint, const ident::Digest& base, const ident::Digest& id)> matched;
        std::function<void(const std::string& job, const ident::Digest& base, const std::vector<ident::ReadHeader>& headers)> added;
    };
    void SetSharedIncludeRecords(SharedIncludeRecords s) { shared_ = std::move(s); }
    // Where the fingerprints of compiles are kept between builds
    // (IDENT-004), in the client's local cache; with check, a kept one is
    // only compared with the one computed (rule 11). Without a store, as on
    // a worker (rule 7), none is kept or used.
    void SetKeptFingerprints(const keep::Store* store, bool check) {
        keptFps_ = store;
        checkKeptFps_ = check;
    }
    // Once the lookups are done: marks the artifacts and include records
    // of the kept fingerprints that were used as used (rule 6), which the
    // lookups leave for now, and writes the task instances' kept
    // fingerprints that changed.
    void FinishKeptFingerprints();
    // Whether what a task instance's record says computing its jobs'
    // fingerprints read of a toolchain, of its system libraries and of
    // workspace files is what the machine answers now (IDENT-005 rule 3):
    // nothing, or the first read that differs, as the debug output names
    // it (rule 12). Reads of other kinds are the session's.
    std::optional<std::string> ReadsChanged(const std::vector<KeptRead>& reads, const dsl::Config& c);
    // The hash of the candidate headers of a compile of the main workspace,
    // as its lookup counts them for a kept fingerprint (IDENT-004 rule 2);
    // nothing if they can't be counted so. With dirs, also where its
    // workspace candidates are (CandidateDirs), added to what dirs holds:
    // while those directories and the producers' fingerprints are the
    // same, so is the hash.
    struct CandidateDirs {
        // Whether each workspace candidate is a file of the workspace
        // index's snapshot: one that isn't, such as one in a directory the
        // walk doesn't list, is in no directory's tree object.
        bool in_snapshot = true;
        // The directories that hold them, as CandidateDirectory names
        // them; one may be there more than once.
        std::vector<std::uint32_t> ids;
        // The jobs that generate candidates, whose artifacts were read
        // for them; one may be there more than once.
        std::vector<std::string> producers;
    };
    std::optional<ident::Digest> CandidatesContent(const dsl::DeclaredJob& job, const std::map<std::string, ident::Digest>& producers,
                                                   CandidateDirs* dirs = nullptr);
    // A directory of CandidateDirs, relative to the workspace's root ("" is
    // the root).
    std::string CandidateDirectory(std::uint32_t id);
    // The digest of a workspace directory's tree object as the workspace
    // index's snapshot has it, which no file of the snapshot below it
    // changes under (ADR-0019); nothing if the walk didn't list the
    // workspace whole, or the snapshot has no such directory. Waits for
    // the snapshot.
    std::optional<ident::Digest> DirectoryNow(const std::string& dir);
    // What the local cache's artifact of a fingerprint holds, as a list of
    // candidate headers reads it: every file's path and content. Read once
    // in a build, which counts a use of the artifact; nothing if the cache
    // has none or it can't be read.
    std::optional<ident::Digest> ArtifactContent(const ident::Digest& fingerprint);
    // The include record a compile's fingerprint came from, as its task
    // instance's kept fingerprints have it (IDENT-004); nothing if none
    // has that fingerprint.
    std::optional<KeptFingerprint> KeptRecordOf(const std::string& instance, const std::string& job, const ident::Digest& fingerprint);
    // The include records of a task instance that uses its kept
    // fingerprints are used (IDENT-005 rule 8): marked so now. Its
    // artifacts are marked by who found them in the local cache.
    void UseInstanceFingerprints(const InstanceFingerprints& kept);

    // The installed toolchain of a configuration, if the caller knows it:
    // a worker gives the toolchain whose identity the job needs (DIST-001,
    // DIST-002). Nothing to discover it from the configuration's
    // toolchain definition, as on the client (DSL-023).
    using ToolchainLookup = std::function<std::optional<std::variant<ident::ToolchainSpec, std::string>>(const dsl::Config&)>;
    void SetToolchainLookup(ToolchainLookup l) { toolchainLookup_ = std::move(l); }
    // The same for a configuration's go and rust toolchains: a worker gives
    // the installed toolchain of the identity the job needs, as it reported
    // it (DIST-002), instead of the one on its PATH.
    using GoLookup = std::function<std::optional<ident::GoToolchain>(const dsl::Config&)>;
    void SetGoLookup(GoLookup l) { goLookup_ = std::move(l); }
    using RustLookup = std::function<std::optional<ident::RustToolchain>(const dsl::Config&)>;
    void SetRustLookup(RustLookup l) { rustLookup_ = std::move(l); }
    using PythonLookup = std::function<std::optional<ident::PythonToolchain>(const dsl::Config&)>;
    void SetPythonLookup(PythonLookup l) { pythonLookup_ = std::move(l); }
    using ZigLookup = std::function<std::optional<ident::ZigToolchain>(const dsl::Config&)>;
    void SetZigLookup(ZigLookup l) { zigLookup_ = std::move(l); }
    using PerlLookup = std::function<std::optional<ident::PerlToolchain>(const dsl::Config&)>;
    void SetPerlLookup(PerlLookup l) { perlLookup_ = std::move(l); }
    using DotnetLookup = std::function<std::optional<ident::DotnetToolchain>(const dsl::Config&)>;
    void SetDotnetLookup(DotnetLookup l) { dotnetLookup_ = std::move(l); }
    using JavaLookup = std::function<std::optional<ident::JavaToolchain>(const dsl::Config&)>;
    void SetJavaLookup(JavaLookup l) { javaLookup_ = std::move(l); }
    using NodeLookup = std::function<std::optional<ident::NodeToolchain>(const dsl::Config&)>;
    void SetNodeLookup(NodeLookup l) { nodeLookup_ = std::move(l); }  // NODE-001

    // The builtin configuration host (DSL-005) for an execution platform,
    // its os and arch, whose C/C++ toolchain links the build scripts and
    // procedural macros of a rust job of that execution platform that
    // cross-compiles (RUST-001 rule 8, DIST-001); an error if there is
    // none.
    using HostConfig = std::function<std::variant<const dsl::Config*, std::string>(const std::string& os, const std::string& arch)>;
    void SetHostConfig(HostConfig h) { hostConfig_ = std::move(h); }

    // With --remote (DIST-001): the identity of a configuration's toolchain
    // of a kind, "cxx" (its C/C++ toolchain), "go", "rust", "zig", "python",
    // "perl" or "java" (GO-001, RUST-001, ZIG-001, PYTHON-001, PERL-001, JAVA-001), is the one the scheduler chose, or an error if none is
    // available; it may block until it is known. Nothing for a toolchain
    // whose identity the client computes on this machine: a Nix toolchain
    // in a build that has a Nix environment (CXX-005, DIST-005). With the
    // identity, the triple its workers report for it (DIST-001, DIST-002):
    // a C/C++ toolchain's target, a rust toolchain's rustc host triple,
    // from which a rust job's cross-compiling is decided (RUST-001 rule 8).
    struct ChosenToolchain {
        ident::Digest identity{};
        std::string triple;
    };
    using RemoteToolchain = std::function<std::optional<std::variant<ChosenToolchain, std::string>>(const dsl::Config&, const std::string& kind)>;
    void SetRemoteToolchain(RemoteToolchain f) { remoteToolchain_ = std::move(f); }
    // With --remote, the clang-tidy identity the scheduler chose for the
    // C/C++ toolchain of configuration c, whose identity it chose, which a
    // cxx.tidy job is fingerprinted with instead of this machine's
    // clang-tidy's (CXX-010 rule 12), or an error if none is available; it
    // may block until it is known.
    using RemoteClangTidy = std::function<std::variant<ident::Digest, std::string>(const dsl::Config& c)>;
    void SetRemoteClangTidy(RemoteClangTidy f) { remoteClangTidy_ = std::move(f); }
    // On a worker: the clang-tidy a cxx.tidy job runs, the one the worker
    // reported with the job's toolchain, and its identity (CXX-010 rule
    // 12, DIST-002); nothing to look it up as on the client (rule 9).
    struct GivenClangTidy {
        std::string exe;
        ident::Digest identity{};
    };
    using ClangTidyLookup = std::function<std::optional<GivenClangTidy>(const dsl::Config&)>;
    void SetClangTidyLookup(ClangTidyLookup l) { clangTidyLookup_ = std::move(l); }
    // With --remote, the identity of this machine's own clang-tidy of the
    // C/C++ toolchain of configuration c, found as for a local build
    // (CXX-010 rules 9 and 12, DIST-001 rule 27); nothing if it has none.
    std::optional<ident::Digest> OwnClangTidy(const dsl::Config& c);
    // With --remote, the identity of this machine's own toolchain of a kind,
    // "cxx", "go", "rust", "python" or "perl", for configuration c, found and
    // identified as for a local build (DIST-001 rule 27); nothing if it has
    // none.
    std::optional<ident::Digest> OwnIdentity(const dsl::Config& c, const std::string& which);
    // Why the rust toolchain of configuration c can't measure the coverage
    // of Rust tests: it lacks llvm-profdata or llvm-cov (COVERAGE-001 rule
    // 6, RustCoverageTools); nothing if it has them, if this machine has no
    // rust toolchain for c (the job says why), or with --remote, where a
    // worker's runs the job.
    std::optional<std::string> RustCoverageError(const dsl::Config& c);
    // Why rule.cxx.tidy can't run with the C/C++ toolchain of configuration
    // c, a machine toolchain: none of the places of CXX-010 rule 9 has a
    // clang-tidy; nothing if one has, if this machine has no toolchain for
    // c (the job says why), or with --remote, where the scheduler chooses
    // its identity among the workers' (rule 12).
    std::optional<std::string> ClangTidyError(const dsl::Config& c);
    // Why a task whose links split their programs' debug information can't
    // build with the C/C++ toolchain of configuration c, a machine
    // toolchain: it has no program, among programs (objcopy, dsymutil or
    // strip, as cxx::SplitDebugPrograms names them), that it needs (CXX-015
    // rule 9); nothing if it has them, if this machine has no toolchain for
    // c (the job says why), or with --remote, where the worker checks.
    std::optional<std::string> SplitDebugError(const dsl::Config& c, const std::vector<std::string>& programs);
    // Why a task with Windows resources can't build with the C/C++
    // toolchain of configuration c, a machine toolchain: it has no
    // resource compiler (windres, llvm-rc or rc, CXX-017 rule 10); nothing
    // if it has one, if this machine has no toolchain for c, or with
    // --remote, where the worker checks.
    std::optional<std::string> ResourceCompilerError(const dsl::Config& c);
    // The most CPUs its jobs that execute commands may take together: the
    // machine's CPU limit, and the build's -j if it is smaller (ENGINE-005).
    int CpuLimit() const;
    // The CPUs held now by its jobs that execute commands, but for the
    // cluster's jobs the scheduler assigned to the client (DIST-001 rule 26).
    int CpusHeldByOthers() const { return heldByOthers_.load(); }
    // Whether its jobs take slots from a jobserver (ENGINE-005).
    bool HasJobserver() const { return jobserver_ != nullptr; }

    // The build's Nix environment (DIST-005), if it has one: host programs,
    // system programs and system libraries that resolve inside its closure
    // are identified by store path name instead of content (DSL-015,
    // DSL-018, CMAKE-001, PKGCONFIG-002). With variables, as the client
    // gives its own and a worker the one a job's description names, host
    // programs and the drivers of toolchains are found through the
    // environment's PATH, pkg-config modules through its PKG_CONFIG_PATH,
    // and a Nix toolchain's variables are its own (CXX-005), instead of
    // this process's (DIST-005).
    void SetNixEnvironment(std::shared_ptr<const ident::NixEnvironment> e, bool variables = false) {
        nix_ = std::move(e);
        nixVariables_ = variables;
    }
    const ident::NixEnvironment* NixEnvironment() const { return nix_.get(); }

    // The workspace index (DIST-001, ADR-0019): the walk of recipe
    // discovery lists the workspace into it, and fingerprints and the input
    // trees of jobs sent to the cluster read it (DIST-003).
    ident::WorkspaceIndex& Index() { return index_; }
    // Completes the index once the walk is done: its hashing threads take
    // CPUs of the machine's limit and the build's -j without waiting for
    // them, and give them back before it returns (ENGINE-005 rule 14).
    ident::IndexStats CompleteIndex();

    // Runs or looks up a job; one of an included workspace's tasks with its
    // paths relative to that workspace's root (Relocate, DSL-022).
    RunResult Run(const RunRequest& req);

    // Makes the candidate list (IDENT-002) of a compile whose candidate
    // headers are its task's shared list, as its lookup would, ahead of
    // it: the lookup then finds it made. Nothing for any other job.
    void PrepareCandidates(const dsl::DeclaredJob& job, const std::string& workspace);

    // The jobs that a job which creates jobs created, from its artifact
    // under fingerprint fp, once it has run or hit (ADR-0004): the
    // cmake.edge jobs of a cmake.import job (CMAKE-002), and the
    // googletest.suite jobs of a googletest.list job (CXX-008).
    std::variant<std::vector<cmake::native::CreatedJob>, std::string> Created(const RunRequest& req, const ident::Digest& fp);

    // The dirs of a host program, as its definition gives them for the
    // configuration (DSL-015): switch applied (DSL-013), and entries as
    // written, absolute or relative to the program's directory with *
    // patterns; empty for a builtin host program (JobExecution.host_programs,
    // DIST-001). An error names the definition's location.
    // The hosts of the URLs a download job of DOWNLOAD-003 rule 2 fetches
    // for which this machine's configuration has a credential, sorted:
    // JobDescription.credential_hosts (DOWNLOAD-003 rule 7). The url of an
    // http or git job, the proxy of go.modules, crates.io and the
    // alternative registries of Cargo.lock for rust.crates, and the index
    // of python.wheels; never a value.
    std::vector<std::string> CredentialHosts(const RunRequest& req) const;
    std::variant<std::vector<std::string>, std::string> HostDirs(const std::string& workspace, const std::string& name, const dsl::Config& c);
    // Its path, as its definition gives it for the configuration, or none
    // for one found on PATH (DSL-046, JobExecution.host_programs).
    std::variant<std::optional<std::string>, std::string> HostPath(const std::string& workspace, const std::string& name, const dsl::Config& c);

    // Files hashed in this invocation, not found in the workspace index.
    std::size_t FilesHashed() const { return index_.Hashed(); }

    // Finds and identifies a configuration's toolchain now, as its jobs
    // would: an error if the machine has none that matches its definition
    // (DSL-023, ENGINE-005).
    std::optional<std::string> CheckToolchain(const dsl::Config& c) {
        auto t = toolchain(c);
        if (auto* e = std::get_if<std::string>(&t)) return *e;
        return std::nullopt;
    }
    // The same for its go toolchain (DSL-023, GO-001).
    std::optional<std::string> CheckGoToolchain(const dsl::Config& c) {
        auto t = goToolchain(c);
        if (auto* e = std::get_if<std::string>(&t)) return *e;
        return std::nullopt;
    }
    // The same for its rust toolchain (DSL-023, RUST-001).
    std::optional<std::string> CheckRustToolchain(const dsl::Config& c) {
        auto t = rustToolchain(c);
        if (auto* e = std::get_if<std::string>(&t)) return *e;
        return std::nullopt;
    }
    // The same for its zig toolchain (DSL-023, ZIG-001).
    std::optional<std::string> CheckZigToolchain(const dsl::Config& c) {
        auto t = zigToolchain(c);
        if (auto* e = std::get_if<std::string>(&t)) return *e;
        return std::nullopt;
    }
    // The same for its node toolchain (DSL-023, NODE-001 rule 10).
    std::optional<std::string> CheckNodeToolchain(const dsl::Config& c) {
        auto t = nodeToolchain(c);
        if (auto* e = std::get_if<std::string>(&t)) return *e;
        return std::nullopt;
    }
    // The same for its java toolchain's JDK (DSL-023, JAVA-001 rule 11).
    std::optional<std::string> CheckJavaToolchain(const dsl::Config& c) {
        auto t = javaToolchain(c);
        if (auto* e = std::get_if<std::string>(&t)) return *e;
        return std::nullopt;
    }
    // The same for its python toolchain's interpreter (DSL-023, PYTHON-001).
    std::optional<std::string> CheckPythonToolchain(const dsl::Config& c) {
        auto t = pythonToolchain(c);
        if (auto* e = std::get_if<std::string>(&t)) return *e;
        return std::nullopt;
    }
    // The same for its perl toolchain's interpreter (DSL-023, PERL-001
    // rule 13).
    std::optional<std::string> CheckPerlToolchain(const dsl::Config& c) {
        auto t = perlToolchain(c);
        if (auto* e = std::get_if<std::string>(&t)) return *e;
        return std::nullopt;
    }
    // The same for its dotnet toolchain's SDK, with the targeting pack and
    // the shared runtime of its target framework (DSL-023, DOTNET-001
    // rules 2 and 12).
    std::optional<std::string> CheckDotnetToolchain(const dsl::Config& c) {
        auto t = dotnetToolchain(c);
        if (auto* e = std::get_if<std::string>(&t)) return *e;
        return std::nullopt;
    }

private:
    struct Toolchain {
        ident::ToolchainSpec spec;
        ident::Digest identity{};
        std::vector<std::string> bin_dirs;
        // The include directories below a macOS SDK by the names of the links to
        // it, one of which the driver names it by (SdkLinks).
        std::vector<std::string> sdk_dirs = {};
        std::optional<ident::NixToolchain> nix;  // a toolchain from a Nix shell (CXX-005)
        // With --remote, its identity is the one the scheduler chose
        // (DIST-001), which the job's workers must offer.
        bool chosen = false;
    };
    struct Host {
        std::string exe;
        std::optional<std::string> path;  // its definition's (DSL-046), if it isn't found on PATH
        ident::Digest hash{};
        // Inside the build's Nix environment: identified by store path
        // instead of hash (DSL-015, DIST-005).
        std::optional<ident::StorePathFile> store;
        std::vector<std::string> dirs;
        // For a program run through the interpreter its #! line names, as
        // the builtin meson (MESON-001): what its jobs may read and run, with
        // their hashes (env, if the line runs the interpreter through it,
        // then the interpreter), and the interpreter commands name.
        std::vector<std::pair<std::string, std::variant<ident::Digest, ident::StorePathFile>>> interpreters;
        std::optional<std::string> interpreter;
    };

    // An image a job runs in, unpacked in the local cache (SANDBOX-008),
    // with its PATH: its config's, or the one container runtimes use.
    struct Root {
        oci::RootFs fs;
        std::string path;
    };
    // The image of a request's root, unpacked once per digest, and in use
    // while the returned pointer lives (LocalCache::UseRoot), so that
    // nothing removes it from the local cache meanwhile; nothing, if the
    // image's artifact isn't in the local cache yet; or an error.
    std::variant<std::shared_ptr<const Root>, std::monostate, std::string> rootOf(const RunRequest& req);
    gopp::sync::Mutex rootMu_;
    std::map<std::string, std::shared_ptr<gopp::sync::Mutex>> unpacking_;  // by digest
    std::map<std::string, std::shared_ptr<const Root>> roots_;              // by digest
    // A program found on the image's PATH, as the job sees it; nothing if
    // there is none.
    std::optional<std::string> inRoot(const Root& r, const std::string& name) const;
    // The clang-tidy a cxx.tidy job runs with the machine toolchain t of
    // configuration c, inside image if given (CXX-010 rules 9 and 12): its
    // definition's clang_tidy, the one in the directory of its C driver, or
    // the one on PATH; with its identity (rule 8), and what a job's sandbox
    // shows for it to run. An error names the toolchain, this machine and
    // the places looked in.
    struct ClangTidy {
        std::string exe;
        std::variant<ident::Digest, ident::StorePathFile> identity;
        std::vector<std::string> mounts;  // its executable, its resource directory, its store closure
    };
    std::variant<ClangTidy, std::string> clangTidy(const dsl::Config& c, const Toolchain& t, const Root* image);
    // A path inside the image with its symbolic links followed inside it;
    // nothing if it doesn't exist or leads out of the image.
    static std::optional<std::string> resolvedInRoot(const Root& r, const std::string& path);
    // A file inside the image, identified by the image's digest and its
    // path there, not its content (SANDBOX-008).
    static ident::Digest rootIdentity(const Root& r, const std::string& path);
    // The configuration's C/C++ toolchain inside the image, its drivers
    // asked in a sandbox with the image as its root, once per configuration
    // and image (SANDBOX-008, DSL-023); with given, the drivers a job's
    // description names (a worker's).
    std::variant<Toolchain, std::string> rootToolchain(const dsl::Config& c, const Root& r, const RootDrivers* given = nullptr);
    std::map<std::string, std::variant<Toolchain, std::string>> rootToolchains_;  // by configuration, digest and given drivers
    // The go toolchain inside the image: go on its PATH, asked in a sandbox
    // with the image as its root for its GOROOT and version, and identified
    // by the image's digest, its path, GOROOT and version, not by hashing
    // GOROOT (SANDBOX-008, GO-001, DSL-023); once per configuration and image.
    std::variant<ident::GoToolchain, std::string> rootGoToolchain(const dsl::Config& c, const Root& r);
    std::map<std::string, std::variant<ident::GoToolchain, std::string>> rootGoToolchains_;  // by configuration and digest
    // The rust toolchain inside the image: rustc and cargo on its PATH
    // (the sysroot's for rustup's proxies), rustc asked for its version,
    // host and sysroot, identified by the image's digest, their paths, the
    // sysroot, version and host, not by hashing the sysroot (SANDBOX-008,
    // RUST-001, DSL-023); once per configuration and image.
    std::variant<ident::RustToolchain, std::string> rootRustToolchain(const dsl::Config& c, const Root& r);
    std::map<std::string, std::variant<ident::RustToolchain, std::string>> rootRustToolchains_;  // by configuration and digest
    // The zig toolchain inside the image: zig on its PATH, its links
    // followed inside the image, asked in a sandbox with the image as its
    // root for its version, and identified by the image's digest, its path
    // and version, not by hashing its files (SANDBOX-008, ZIG-001 rule 12,
    // DSL-023); once per configuration and image.
    std::variant<ident::ZigToolchain, std::string> rootZigToolchain(const dsl::Config& c, const Root& r);
    std::map<std::string, std::variant<ident::ZigToolchain, std::string>> rootZigToolchains_;  // by configuration and digest
    // The environment a job in the image starts from: the image's ENV, its
    // PATH included, with the job's home and temp directories and user
    // (SANDBOX-001, SANDBOX-002), and LANG and TZ as SANDBOX-001 sets them
    // unless the image sets them (SANDBOX-008).
    static std::vector<std::pair<std::string, std::string>> rootEnvironment(const Root& r, const std::string& home, const std::string& tmp);
    // Runs argv in a sandbox whose root is the image's, with its
    // environment and env over it: its output, or why it failed.
    std::variant<std::string, std::string> runInRoot(const Root& r, const std::vector<std::string>& argv,
                                                     const std::vector<std::pair<std::string, std::string>>& env = {});

    std::string root_;
    cache::LocalCache& cache_;
    CpuSlots& cpus_;
    std::unique_ptr<BuildCpus> build_cpus_;  // jolt build -j (ENGINE-005)
    std::unique_ptr<Jobserver> jobserver_;   // jolt build --jobserver, or MAKEFLAGS's (ENGINE-005)
    // The turns of the jobs that execute commands: twice the CPU limit of
    // them, at least 8, are prepared and wait for their CPUs at a time,
    // so that a CPU that is given back finds a job that is ready for it.
    JobTurns turns_{[this] { return std::max(2 * cpus_.Limit(), 8); }};
    // CpusHeldByOthers: counted while a grant of a job that isn't the
    // cluster's is held.
    std::atomic<int> heldByOthers_{0};
    struct CpusCounted {
        std::atomic<int>* n = nullptr;
        int k = 0;
        CpusCounted(std::atomic<int>* counter, int cpus) : n(counter), k(cpus) {
            if (n) *n += k;
        }
        CpusCounted(const CpusCounted&) = delete;
        CpusCounted& operator=(const CpusCounted&) = delete;
        ~CpusCounted() {
            if (n) *n -= k;
        }
    };
    CpusCounted countCpus(const RunRequest& req, const CpuGrant& g) {
        return CpusCounted(req.for_cluster ? nullptr : &heldByOthers_, static_cast<int>(g.Cpus().size()));
    }
    HostLookup hosts_;
    std::function<void(const std::string&)> print_;
    std::function<void(const std::string&)> debug_;  // the debug level's lines (ENGINE-006)
    StartWork work_;                                  // ENGINE-006
    JobLines job_lines_;
    FailedReport failed_report_;
    Transfers* transfers_ = nullptr;  // ENGINE-006 rule 26
    std::shared_ptr<Work> work(std::string kind, std::string name) {
        return work_ ? work_(std::move(kind), std::move(name)) : std::make_shared<Work>();
    }
    ident::WorkspaceIndex index_;  // the hashes of input, header, host program and library files
    bool save_index_ = true;
    bool print_published_ = true;
    download::Options http_;
    bool probe_toolchains_ = false;  // IDENT-003
    bool audit_ = AuditByDefault();  // SANDBOX-011
    std::optional<ident::MsvcMachine> msvcMachine_;  // CXX-009
    gopp::ptr<gopp::context::Context> stop_;  // SetStop
    bool stopped() const { return stop_ && stop_->Err(); }
    git::Options git_;
    std::shared_ptr<const Machine> machine_;  // SANDBOX-005, SANDBOX-006, SANDBOX-007
    SharedIncludeRecords shared_;
    ToolchainLookup toolchainLookup_;
    GoLookup goLookup_;
    RustLookup rustLookup_;
    PythonLookup pythonLookup_;
    ZigLookup zigLookup_;
    PerlLookup perlLookup_;
    DotnetLookup dotnetLookup_;
    JavaLookup javaLookup_;
    NodeLookup nodeLookup_;
    HostConfig hostConfig_;
    RemoteToolchain remoteToolchain_;
    RemoteClangTidy remoteClangTidy_;
    ClangTidyLookup clangTidyLookup_;
    std::shared_ptr<const ident::NixEnvironment> nix_;
    bool nixVariables_ = false;  // resolve through its variables (a worker)
    // A program on the PATH of the build's Nix environment, or of this
    // process without one, as found (DSL-015, DIST-005).
    std::optional<std::string> findProgram(const std::string& name) const;
    // The identity of a file the job uses: inside the build's Nix
    // environment by store path, otherwise by content; nothing if it can't
    // be read.
    std::optional<std::variant<ident::Digest, ident::StorePathFile>> identify(const std::string& file);
    // Run, with the request's paths relative to root: a job that Jolt
    // performs itself by its kind's function, any other by runCommands,
    // which a job that is to execute its commands enters with a turn
    // (JobTurns), had until it has its CPUs or waits for something else
    // first, a device or a test of its instance.
    RunResult run(const RunRequest& req, const std::string& root);
    RunResult runCommands(const RunRequest& req, const std::string& root, JobTurns::Turn& turn);
    // An http job, which runs no command (DOWNLOAD-001).
    RunResult runHttp(const RunRequest& req);
    RunResult runPerlFetch(const RunRequest& req);  // PERL-001 rule 5
    RunResult runDotnetPackages(const RunRequest& req);  // DOTNET-001 rule 8
    RunResult runJavaArtifacts(const RunRequest& req);  // JAVA-001 rule 7
    RunResult runNpmPackages(const RunRequest& req, const std::string& root);  // NODE-001 rules 3 to 6
    // A patch job, which copies a directory and applies patch files to the
    // copy without a command (PATCH-001), with the request's paths relative
    // to root.
    RunResult runPatch(const RunRequest& req, const std::string& root);
    // A tree job, which lays out a directory from workspace files and
    // other jobs' outputs without a command (FILES-001), and an archive
    // job, which packs a directory (FILES-002), with the request's paths
    // relative to root.
    RunResult runTree(const RunRequest& req, const std::string& root);
    // A tree job whose files is a layout (DSL-039 rule 5): each element's
    // files at their places.
    RunResult runTreeLayout(const RunRequest& req, const std::string& root, const std::vector<dsl::LayoutEntry>& entries);
    // An artifact.layout job, which lays out a named artifact whose export
    // block places files with the placement operators, from the outputs
    // of the jobs that produce them (DSL-037 rule 5).
    RunResult runLayout(const RunRequest& req, const std::string& root);
    RunResult runArchive(const RunRequest& req, const std::string& root);
    RunResult runEmbed(const RunRequest& req, const std::string& root);
    RunResult runCMakeTemplate(const RunRequest& req, const std::string& root);  // CMAKE-004, template_run.cpp
    RunResult runCxxConfig(const RunRequest& req, const std::string& root);  // CXX-020, config_run.cpp
    // Held while a tree or archive job with the fingerprint fp is built,
    // so that two jobs of one build with the same fingerprint, as a tree
    // of workspace files in two configurations, build it once: the second
    // finds it in the cache (FILES-001-S09).
    std::shared_ptr<gopp::sync::Mutex> buildingOnce(const std::string& fp);
    gopp::sync::Mutex buildingMu_;
    std::map<std::string, std::shared_ptr<gopp::sync::Mutex>> building_;  // by fingerprint
    // Runs fetch, the download of a job with the fingerprint fp, once for
    // the jobs of a build that have it, as a task's in two configurations
    // do (DOWNLOAD-001 rule 16, DOWNLOAD-002 rule 6). One that comes while
    // another's runs waits, and sends no request of its own: it finds the
    // artifact in the cache or, if that one failed, which fails the build,
    // is cancelled, as a job that hasn't started (ENGINE-003). On a worker,
    // whose jobs may be of several builds, it then downloads itself.
    RunResult fetchOnce(const RunRequest& req, RunResult& res, const std::string& fp, const std::function<RunResult()>& fetch);
    struct Fetching {
        gopp::sync::Mutex mu;                // held while it is fetched
        std::atomic<std::size_t> failed{0};  // how often that failed
    };
    gopp::sync::Mutex fetchingMu_;
    std::map<std::string, std::shared_ptr<Fetching>> fetching_;  // by fingerprint
    // The entries of the output of the job with the fingerprint hex at
    // path and below it, relative to path (path itself as ""), and whether
    // path is a directory there; an error if it holds no such path.
    std::variant<std::pair<std::vector<files::Item>, bool>, std::string> outputEntries(const std::string& hex, const std::string& path);
    // A build context in a job's output (DOCKER-001 rule 1): placed below
    // the stage's tmp as contextDir, with the files and links below it in
    // listing, without those its .dockerignore excludes, unless the
    // Dockerfile's own ignore file was given (ignoreGiven), whose text
    // ignoreText holds already.
    std::optional<std::string> stageOciContext(const RunRequest& req, const oci::BuildJob& bj, const std::string& stage, bool ignoreGiven,
                                               std::string& contextDir, std::vector<std::string>& listing, std::string& ignoreText);
    // A git job, which runs the machine's git but no command of the recipe
    // (DOWNLOAD-002).
    RunResult runGit(const RunRequest& req);
    // A go.modules job, which fetches the modules go.sum lists without a
    // command (GO-003), with the request's paths relative to root.
    RunResult runGoModules(const RunRequest& req, const std::string& root);
    // A rust.crates job, which fetches the crates Cargo.lock locks without
    // a command (RUST-003), with the request's paths relative to root.
    RunResult runRustCrates(const RunRequest& req, const std::string& root);
    // What a job that fetches by a lock file (go.modules, rust.crates) does:
    // the workspace files its fingerprint covers by their contents, what
    // else it covers, the directory below ${out} it writes, and the fetch
    // into that directory, with a temp directory (GO-003, RUST-003).
    struct LockfileFetch {
        std::vector<std::string> inputs;
        std::vector<std::vector<std::string>> influences;
        std::string dir;
        // o: how it sends its requests, and where it reports their progress.
        std::function<std::optional<std::string>(const std::string& dir, const std::string& tmp, const download::Options& o)> fetch;
    };
    // Runs one: its fingerprint, its lookup, and the fetch outside any
    // sandbox and without a command or CPUs (ENGINE-005).
    RunResult runLockfileFetch(const RunRequest& req, const std::string& root, const LockfileFetch& f);
    // The credentials of this machine's downloads (DOWNLOAD-003): its
    // configuration's credentials, whose secrets it looks up (SANDBOX-007).
    std::shared_ptr<download::Credentials> credentials() const;
    // A cmake.import or meson.import job, which runs no command (CMAKE-002,
    // MESON-002).
    RunResult runImport(const RunRequest& req);
    // rule.ninja's import job (NINJA-001), which reads a Ninja build file
    // of the workspace, of another job's output or of a dependency's
    // artifact.
    RunResult runNinjaImport(const RunRequest& req, const std::string& root);
    // Lets the edges of a graph name the toolchain's files that a job reads
    // (CMAKE-002 rule 7, MESON-002 rule 7, NINJA-001 rule 6).
    static void allowToolchain(const Toolchain& t, cmake::ninja::ImportOptions& o);
    // A googletest.report job, which merges the reports of a program's
    // googletest.suite jobs without a command (CXX-008).
    RunResult runReport(const RunRequest& req);
    std::variant<std::vector<cmake::native::CreatedJob>, std::string> createdTests(const RunRequest& req, const ident::Digest& fp, const std::string& listing);
    // A coverage.report job (COVERAGE-001 rules 8 to 15), which Jolt runs
    // itself.
    RunResult runCoverageReport(const RunRequest& req, const std::string& root);
    // A oci.pull job, which fetches an image without a command
    // (DOCKER-002), and a oci.push job, which uploads one and is never
    // looked up or published (DOCKER-003).
    RunResult runOciPull(const RunRequest& req);
    RunResult runOciPush(const RunRequest& req);
    // An http.put job, which uploads a file without a command and, as
    // oci.push, is never looked up or published (PUBLISH-001), with a
    // workspace file relative to root.
    RunResult runHttpPut(const RunRequest& req, const std::string& root);
    // A github.release job, which creates a GitHub release and attaches
    // its assets without a command and, as http.put, is never looked up or
    // published (PUBLISH-001), with workspace files relative to root.
    RunResult runGithubRelease(const RunRequest& req, const std::string& root);
    // The sbom.license and sbom jobs, which Jolt performs itself (SBOM-001,
    // src/engine/sbom_run.cpp).
    RunResult runSbomLicense(const RunRequest& req, const std::string& root);
    RunResult runSbom(const RunRequest& req);
    // The k8s.manifests, k8s.images, k8s.validate and helm.pull jobs, which
    // Jolt performs itself (K8S-001, K8S-004, K8S-005, K8S-006,
    // src/engine/k8s_run.cpp), with workspace paths relative to root.
    RunResult runK8s(const RunRequest& req, const std::string& root);
    // An oci.build job, which assembles an image without a command
    // (DOCKER-001), with the request's paths relative to root.
    RunResult runOciBuild(const RunRequest& req, const std::string& root);
    // A Dockerfile RUN step (DOCKER-004): its command in the sandbox, on the
    // stage's file system before it, and what it changed as its layer.
    RunResult runOciRun(const RunRequest& req, const std::string& root);
    // How an oci.build or oci.run job's ADD fetches a URL and checks a git
    // repository out, as http and git jobs do (DOCKER-005).
    void ociFetchers(oci::BuildInput& in) const;
    // The job that assembles an image index from each platform's image
    // (DOCKER-006).
    RunResult runOciIndex(const RunRequest& req, const oci::BuildJob& bj);
    // The candidate headers of a cmake.edge job with a depfile (CMAKE-002,
    // IDENT-002): the files of srcdir and of the configure job's artifact,
    // by their keys in include records, once per srcdir and configure job;
    // of a ninja.edge job, which has no configure job, those of srcdir, its
    // build directory (NINJA-001 rule 9).
    struct CandidateSet {
        std::string summary;  // what the base fingerprint covers: their paths
        // A key's content: from an artifact's manifest, or a workspace file's.
        std::map<std::string, std::variant<ident::Digest, std::string>> files;
    };
    std::map<std::string, std::shared_ptr<const CandidateSet>> candidateSets_;
    // The set; nothing if an artifact it lists isn't in the local cache; or an error.
    std::variant<std::shared_ptr<const CandidateSet>, std::monostate, std::string> candidateSet(const RunRequest& req, const std::string& root,
                                                                                               const dsl::Value& srcdir,
                                                                                               const dsl::Value* configured);
    // A job's candidate headers in its order, as the runs of values they
    // are: a list in runs (dsl::RunList), as a task's headers and its
    // dependencies' are, isn't made for it.
    struct CandidateView {
        std::vector<std::span<const dsl::Value>> runs;
        std::vector<std::size_t> ends;  // parallel to runs: the count up to and with each
        CandidateView() = default;
        explicit CandidateView(std::span<const dsl::Value> values);
        explicit CandidateView(const dsl::CowVector<dsl::Value>& list);
        std::size_t size() const { return ends.empty() ? 0 : ends.back(); }
        bool empty() const { return size() == 0; }
        const dsl::Value& operator[](std::size_t k) const;
        // fn(k, value) of each, in order, until one returns false: whether
        // none did.
        template <class F>
        bool Each(F&& fn) const {
            std::size_t k = 0;
            for (const auto& run : runs) {
                for (const dsl::Value& v : run) {
                    if (!fn(k++, v)) return false;
                }
            }
            return true;
        }
    };
    // The candidate headers of a compile (IDENT-002), as every compile with
    // the same ones shares them, once per build: their keys in include
    // records, sorted, which its base fingerprint covers and include records
    // are matched against, and which of them are checked for each compile.
    // Contents are looked up only for the headers of include records, and
    // for all of them once the compile runs. The keys are held once, as
    // the bytes the fingerprint covers, and the candidates themselves
    // where the job has them: a task with thousands of headers below it
    // has thousands of compiles' worth of these.
    struct CandidateList {
        // The keys, sorted, as ident::EncodedStrings gives them.
        std::shared_ptr<const std::string> encoded;
        // Parallel to at: where each sorted key's bytes start in encoded.
        std::vector<std::size_t> starts;
        // Each sorted key's position in the job's candidates, the last
        // one's of equal keys.
        std::vector<std::uint32_t> at;
        // In the job's order, the candidates that aren't files of the
        // workspace index's snapshot (generated ones, files outside it),
        // and the first one the snapshot has as unreadable, if any, after
        // which none: the others' contents are known without an error.
        std::vector<std::uint32_t> checked;

        std::size_t size() const { return at.size(); }
        std::string_view Key(std::size_t sorted) const;
        // The position in the job's candidates of the one with this key,
        // the last of them; nothing if none has it.
        std::optional<std::uint32_t> Find(std::string_view key) const;
    };
    const keep::Store* keptFps_ = nullptr;
    bool checkKeptFps_ = false;
    // A task instance's kept fingerprints, read once when its first compile
    // is looked up: one read for them all, not one for each compile.
    struct KeptGroup {
        gopp::sync::Mutex mu;
        std::string instance;
        bool loaded = false;
        bool dirty = false;
        KeptFingerprints jobs;
    };
    struct KeptUse {
        std::shared_ptr<KeptGroup> group;
        std::string job;
        ident::Digest key{};
        KeptFingerprint kept;
    };
    gopp::sync::Mutex keptGroupsMu_;
    std::map<std::string, std::shared_ptr<KeptGroup>> keptGroups_;
    std::vector<KeptUse> keptUses_;
    std::shared_ptr<KeptGroup> keptGroup(const std::string& instance);
    // One hash of a list of candidate headers, each one's path and content
    // now (IDENT-004 rules 2 and 3): once in a build for the storage the
    // compiles of a task share, while the jobs that generate some of them
    // have the fingerprints they had. Nothing if one can't be read, or its
    // producer's artifact isn't in the local cache.
    struct CandidateContent {
        gopp::sync::Mutex mu;
        // Holds the storage, which keeps its address from being reused; a
        // list kept as what it adds to another isn't made for it.
        dsl::CowVector<dsl::Value> list;
        // Each candidate's number among the build's candidates
        // (CandidateElements), in order: of a list that is kept as what it
        // adds to another, the numbers of that one's runs and of its own
        // values. Nothing of it changes once made.
        gopp::sync::Mutex idsMu;
        std::atomic<bool> idsMade{false};
        bool idsFailed = false;
        std::vector<std::uint32_t> ids;
        // Of every candidate's producer and path and the workspace ones'
        // contents, made ahead of the lookups; the generated ones, by
        // position; whether a workspace one can't be read.
        bool prepared = false;
        // prepared, readable and with no generated candidate: workspace is
        // the hash, and nothing of the entry changes any more.
        std::atomic<bool> final{false};
        bool unreadable = false;
        ident::Digest workspace{};
        std::vector<std::uint32_t> generated;
        // Whether a workspace candidate isn't a file of the workspace
        // index's snapshot, and the directories of those that are, each
        // once (candidateDirs_); made with workspace.
        bool outside = false;
        std::vector<std::uint32_t> dirs;
        std::vector<std::string> generatedBy;  // the generated ones' producers, each once
        std::vector<std::pair<std::string, ident::Digest>> producers;
        std::optional<ident::Digest> hash;
    };
    std::map<std::pair<const void*, std::string>, std::shared_ptr<CandidateContent>> candidateContents_;
    // Every candidate of the build once, by its producer and path below a
    // root, with the hash of those and, for a workspace file, its content:
    // a header that thousands of lists hold is looked up and hashed once.
    struct CandidateElements;
    std::map<std::string, std::shared_ptr<CandidateElements>> candidateElements_;  // by root
    std::shared_ptr<CandidateElements> candidateElements(const std::string& root);
    std::optional<std::uint32_t> candidateId(CandidateElements& of, const std::string& root, const dsl::Value& c);
    // The entry of a storage, made if there is none.
    std::shared_ptr<CandidateContent> candidateEntry(const void* storage, const std::string& root);
    // Makes entry's ids: of list if it has storage, otherwise of candidates.
    // False if a candidate can't be numbered.
    bool candidateIds(const std::shared_ptr<CandidateContent>& entry, const dsl::CowVector<dsl::Value>* list, std::span<const dsl::Value> candidates,
                      const std::string& root, CandidateElements& of);
    std::optional<ident::Digest> candidateContentOf(const std::shared_ptr<CandidateContent>& entry, const dsl::CowVector<dsl::Value>* list,
                                                    std::span<const dsl::Value> candidates, const std::string& root,
                                                    const std::map<std::string, ident::Digest>* producers, CandidateDirs* dirs = nullptr);
    std::map<std::pair<const void*, std::string>, std::shared_ptr<gopp::sync::Mutex>> candidateListsMaking_;
    // The contents of an artifact's files by their paths, read once in a
    // build for every list of candidates that has headers of it: an
    // artifact under a fingerprint doesn't change (CACHE-INV-001).
    using ArtifactFiles = std::unordered_map<std::string, ident::Digest>;
    struct ArtifactRead {
        gopp::sync::Mutex mu;
        std::shared_ptr<const ArtifactFiles> files;
        ident::Digest content{};  // of files, by path
    };
    std::map<ident::Digest, std::shared_ptr<ArtifactRead>> artifactReads_;
    // The directories that hold nothing but workspace files a job reads,
    // which its sandbox shows whole (SANDBOX-001 rule 16).
    WholeDirs wholeDirs_;
    // Which of a plan's directories a map of what is staged where shows
    // whole under deps/, in place of a copy of each file: found once for
    // the jobs that share the plan and the map, as a task's compiles do.
    struct WholeStaged {
        struct View {
            std::uint32_t dir;  // in the plan's dirs
            std::string at;     // below deps/
            bool relative;      // the map names its files from the workspace root
        };
        std::vector<View> views;
    };
    struct WholeStagedEntry {
        gopp::sync::Mutex mu;
        std::weak_ptr<const WholeDirPlan> plan;
        std::weak_ptr<const std::map<std::string, std::string>> staged;
        std::shared_ptr<const WholeStaged> made;
    };
    // The directories of a map of what is staged where that hold one
    // producer's files and nothing else, which are shown as views of its
    // artifact (ADR-0020): by the map, which the jobs of a task instance
    // share.
    struct StagedNames {
        gopp::sync::Mutex mu;
        std::weak_ptr<const std::map<std::string, std::string>> staged;
        std::shared_ptr<const std::map<std::string, std::string>> by_name;
    };
    gopp::sync::Mutex stagedNamesMu_;
    std::map<const void*, std::shared_ptr<StagedNames>> stagedNames_;
    gopp::sync::Mutex wholeStagedMu_;
    std::map<std::pair<const void*, const void*>, std::shared_ptr<WholeStagedEntry>> wholeStaged_;
    std::shared_ptr<const ArtifactFiles> artifactFiles(const ident::Digest& fingerprint);
    // Of a list that is the whole of a storage, which isn't made for it;
    // of candidates that have no storage of their own.
    std::optional<ident::Digest> candidateContent(const dsl::CowVector<dsl::Value>& list, const std::string& root,
                                                  const std::map<std::string, ident::Digest>* producers, CandidateDirs* dirs = nullptr);
    std::optional<ident::Digest> candidateContent(std::span<const dsl::Value> candidates, const std::string& root,
                                                  const std::map<std::string, ident::Digest>* producers, CandidateDirs* dirs = nullptr);
    gopp::sync::Mutex candidateListsMu_;
    // The directories of the workspace candidates that are files of the
    // workspace index's snapshot, each numbered once in a build.
    gopp::sync::Mutex candidateDirsMu_;
    std::unordered_map<std::string, std::uint32_t> candidateDirIds_;
    std::vector<std::string> candidateDirs_;
    std::uint32_t candidateDir(std::string_view dir);
    std::map<ident::Digest, std::shared_ptr<const CandidateList>> candidateLists_;  // by the candidates and root
    // The same lists by the storage the compiles of a task share (CXX-002),
    // with that storage, which keeps its address from being reused: every
    // compile of a task finds its list without hashing every candidate
    // again.
    std::map<std::pair<const void*, std::string>,
             std::pair<std::shared_ptr<const std::vector<dsl::Value>>, std::shared_ptr<const CandidateList>>>
        candidateListsByStorage_;
    // The candidates of a compile whose own ones precede its task's shared
    // list (own, then shared), as one storage that every compile with the
    // same own candidates and the same shared list gets: by the shared
    // list's storage, which is kept, and the own candidates. Such compiles
    // then find their list by that storage, without a copy of the
    // candidates, and a hash of them all, for each.
    std::map<std::pair<const void*, ident::Digest>,
             std::pair<std::shared_ptr<const std::vector<dsl::Value>>, std::shared_ptr<const std::vector<dsl::Value>>>>
        joinedCandidates_;
    std::shared_ptr<const std::vector<dsl::Value>> joinedCandidates(std::span<const dsl::Value> own,
                                                                    const std::shared_ptr<const std::vector<dsl::Value>>& shared);
    // Of candidates that are the whole of a storage, which may be a list
    // that isn't made: the list made for that storage; of others, by their
    // content.
    std::shared_ptr<const CandidateList> candidateList(const CandidateView& candidates, const std::string& root,
                                                       const std::shared_ptr<const std::vector<dsl::Value>>& storage = nullptr);
    std::shared_ptr<const CandidateList> candidateListByContent(const CandidateView& candidates, const std::string& root);
    std::shared_ptr<const CandidateList> makeCandidateList(const CandidateView& candidates, const std::string& root);
    // Completes a job's influences with its outputs, the build's salt and
    // its taint, gives res their fingerprint, and looks it up: true if that
    // answers the request, false if the job is to run. Without use_cache it
    // runs even if the cache has it.
    bool lookedUp(const RunRequest& req, ident::JobInfluences& inf, RunResult& res, bool use_cache = true);
    void debug(const std::string& line) const {
        if (debug_) debug_(line);
    }

    // What a gcc or clang toolchain from a task (DSL-016) reports for jolt
    // compdb (IDE-002 rule 7): its target, and the system include
    // directories of its C++ and its C driver, in their search order, as
    // paths of the staging directory of the compile that asked.
    struct TaskToolchainReport {
        std::string target;
        std::vector<std::string> cxx_include_dirs, c_include_dirs;
    };
    // Runs the toolchain's drivers with -E -v in a sandboxed job of its
    // own, toolchain.discover, in the sandbox of the compile staged at
    // stage (spec, with its job's paths) with env as its environment:
    // the toolchain's artifact and what the toolchain task exports
    // (exported). Its result is kept in the local cache as a job's artifact,
    // under a fingerprint of the toolchain's identity and exported, and
    // reused by every later compile that asks, in this process or another.
    std::variant<TaskToolchainReport, std::string> taskToolchainReport(const RunRequest& req, const Toolchain& t, const sandbox::Spec& spec,
                                                                       const std::vector<std::pair<std::string, std::string>>& env,
                                                                       const std::vector<const ExportedEnv*>& exported, const std::string& stage,
                                                                       const std::function<std::string(std::string)>& inJob,
                                                                       const std::function<std::string(const std::string&)>& fromJob);
    gopp::sync::Mutex taskReportsMu_;  // held while a toolchain from a task reports

    // The library directories that the C++ driver of a toolchain from a
    // task reports (-print-search-dirs, with --sysroot of sysroot if it
    // isn't empty), in its order, as paths of the staging directory of the
    // job that asked: the driver runs in that job's sandbox (spec), never
    // outside one, once per toolchain in this process (DSL-034 rule 6).
    // cxx and sysroot are paths of the staging directory.
    std::variant<std::vector<std::string>, std::string> toolchainLibraryDirs(const std::string& key, const sandbox::Spec& spec, const std::string& cxx,
                                                                             const std::string& sysroot, const std::string& stage,
                                                                             const std::function<std::string(std::string)>& inJob,
                                                                             const std::function<std::string(const std::string&)>& fromJob);
    gopp::sync::Mutex libraryDirsMu_;
    // By toolchain: each directory relative to the staging directory
    // (true) or as it is.
    std::map<std::string, std::vector<std::pair<bool, std::string>>> libraryDirs_;

    gopp::sync::Mutex mu_;
    gopp::sync::Mutex discoverMu_;  // held while a toolchain is discovered
    // By configuration name and execution platform (toolchainKey): the
    // builtin configuration host has one for each execution platform
    // (RUST-001 rule 8).
    std::map<std::string, std::variant<Toolchain, std::string>> toolchains_;
    // With --remote, this machine's own, for local jobs (DIST-006).
    std::map<std::string, std::variant<Toolchain, std::string>> ownToolchains_;
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> libs_;  // shared libraries of an executable, or of a shared object with a loader

    // The toolchain of a configuration; with own, this machine's even with
    // --remote (DIST-006).
    std::variant<Toolchain, std::string> toolchain(const dsl::Config& c, bool own = false);
    // What this process found of a language's toolchains, each by the name
    // of its configuration.
    template <class T>
    struct LanguageToolchains {
        gopp::sync::Mutex mu;  // held while one is discovered
        std::map<std::string, std::variant<T, std::string>> found;
        std::map<std::string, std::variant<T, std::string>> own;  // with --remote, this machine's (DIST-006)
    };
    template <class T>
    std::variant<T, std::string> languageToolchain(LanguageToolchains<T>& known, const char* kind, const dsl::Config& c, bool own,
                                                   const std::function<std::variant<T, std::string>()>& discover);
    template <class T, class Find>
    std::variant<T, std::string> discoverLanguage(const dsl::Config& c, const LanguageSpec& spec, Find find);
    // The go toolchain of a configuration, found on this machine's PATH and
    // identified once per build (IDENT-001 rule 15, GO-001); with --remote,
    // with the identity the scheduler chose (DIST-001), unless own.
    std::variant<ident::GoToolchain, std::string> goToolchain(const dsl::Config& c, bool own = false);
    std::variant<ident::GoToolchain, std::string> discoverGo(const dsl::Config& c);
    LanguageToolchains<ident::GoToolchain> go_;
    // The rust toolchain of a configuration, found on this machine's PATH
    // and identified once per build (RUST-001); with --remote, as for go.
    std::variant<ident::RustToolchain, std::string> rustToolchain(const dsl::Config& c, bool own = false);
    std::variant<ident::RustToolchain, std::string> discoverRust(const dsl::Config& c);
    LanguageToolchains<ident::RustToolchain> rust_;
    // The zig toolchain of a configuration, found on this machine's PATH and
    // identified once per build (ZIG-001); with --remote, as for go.
    std::variant<ident::ZigToolchain, std::string> zigToolchain(const dsl::Config& c, bool own = false);
    std::variant<ident::ZigToolchain, std::string> discoverZig(const dsl::Config& c);
    LanguageToolchains<ident::ZigToolchain> zig_;
    // The JDK of a configuration's java toolchain, found on this machine's
    // PATH and identified once per build (JAVA-001); with --remote, as for
    // go.
    std::variant<ident::JavaToolchain, std::string> javaToolchain(const dsl::Config& c, bool own = false);
    std::variant<ident::JavaToolchain, std::string> discoverJava(const dsl::Config& c);
    LanguageToolchains<ident::JavaToolchain> java_;
    // The node toolchain of a configuration, found on this machine's PATH
    // or the build's Nix environment's (NODE-001 rule 1).
    std::variant<ident::NodeToolchain, std::string> nodeToolchain(const dsl::Config& c, bool own = false);
    std::variant<ident::NodeToolchain, std::string> discoverNode(const dsl::Config& c);
    LanguageToolchains<ident::NodeToolchain> node_;
    // The interpreter of a configuration's python toolchain, found on this
    // machine's PATH and identified once per build (PYTHON-001); with
    // --remote, as for go.
    std::variant<ident::PythonToolchain, std::string> pythonToolchain(const dsl::Config& c, bool own = false);
    std::variant<ident::PythonToolchain, std::string> discoverPython(const dsl::Config& c);
    LanguageToolchains<ident::PythonToolchain> python_;
    // The interpreter of a configuration's perl toolchain, or of the
    // builtin perl if it names none, found on this machine's PATH and
    // identified once per build (PERL-001 rules 1 and 11); with --remote,
    // as for go.
    std::variant<ident::PerlToolchain, std::string> perlToolchain(const dsl::Config& c, bool own = false);
    std::variant<ident::PerlToolchain, std::string> discoverPerl(const dsl::Config& c);
    LanguageToolchains<ident::PerlToolchain> perl_;
    // The SDK of a configuration's dotnet toolchain, found on this
    // machine's PATH and identified once per build (DOTNET-001); with
    // --remote, as for go.
    std::variant<ident::DotnetToolchain, std::string> dotnetToolchain(const dsl::Config& c, bool own = false);
    std::variant<ident::DotnetToolchain, std::string> discoverDotnet(const dsl::Config& c);
    LanguageToolchains<ident::DotnetToolchain> dotnet_;
    // The installed toolchain of this machine that a configuration names,
    // with discoverMu_ held.
    std::variant<Toolchain, std::string> discoverToolchain(const dsl::Config& c);
    // A host program as a job of the configuration finds it (DSL-015): once
    // per build for each workspace, name, configuration and PATH.
    std::variant<Host, std::string> host(const std::string& workspace, const std::string& name, const dsl::Config& c);
    std::variant<Host, std::string> findHost(const std::string& workspace, const std::string& name, const dsl::Config& c);
    gopp::sync::Mutex hostsMu_;
    std::map<std::string, Host> hostsFound_;
    std::vector<std::string> sharedLibraries(const std::string& exe, const std::string& loader_of = {});
#if defined(_WIN32)
    // This executable under a helper's name (jolt-go, pkg-config), at a
    // path of its own, as the sandbox can't show it at another there
    // (SANDBOX-001 rule 18): a link to a copy of it, which the first job
    // that needs one makes in a staging directory held while this executor
    // lives. A copy, not a link to the executable itself, whose ACL would
    // be shared and which can't be removed on Windows while it runs.
    struct HelperError {
        std::string why;
    };
    std::variant<std::string, HelperError> helperProgram(const std::string& name);
    gopp::sync::Mutex helpersMu_;
    std::unique_ptr<cache::Stage> helpers_;
#endif
    std::map<std::string, std::optional<std::string>> syslibFiles_;  // by driver and name
    std::optional<std::string> syslibFile(const Toolchain& t, const std::string& name);
    // A system library's pkg-config module, resolved on this machine by
    // Jolt's pkg-config, once per build (PKGCONFIG-002): what it gives, and
    // the include and library directories its flags name.
    struct SyslibModule {
        pkgconfig::Resolved resolved;
        std::vector<std::string> include_dirs;  // of -I in its cflags
        std::vector<std::string> lib_dirs;      // of -L in its libs
    };
    std::map<std::string, std::variant<std::shared_ptr<const SyslibModule>, std::string>> syslibModules_;  // by driver and module
    // Inside an image (SANDBOX-008), found in the image's PKG_CONFIG_PATH,
    // the directories of its toolchain and pkg-config's default
    // directories (pkgconfig::SyslibSearchDirs), with paths inside it.
    std::variant<std::shared_ptr<const SyslibModule>, std::string> syslibModule(const Toolchain& t, const std::string& module,
                                                                                const Root* image = nullptr);
    // The identity of an include directory's files, by their paths in it
    // and their contents, once per build (PKGCONFIG-002, IDENT-001).
    std::map<std::string, ident::Digest> includeDirs_;
    ident::Digest includeDir(const std::string& dir);
    // The include directories of the toolchain's pkg-config search, and
    // PKG_CONFIG_PATH: the build's Nix environment's, or this process's.
    std::optional<std::string> pkgConfigPath() const;
};

}  // namespace jolt::engine
