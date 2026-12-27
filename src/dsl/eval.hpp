// Evaluation of recipe expressions (DSL-002, DSL-003): types, paths, the
// built-in operations and functions, and glob.
#pragma once

#include "dsl/ast.hpp"
#include "dsl/config.hpp"
#include "dsl/source.hpp"
#include "dsl/value.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::dsl {

// Where a local's let, or a loop's variable, is written (DSL-029).
struct LetSite {
    std::string file;
    Pos pos;
    std::string type;  // the declared type, or the type of the value
};

// The ints the range of a param allows, as param jobs: int in 1..64
// declares it (DSL-043): from min to max, both included; a bound left out
// is no limit.
struct IntRange {
    std::optional<std::int64_t> min, max;

    bool Contains(std::int64_t v) const { return (!min || v >= *min) && (!max || v <= *max); }
    // As written in recipes: 1..64, 1.. or ..9.
    std::string Text() const;
    // The limit in words, for an error: from 1 to 64, at least 1 or at most 9.
    std::string Words() const;
};

// Names visible to an expression, innermost first.
class Scope {
public:
    explicit Scope(const Scope* parent = nullptr) : parent_(parent) {}
    void Set(std::string name, Value v) { vars_[std::move(name)] = std::move(v); }
    const Value* Find(const std::string& name) const;
    // Removes a name set in this scope.
    void Erase(const std::string& name) {
        vars_.erase(name);
        sites_.erase(name);
        failed_.erase(name);
    }
    // A local (DSL-029): a name with its value and where its let is.
    void SetLocal(std::string name, Value v, LetSite at) {
        sites_[name] = Site{Site::Kind::local, std::move(at)};
        vars_[std::move(name)] = std::move(v);
    }
    // The let of the local the name is, if it is one where it is visible.
    const LetSite* Local(const std::string& name) const { return site(name, true, Site::Kind::local); }
    // A let later in the block, which a read before it names (DSL-029).
    void SetPending(const std::string& name, LetSite at) { sites_[name] = Site{Site::Kind::pending, std::move(at)}; }
    const LetSite* Pending(const std::string& name) const { return Find(name) ? nullptr : site(name, false, Site::Kind::pending); }
    // A let that couldn't be evaluated where a pass that goes on without
    // such lets met it, the one that finds a task's requires (DSL-029):
    // the let's error, which a read of the local there reports, as the
    // local has no value and its let isn't later; and what the pass reads
    // it for, which the error says after where the read is.
    struct FailedLet {
        Error why;
        std::string reader;
    };
    void SetFailed(const std::string& name, Error why, std::string reader) { failed_[name] = FailedLet{std::move(why), std::move(reader)}; }
    const FailedLet* Failed(const std::string& name) const;
    // A loop's variable, which a let can't hide (DSL-029).
    void SetLoopVar(std::string name, Value v, LetSite at) {
        sites_[name] = Site{Site::Kind::loop, std::move(at)};
        vars_[std::move(name)] = std::move(v);
    }
    const LetSite* LoopVar(const std::string& name) const { return site(name, true, Site::Kind::loop); }
    // The locals visible, by name (for the language server).
    std::map<std::string, LetSite> Locals() const;
    // The allowed values of a param, as param x: string in [...] declares
    // them, which the cases of a switch on it are checked against (DSL-013).
    void SetAllowed(const std::string& name, std::vector<Value> values) { allowed_[name] = std::move(values); }
    // Those of the name as this scope sees it; null if it has none.
    const std::vector<Value>* Allowed(const std::string& name) const;
    // The range of a param that declares one, which the cases of a switch
    // on it are checked against likewise (DSL-043).
    void SetRange(const std::string& name, IntRange range) { ranges_[name] = range; }
    const IntRange* Range(const std::string& name) const;

private:
    struct Site {
        enum class Kind { local, pending, loop };
        Kind kind;
        LetSite at;
    };
    // The innermost site of the name: of the scope that sets it, if bound,
    // else of the innermost scope that has one.
    const LetSite* site(const std::string& name, bool bound, Site::Kind kind) const;

    const Scope* parent_;
    std::map<std::string, Value> vars_;
    std::map<std::string, std::vector<Value>> allowed_;
    std::map<std::string, IntRange> ranges_;
    std::map<std::string, Site> sites_;
    std::map<std::string, FailedLet> failed_;
};

// A read of the disk that an evaluation made, with its answer (ENGINE-020
// rule 2): a later build uses what the evaluation gave only while each of
// its reads has the same answer (DiskAnswer). path is absolute, or for a
// glob its pattern, relative to the workspace root.
struct DiskRead {
    enum class Kind {
        is_file,      // whether a regular file is there, following links: "1" or "0"
        is_dir,       // whether a directory is there, following links: "1" or "0"
        type,         // the type of what is there, a link not followed: its bits, or "-" for nothing
        file,         // a file's content: its hash, or "-" if it can't be opened
        below,        // the regular files below a directory: the hash of their paths
        below_links,  // and the symbolic links
        real,         // a path with its symbolic links resolved
        glob,         // the files a pattern matches: the hash of their paths
    };
    Kind kind = Kind::is_file;
    std::string path;
    std::string answer;
    bool operator==(const DiskRead&) const = default;
};

// The reads of one evaluation, each once.
struct DiskReads {
    std::map<std::pair<DiskRead::Kind, std::string>, std::string> answers;
    void Add(DiskRead::Kind kind, const std::string& path, std::string answer) { answers.insert_or_assign({kind, path}, std::move(answer)); }
};

// What a glob reads of a workspace directory from somewhere else than the
// disk, as the workspace index's snapshot (ENGINE-020 rule 3): calls each
// with the name of every entry directly in the directory rel ("" is the
// workspace root), whether it is a directory, and whether it is a regular
// file (a symbolic link is neither), and returns true; or returns false,
// calling nothing, when it can't say, and the directory is read from the
// disk.
using GlobLister = std::function<bool(const std::string& rel, const std::function<void(std::string_view name, bool dir, bool file)>& each)>;

// The answer of a read now, in the workspace at workspace. A glob reads
// the directories lister lists from it, if one is given.
std::string DiskAnswer(DiskRead::Kind kind, const std::string& path, const std::string& workspace, const GlobLister* lister = nullptr);

// The files under the workspace that a normalized glob pattern matches,
// sorted, without following symbolic links (DSL-003), and the answer that
// stands for them. The directories lister lists are read from it and the
// others from the disk.
std::vector<std::string> GlobMatches(const std::string& workspace, const std::string& pattern, const GlobLister* lister = nullptr);
std::string GlobAnswer(const std::vector<std::string>& matches);

// One call of glob and what it matched: an influence of every job of the
// task that called it (DSL-003).
struct GlobRecord {
    std::string pattern;               // workspace-relative, normalized
    std::vector<std::string> matches;  // workspace paths, sorted
};

// The direct dependencies of a task, which its body reads as
// <task>.<artifact>.<field> (DSL-009).
struct DirectDeps {
    std::string task;                        // the task that requires them, for errors
    std::map<std::string, Value> artifacts;  // by task name: a map of its artifacts to their fields
    // Tasks required through two requires entries, by name: the entries.
    std::map<std::string, std::string> twice;
    // Where each is required (its first requires entry), for errors.
    std::map<std::string, std::pair<std::string, Pos>> entries;
    // Whether a task of that name exists, for the error of reading one that
    // isn't a direct dependency.
    std::function<bool(const std::string&)> task_exists;
};

// The reads of direct dependencies' artifacts that the export blocks of a
// task make, and the direct dependencies that aren't evaluated yet because
// they require the task back (ENGINE-019): a field of one of those reads as
// an empty list until it is.
struct DirectReads {
    struct Read {
        std::string from;      // the artifact whose export block reads
        std::string task;      // the direct dependency, as the task names it
        std::string artifact;  // its artifact
        std::string file;
        Pos pos;
    };
    std::set<std::string> pending;  // direct dependencies, as the task names them
    std::string artifact;           // the artifact whose export block is evaluated, if one is
    std::vector<Read> reads;
};

// A check function (DSL-044): cc.<name>(...) compiles its check as C and
// cxx.<name>(...) as C++ (CXX-019).
struct CheckFunction {
    enum class Result { boolean, integer, string };
    std::string_view name;
    std::size_t args;     // its arguments without a name
    Result result;
    bool links = false;   // it links, and takes ldflags
    bool source = false;  // its argument is a source: its text, or the path of a workspace file
};
std::span<const CheckFunction> CheckFunctions();
const CheckFunction* FindCheckFunction(std::string_view name);
// The language standards a check takes as std, the first the default: the
// values and the default of cxx.c_std for cc and of cxx.std for cxx.
std::span<const std::string_view> CheckStandards(std::string_view language);

// A call of a check function, with the values of its arguments.
struct CheckCall {
    std::string language;           // "c" for cc.<name>, "cxx" for cxx.<name>
    std::string function;           // has_header, sizeof, ...
    std::vector<std::string> args;  // without a name, in order; a source given as a path: the file's text
    std::string source_path;        // compiles and links of a workspace file: its workspace path
    std::vector<std::string> includes, defines, flags, ldflags;
    std::string prefix;
    std::string std;                // never empty: the default if the call names none
    std::vector<std::string> syslibs;  // requires = [syslib.<name>, ...]: the names
    std::string file;               // where the call is written
    Pos pos;

    // The call as a line or an error shows it: cc.has_header("unistd.h").
    std::string Shown() const;
};

// What gives the result of a check call: a bool, an int or a string, as its
// function says, or the error that the evaluation fails with at the call.
using Checker = std::function<std::variant<Value, std::string>(const CheckCall&)>;

// Where an expression is evaluated: the file it is written in, relative to
// the workspace root, and the workspace root on disk, which glob reads.
struct EvalContext {
    EvalContext() = default;
    EvalContext(std::string f, std::string ws = {}, std::vector<GlobRecord>* g = nullptr)
        : file(std::move(f)), workspace(std::move(ws)), globs(g) {}

    std::string file;                   // for example lib/jolt.build
    std::string workspace;              // the workspace root on disk
    std::vector<GlobRecord>* globs = nullptr;  // where glob calls are recorded, if anywhere
    DiskReads* disk = nullptr;                 // where its reads of the disk are recorded, if anywhere (ENGINE-020)
    // The configuration that config.<attribute> reads, if any, and where the
    // attributes read are recorded (DSL-006).
    const Config* config = nullptr;
    std::set<std::string>* config_reads = nullptr;
    // The value is converted to its param's type later, as a task-scope
    // assignment's and a requires entry's binding: a single identifier is
    // kept with its name (NameTag), so that an enum type that lists it
    // takes it as its value (DSL-041 rule 3), and an unknown name is an
    // error only when the value is converted.
    bool bare_names = false;
    // The toolchain of the task's jobs has a sysroot: from its toolchain
    // task, or the configuration's sysroot attribute (DSL-016, CXX-004).
    bool toolchain_sysroot = false;
    // The include and library directories of an msvc toolchain from a task
    // (DSL-016, CXX-004 rule 10): paths of its jobs' outputs.
    std::vector<Value> toolchain_incpaths, toolchain_libpaths;
    // The directory of the task's workspace, relative to the workspace
    // root: an included workspace's (DSL-022), empty for the root's.
    std::string workspace_dir;
    // Functions that only exist where this expression is evaluated, such as
    // outputs() in a rule (DSL-008). Returns nothing for a name it doesn't
    // know; may throw an EvalError.
    std::function<std::optional<Value>(const std::string&, const std::vector<Value>&, Pos)> functions;
    // What performs the check functions (DSL-044), where an expression is
    // evaluated for one task instance; null elsewhere, where a call of one
    // is an error. Shared: a task's for each blocks over outputs() are
    // evaluated again later (DSL-031).
    std::shared_ptr<const Checker> checks;
    // The lists the operator + made, if the evaluation keeps them to give
    // them again (JoinedLists).
    JoinedLists* joined = nullptr;
    // In a task body (not in a rule), its direct dependencies (DSL-009).
    const DirectDeps* direct = nullptr;
    // Where reads of them are recorded when the task is one of several that
    // require each other (ENGINE-019).
    DirectReads* direct_reads = nullptr;
    // The directory relative paths and glob patterns resolve against, when
    // it isn't the file's: a builtin rule file has none, so its paths are
    // relative to the recipe directory of the task that uses the rule
    // (DSL-002), and a class's are relative to the recipe directory of the
    // component that applies it (DSL-010).
    std::optional<std::string> path_dir;
    // The session artifacts no expression reads (ENGINE-016 rule 3): those
    // of the task's dependencies, by name, each with the task that exports
    // it (deps.<name>), and the task's own (exports.<name>); and the task
    // whose expressions read them, for errors.
    const std::map<std::string, std::string>* session_deps = nullptr;
    const std::set<std::string>* session_own = nullptr;
    std::string session_task;
    // In an export block (DSL-009), where "<dir>" / <source>, <source> as
    // "<dest>" and outputs(..., strip = N) place files in the artifact
    // (DSL-037).
    bool export_block = false;
    // In a rule's export block: outputs(<pattern>) with * or ** as the
    // source of a "/" placement (DSL-037 rule 3), the path of the pattern
    // in the output of the job whose output directory it starts with, or
    // an evaluation error.
    std::function<Value(const std::string& pattern, Pos)> placed_pattern;
    // Whether a job of the task produces the path of this producer, as
    // outputs(...) and the results of its use lines (DSL-008): outside an
    // export block, "<dir>" / <source> places such a source at its path in
    // its job's output, as DSL-037 does, and any other source at its name
    // (DSL-039). Unset: no source is the task's own.
    std::function<bool(const std::string& producer)> own_output;
};

// The type a param declares (DSL-002), or an error naming an unknown type.
// tool is a type of a rule's params only (rule_param), never an element
// type; elsewhere it is an error naming the param, if given (DSL-008).
// An optional type T? is allowed where optional_ok, the type of a param or
// a let, and is an error anywhere else and inside a list or a map (DSL-033).
// list<task> is the type of a class's params only (class_param), and an
// error naming the param anywhere else; task isn't a type on its own
// (DSL-038).
std::variant<ValueType, EvalError> TypeFromAst(const Type& t, const std::string& file, const std::string& param = {}, bool rule_param = false,
                                               bool optional_ok = false, bool class_param = false);

// Task references (DSL-038). Whether t is list<task>, whose values Evaluate
// reads as requires lists: each element of a list written in place a
// requires entry, not a read of a name.
bool IsTaskList(const ValueType& t);
// Whether e has the form of a requires entry: a name, a dotted name, or
// one with @<config>, a binding block or private.
bool IsTaskEntry(const Expr& e);
// The file and position where a task reference is written.
std::pair<std::string, Pos> TaskSite(const Value& v);
// The error for the task reference expr in a string.
std::string TaskInString(const std::string& expr);
// A member of a task reference: name, config, private or params; or the
// error naming the member and the members there are.
std::variant<Value, std::string> TaskMember(const Value& v, const std::string& member);

// The error of a read of the session artifact name, which owner exports,
// as <family>.<name> by the task reader (ENGINE-016 rule 3).
std::string SessionReadError(const std::string& family, const std::string& name, const std::string& reader, const std::string& owner);

// Evaluates e. With expected, the value is checked against that type, and a
// string where a path is expected becomes a path relative to the file's
// directory. Errors name the file, line and column.
std::variant<Value, EvalError> Evaluate(const Expr& e, const Scope& scope, const EvalContext& ctx,
                                        const std::optional<ValueType>& expected = std::nullopt);

// The check calls written in stmts whose arguments are all literals, those
// in branches that an evaluation wouldn't take included (DSL-044 rule 7):
// each as an evaluation in ctx would give it to ctx.checks. A call with
// another argument, or with an error, is left for the evaluation.
void LiteralChecks(const std::vector<Stmt>& stmts, const EvalContext& ctx, std::vector<CheckCall>& out);
// Whether an expression is a call of a check function, cc.<name>(...) or
// cxx.<name>(...): its callee names a function, and reads no value.
bool IsCheckCall(const Expr& e);
void LiteralChecks(const Stmt& stmt, const EvalContext& ctx, std::vector<CheckCall>& out);

// The body of the switch statement s that applies (DSL-013): the first case
// whose values include the subject's value, else the default, else null.
// Only the subject is evaluated, so only its configuration reads are
// recorded. Errors for a case value the subject can never have, when the
// subject is a bool, a param with allowed values, or config.os, config.arch
// or config.toolchain, and for a value in two cases.
// The range the declaration of a param of the given type gives it, if it
// declares one (DSL-043). An error of the declaration, at the range: a
// param that isn't an int or int?, or bounds that allow no value.
std::variant<std::optional<IntRange>, EvalError> RangeOf(const Stmt& param, const ValueType& type, const std::string& file);

std::variant<const Body*, EvalError> MatchSwitch(const Stmt& s, const Scope& scope, const EvalContext& ctx);

// let <name> = <value> or let <name>: <type> = <value> (DSL-029): checks the
// name, evaluates the value with reads (scope if null), converts it to the
// type, and adds the local to scope. other(name), if given, describes a
// name the block can read that the local would also be, as the param
// "debug", which is an error; "" if none.
std::optional<EvalError> DefineLocal(const Stmt& s, Scope& scope, const EvalContext& ctx,
                                     const std::function<std::string(const std::string&)>& other = {}, const Scope* reads = nullptr);

// The lets of a block's statements: each one's name pending in scope until
// its let (DSL-029), so that a read before it names it. A second let of a
// name in the block is an error naming both.
std::optional<EvalError> BlockLets(const std::vector<const Stmt*>& stmts, Scope& scope, const std::string& file);
std::optional<EvalError> BlockLets(const std::vector<Stmt>& stmts, Scope& scope, const std::string& file);

// none is a reserved word (DSL-033): whether a dotted name has the part
// none, and the error for what, as "a param", named so.
bool ReservedNamePart(const std::string& name);
std::string ReservedNameMessage(const std::string& what, const std::string& name);

// Enum types (DSL-041). Whether t is an enum type or a list or map of one:
// a value expected to be of it is evaluated with its bare names kept.
bool HasEnum(const ValueType& t);
// What keeps v from being a value of t, where t has an enum type: a name
// that t's enum type doesn't list, written bare or the value of another
// enum type; nothing if t has no enum type or v has no such name. For an
// error that names the param: name is the name, and file and pos where it
// is written, if known.
struct EnumMisfit {
    std::string name;
    std::string names;  // the type's names, as "default, all, extra"
    std::string file;
    std::optional<Pos> pos;
};
std::optional<EnumMisfit> FindEnumMisfit(const Value& v, const ValueType& t);
// The error of a misfit for what, as the parameter "level" or
// cxx.warnings: at the name where it is written, else in file at pos.
EvalError EnumMisfitError(const EnumMisfit& m, const std::string& what, const std::string& file, Pos pos);
// The enum values of an enum type, in its order: what a param of the type
// can be, as the allowed values of one with in [...] are (DSL-041 rule 7).
Value EnumValues(const ValueType& t);
// The error of in [...] after an enum type (DSL-041 rule 6).
EvalError EnumWithAllowed(const std::string& file, Pos pos);
// Evaluate with the expected type t; a name t's enum type doesn't list is
// an error that names what (DSL-041 rule 4).
std::variant<Value, EvalError> EvaluateFor(const Expr& e, const Scope& scope, const EvalContext& ctx, const ValueType& t, const std::string& what);
// The names of an enum type, as "default, all, extra".
std::string EnumNames(const ValueType& t);

// Converts v to type t, as Evaluate does with expected; pos is reported in errors.
std::variant<Value, EvalError> Coerce(Value v, const ValueType& t, Pos pos, const EvalContext& ctx);

// The workspace path of rel, written in a file in directory dir (both
// workspace-relative, with "/"), normalized; nullopt if it leaves the
// workspace.
std::optional<std::string> ResolvePath(const std::string& dir, const std::string& rel);

}  // namespace jolt::dsl
