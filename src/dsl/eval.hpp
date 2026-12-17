// Evaluation of recipe expressions (DSL-002, DSL-003): types, paths, the
// built-in operations and functions, and glob.
#pragma once

#include "dsl/ast.hpp"
#include "dsl/config.hpp"
#include "dsl/source.hpp"
#include "dsl/value.hpp"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dsl {

// Names visible to an expression, innermost first.
class Scope {
public:
    explicit Scope(const Scope* parent = nullptr) : parent_(parent) {}
    void Set(std::string name, Value v) { vars_[std::move(name)] = std::move(v); }
    const Value* Find(const std::string& name) const;
    // The allowed values of a param, as param x: string in [...] declares
    // them, which the cases of a switch on it are checked against (DSL-013).
    void SetAllowed(const std::string& name, std::vector<Value> values) { allowed_[name] = std::move(values); }
    // Those of the name as this scope sees it; null if it has none.
    const std::vector<Value>* Allowed(const std::string& name) const;

private:
    const Scope* parent_;
    std::map<std::string, Value> vars_;
    std::map<std::string, std::vector<Value>> allowed_;
};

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

// Where an expression is evaluated: the file it is written in, relative to
// the workspace root, and the workspace root on disk, which glob reads.
struct EvalContext {
    EvalContext() = default;
    EvalContext(std::string f, std::string ws = {}, std::vector<GlobRecord>* g = nullptr)
        : file(std::move(f)), workspace(std::move(ws)), globs(g) {}

    std::string file;                   // for example lib/jolt.build
    std::string workspace;              // the workspace root on disk
    std::vector<GlobRecord>* globs = nullptr;  // where glob calls are recorded, if anywhere
    // The configuration that config.<attribute> reads, if any, and where the
    // attributes read are recorded (DSL-006).
    const Config* config = nullptr;
    std::set<std::string>* config_reads = nullptr;
    // The toolchain of the task's jobs has a sysroot: from its toolchain
    // task, or the configuration's sysroot attribute (DSL-016, CXX-004).
    bool toolchain_sysroot = false;
    // Functions that only exist where this expression is evaluated, such as
    // outputs() in a rule (DSL-008). Returns nothing for a name it doesn't
    // know; may throw an EvalError.
    std::function<std::optional<Value>(const std::string&, const std::vector<Value>&, Pos)> functions;
    // In a task body (not in a rule), its direct dependencies (DSL-009).
    const DirectDeps* direct = nullptr;
    // The directory relative paths and glob patterns resolve against, when
    // it isn't the file's: a builtin rule file has none, so its paths are
    // relative to the recipe directory of the task that uses the rule
    // (DSL-002), and a class's are relative to the recipe directory of the
    // component that applies it (DSL-010).
    std::optional<std::string> path_dir;
};

// The type a param declares (DSL-002), or an error naming an unknown type.
// tool is a type of a rule's params only (rule_param), never an element
// type; elsewhere it is an error naming the param, if given (DSL-008).
std::variant<ValueType, EvalError> TypeFromAst(const Type& t, const std::string& file, const std::string& param = {}, bool rule_param = false);

// Evaluates e. With expected, the value is checked against that type, and a
// string where a path is expected becomes a path relative to the file's
// directory. Errors name the file, line and column.
std::variant<Value, EvalError> Evaluate(const Expr& e, const Scope& scope, const EvalContext& ctx,
                                        const std::optional<ValueType>& expected = std::nullopt);

// The body of the switch statement s that applies (DSL-013): the first case
// whose values include the subject's value, else the default, else null.
// Only the subject is evaluated, so only its configuration reads are
// recorded. Errors for a case value the subject can never have, when the
// subject is a bool, a param with allowed values, or config.os, config.arch
// or config.toolchain, and for a value in two cases.
std::variant<const Body*, EvalError> MatchSwitch(const Stmt& s, const Scope& scope, const EvalContext& ctx);

// Converts v to type t, as Evaluate does with expected; pos is reported in errors.
std::variant<Value, EvalError> Coerce(Value v, const ValueType& t, Pos pos, const EvalContext& ctx);

// The workspace path of rel, written in a file in directory dir (both
// workspace-relative, with "/"), normalized; nullopt if it leaves the
// workspace.
std::optional<std::string> ResolvePath(const std::string& dir, const std::string& rel);

}  // namespace jolt::dsl
