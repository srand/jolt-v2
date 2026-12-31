// Rules, host programs, and evaluating a task instance through the rules it
// uses into the jobs they declare (DSL-008, DSL-015).
#pragma once

#include "keep/tag.hpp"
#include "dsl/ast.hpp"
#include "dsl/config.hpp"
#include "dsl/eval.hpp"
#include "dsl/task.hpp"
#include "dsl/value.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::dsl {

// Whether a "/"-separated path matches a glob pattern (* and ? within a
// part, ** across parts), as file blocks match sources (DSL-012).
bool GlobMatch(std::string_view pattern, std::string_view path);

struct RuleDef {
    std::string name;
    std::string file;
    Pos pos;
    const Stmt* stmt = nullptr;
    std::shared_ptr<const File> ast;
    // Its family (DSL-008): the first part of its name.
    std::string family;
    // The addresses its params declare with from <address>, by short name.
    std::map<std::string, std::string> addresses;
};

// The task-scope address of a rule's param (DSL-008): the address it declares
// with from <address>, else <family>.<param>.
std::string Address(const RuleDef& def, const std::string& param);

// A host program definition (DSL-015): host <name> [{ path = "..."  dirs = [...] }].
struct HostDef {
    std::string name;
    std::string file;
    Pos pos;
    const Stmt* stmt = nullptr;
    std::shared_ptr<const File> ast;
    // Its dirs as a client evaluated them, with switch applied and entries
    // as written, for the worker that runs a cluster job (DSL-015, DIST-001);
    // stmt isn't evaluated then.
    std::optional<std::vector<std::string>> evaluated_dirs;
    // Its path, if it has one, as evaluated_dirs (DSL-046).
    std::optional<std::string> evaluated_path;
};

// What is wrong with a host program's path (DSL-046 rule 7), if anything.
std::optional<std::string> HostPathError(const std::string& name, const std::string& path);

// A system library definition (DSL-018): syslib <name> { libs = [...] },
// or syslib <name> { pkgconfig = "<module>" } (PKGCONFIG-002).
struct SysLibDef {
    std::string name;
    std::string file;
    Pos pos;
    std::vector<std::string> libs;  // names, as -l takes them
    std::string pkgconfig;          // the pkg-config module that describes it, instead of libs
    const Stmt* stmt = nullptr;     // for its documentation (ENGINE-009)
    std::shared_ptr<const File> ast;
};

struct RuleFile {
    std::vector<RuleDef> rules;
    std::vector<HostDef> hosts;
    std::vector<SysLibDef> syslibs;
    std::vector<ToolchainDef> toolchains;  // DSL-023
};

// The rule, host, syslib and toolchain blocks of a parsed *.rules file. A
// rule declares its params by short names (DSL-008).
std::variant<RuleFile, Error> CollectRules(std::shared_ptr<const File> f);

// A job that a rule declares (DSL-008).
// The CPUs, memory and time a job needs (DSL-014). They are never part of
// its fingerprint (IDENT-INV-001).
struct Resources {
    std::int64_t cpus = 1;
    std::optional<std::int64_t> memory;  // bytes; none reserved if unset
    std::int64_t timeout = 3600;         // seconds, 1 h by default (SANDBOX-003)
};

struct DeclaredJob {
    std::string id;     // unique in the task instance: <rule>#<n>
    std::string kind;   // "job", or a primitive such as cxx.compile
    std::string rule;
    std::string file;   // where the job block is
    Pos pos;
    // Paths: workspace files or outputs of other jobs. A compile's end with
    // its task's candidate headers, which its other compiles share (IDENT-002).
    ValueList inputs;
    std::vector<std::string> outputs;  // relative to the job's ${out}
    // Arguments, each a string with placeholders and paths. Like a list
    // value's items, shared by the job's copies until one is changed.
    [[=keep::beside]] CowVector<Value> run;
    // A plain job's candidates and depfile (IDENT-002): files it may read,
    // which count in its base fingerprint by path only, and the dependency
    // file, relative to its ${out}, in which its command names those it
    // read. A job has both or neither.
    CowVector<Value> candidates;
    std::string depfile;
    // A command of several commands, run one after the other (CMAKE-001):
    // each step's name and how many arguments of run are its. Empty for a
    // job of one command.
    std::vector<std::pair<std::string, std::size_t>> steps;
    // Absolute paths of programs the command runs that aren't found through
    // PATH, as /bin/sh, which make and ninja run; they are identified like
    // host programs (CMAKE-001, DSL-015).
    std::vector<std::string> system_programs;
    // Files that Jolt writes into the job's ${tmp} before its command runs,
    // each a name and its lines, which hold placeholders and paths as
    // arguments do and are part of its fingerprint: a compile's module
    // mapper (CXX-006).
    std::vector<std::pair<std::string, std::vector<Value>>> files;
    std::vector<std::string> tools;    // tool names its commands may use
    std::vector<std::string> hosts;    // host programs its commands may use
    // The capabilities its rule grants it (SANDBOX-004), such as
    // "network", sorted: with network it uses the machine's network.
    std::vector<std::string> caps;
    // For a primitive such as cxx.compile (CXX-004): its fields as
    // evaluated, and for a compile, the language it compiles.
    std::map<std::string, Value> fields;
    std::string language;
    Resources resources;
    // When it runs (ENGINE-018), neither part of its fingerprint: whether
    // the jobs of its task instance with keep_going or after_failure still
    // run when it fails, and whether it runs after the jobs whose outputs
    // it reads have ended, whatever their end.
    bool keep_going = false;
    bool after_failure = false;
    // It writes the output directory a for each over outputs("<dir>/<pattern>")
    // of its rule reads (DSL-031): it creates that for each's jobs once it
    // has run or hit. Never part of its fingerprint.
    bool creates_for_each = false;
};

// The ${tmp} file of a job that a for each over outputs("<dir>/<pattern>")
// created (DSL-031 rule 5): its lines name its rule, its job block's
// location, its loop variable's path and its creating job, so that its
// fingerprint covers them, and tell the machine that runs it to count the
// creating job's files among its inputs by content.
inline constexpr const char* CreatedJobFile = ".jolt-created";

// The text of the path that stands, in a list that outputs(<ext>) returned
// before a for each's jobs are created, for their outputs with that
// extension (DSL-031 rule 10): it follows this prefix, and its producer is
// the creating job. Not a path a job can declare.
inline constexpr const char* CreatedOutputsPrefix = "\001created\001";

// Whether v stands for the outputs of the jobs a for each creates, and the
// extension it selects if so (DSL-031 rule 10).
bool IsCreatedOutputs(const Value& v, std::string* ext = nullptr);

// A for each over outputs("<dir>/<pattern>") in a rule's body (DSL-031):
// one job per file that its creating job writes below dir and pattern
// matches, created once that job has run or hit.
struct CreatingForEach {
    std::string creating;  // the creating job's id
    std::string dir;       // its output directory, with its trailing "/"
    std::string pattern;   // as written, as "suites/*.txt"
    std::string rule;
    std::string file;      // where the for each is
    Pos pos;
};

// Checks the files that a creating job's artifact holds below the output
// directory of a for each, paths relative to its ${out} (DSL-031 rule 8):
// the ones pattern matches, sorted, or the error that fails the creating
// job, naming a file whose name has a character outside A-Z, a-z, 0-9, '.',
// '_', '-', '+' and '/', a segment "." or "..", or more than 255 bytes, or
// the count of matches over the limit.
std::variant<std::vector<std::string>, std::string> CreatedFiles(const CreatingForEach& f, const std::vector<std::string>& files);
inline constexpr std::size_t MaxCreatedFiles = 10000;

// Two jobs of a task instance that declare the same output (DSL-031 rule
// 9): the error naming the output and both jobs' locations, for the first
// job of added whose output a job of before, or an earlier one of added,
// declares; nothing when there is none.
std::optional<std::string> SameOutput(const std::vector<DeclaredJob>& before, const std::vector<DeclaredJob>& added);

// A tool declaration (DSL-008): tool <name> = task <dependency>, or a tool
// param whose value is task <task>[@<config>], param; name is then the key
// its jobs' ${tool:<key>} placeholders use.
struct ToolRef {
    std::string name;
    DepRef dep;
    std::string param{};
};

// A named artifact's fields (DSL-009), such as headers { files, incpaths, defines }.
using ArtifactFields = std::map<std::string, Value>;

// An environment variable a task exports (DSL-016): NAME = "value", or
// NAME += ["entry", ...]. Values may hold the placeholder ${root}, for where
// the task's outputs are staged.
struct EnvExport {
    std::string name;
    std::string op;             // "=" or "+="
    std::vector<Value> values;  // one for =, the entries for +=
    std::string file;
    Pos pos;
};

// Where a rule param's value came from, for jolt inspect (ENGINE-009): its
// last contribution, and whether others built the value too. It is never
// part of a fingerprint (IDENT-INV-001).
struct ValueOrigin {
    // use_block, task, preset, class, component, base_task, provided or
    // default, as contracts/inspect.schema.json names them.
    std::string kind = "default";
    std::string name;  // the task, preset, class, component, base task or providing rule
    std::string file;
    Pos pos;
    bool others = false;
};

// A rule's params with their final values and origins (ENGINE-009).
struct RuleParamValue {
    std::string name;
    Value value;
    ValueOrigin origin;
};
struct RuleParams {
    std::string rule;
    std::vector<RuleParamValue> params;  // in the order the rule declares them
};

// A source's per_file params whose value differs from the task-wide one,
// each with the last file block that changed it (DSL-012, ENGINE-009).
struct PerFileValue {
    std::string name;
    Value value;
    std::string file;
    Pos pos;
};
struct PerFileValues {
    Value source;
    std::vector<PerFileValue> params;
};

struct TaskEvaluation {
    // Shared storage: what records the evaluation, what keeps it and the
    // jobs the session declares of it hold the same jobs, not copies.
    CowVector<DeclaredJob> jobs;
    std::map<std::string, ArtifactFields> exports;  // its own named artifacts, by name
    // Its session artifacts, by name (ENGINE-016): never an artifact under
    // a fingerprint, never read by a job, placed by the client from the
    // jobs that ran.
    std::map<std::string, ArtifactFields> session;
    std::vector<ToolRef> tools;
    std::map<std::string, Value> values;  // the task's values after every rule ran, by name
    std::vector<std::string> env;         // environment variables passed into its jobs (DSL-003)
    std::vector<EnvExport> env_exports;   // its export env block (DSL-016)
    std::vector<std::string> rules;       // the rules it uses, in order (ENGINE-009)
    std::vector<RuleParams> rule_params;  // their params' values and origins (ENGINE-009)
    std::vector<PerFileValues> per_file;  // per-file values where they differ, with inspect only (ENGINE-009)
    // The header sources of its rule.cxx.library and rule.cxx.executable
    // (CXX-012): files of their sources that get no compile, in sources
    // order, each once; jolt compdb gives each an entry (IDE-002 rule 2).
    std::vector<Value> header_sources;
    // The resources of a job of a kind that its jobs create (ADR-0004), as
    // the task's resources blocks set them (DSL-014): by kind, from its block
    // for the kind, then its block for every job; "" for a kind it has no
    // block for. A kind not here gets the defaults.
    std::map<std::string, Resources> created_resources;
    // The component file blocks it has, and whether each matched one of its
    // sources: one that matches no source of any task the component
    // generates is an error (DSL-012).
    struct ComponentFile {
        std::string file;
        Pos pos;
        std::string pattern;
        bool matched = false;
    };
    std::vector<ComponentFile> component_files;
    // The candidate headers lists its compiles share (IDENT-002), each
    // once, for artifacts whose lists are the same to share them rather
    // than hold a copy.
    std::vector<CowVector<Value>> candidate_lists;
    // Its for each blocks over outputs("<dir>/<pattern>") (DSL-031), in the
    // order evaluated, and, when there are any, what declares the jobs of
    // one of them: given its index among them and the files it matched
    // (CreatedFiles), the jobs its body declares for them, in
    // order, or the evaluation error that names the rule's location, the
    // creating job and the file. It evaluates the task again with what it
    // was evaluated with, and may be called from any thread once
    // EvaluateTask has returned.
    std::vector<CreatingForEach> creating;
    // Not kept between builds: a task instance whose jobs create jobs is
    // evaluated in every build (ENGINE-020 rule 5).
    [[=keep::skip]] std::function<std::variant<std::vector<DeclaredJob>, Error>(std::size_t, const std::vector<std::string>&)> create;
};

// Finds a rule or host program by name, waiting if it may still be parsed;
// nothing if there is none.
using RuleLookup = std::function<std::optional<RuleDef>(const std::string&)>;
using HostLookup = std::function<std::optional<HostDef>(const std::string&)>;
using PresetLookup = std::function<std::optional<PresetDef>(const std::string&)>;  // DSL-020

// What a task instance needs for the presets of its configuration's use
// preset lines (DSL-027): the presets of the workspace whose jolt.workspace
// holds the config block, and whether any rule, builtin or of the
// workspace's and its included workspaces' rules directories, declares a
// task-scope address. Without declared, no address is checked.
struct ConfigPresets {
    PresetLookup lookup;
    std::function<bool(const std::string&)> declared;
};

// Checks the presets of a configuration's use preset lines, uses, for the
// configuration named config (DSL-027): an error naming the preset, the
// configuration and the use line for a preset that doesn't exist; for a
// preset it uses that doesn't exist or a cycle of presets, the error a
// task's use preset line gets (DSL-020); and for a value at an address that
// presets.declared says no rule declares and no use block reads, an error
// naming the address, the value's file and line and the configuration.
std::optional<Error> CheckConfigPresets(const std::string& config, const std::vector<Config::PresetUse>& uses, const ConfigPresets& presets);

// The task-scope addresses that the use blocks and export blocks of a task's
// body read on the right sides of their assignments, as cxx.defines, also in
// the cases of switches; a dotted name read there counts as declared
// (DSL-008 rule 11, DSL-009).
// Dotted names that name a result of the task's use lines, or config.<name>,
// aren't addresses.
std::set<std::string> UseBlockReads(const TaskDef& t);

// Evaluates a task instance's body and the rules it uses, in the order of
// its use lines (DSL-008).
// deps is what its rules read as deps: a map from artifact name to fields
// (DSL-009). id_prefix makes the ids of its jobs unique in the build, so
// that generated paths in its exports still name their producers when
// other task instances read them. With inspect, it also finds the values
// jolt inspect shows that the jobs don't need: per_file (ENGINE-009). The
// presets of config's use preset lines apply before everything else the
// task gets, found with config_presets (DSL-027).
std::variant<TaskEvaluation, Error> EvaluateTask(const TaskDef& t, const BoundParams& params, const Config& config,
                                                 const RuleLookup& rules, const HostLookup& hosts, EvalContext ctx,
                                                 const Value& deps = Value::Map({}), const std::string& id_prefix = {},
                                                 const PresetLookup& presets = {}, bool inspect = false,
                                                 const ConfigPresets& config_presets = {});

}  // namespace jolt::dsl
