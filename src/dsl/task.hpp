// Tasks, their parameters and their dependencies (DSL-004, DSL-007), as far
// as instantiating them needs (ENGINE-002).
#pragma once

#include "dsl/ast.hpp"
#include "dsl/config.hpp"
#include "dsl/eval.hpp"
#include "dsl/value.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dsl {

struct Guard;

// An assignment to a component value, kept unevaluated until a task
// instance's configuration is known (DSL-010).
struct ValuePiece {
    std::string op;  // = or +=
    const Expr* expr = nullptr;
    std::string file;
    Pos pos;
    std::vector<Guard> guards;  // the cases of switches it is in, which must apply (DSL-013)
    // The lets of the component's or class's blocks it is in (DSL-029):
    // those before it, which it reads, and those after it, which it can't.
    std::vector<const Stmt*> lets{};
    std::vector<const Stmt*> later{};
};

// A param a class declares, with the component's values for it (DSL-010).
struct ClassParam {
    std::string name;
    const Type* type = nullptr;
    const Expr* default_value = nullptr;
    std::string class_name;
    std::string class_file;
    Pos pos;
    std::vector<ValuePiece> pieces;  // the component's, then its use blocks'
};

// A preset (DSL-020): preset <name> { ... } in a jolt.build, a group of
// values that tasks apply with use preset.<name>. Its body holds only
// assignments and use preset lines.
struct PresetDef {
    std::string name;
    std::string file;
    Pos pos;
    const Stmt* stmt = nullptr;
    std::shared_ptr<const File> ast;  // keeps stmt alive
};

// Statements of a task's body, written in one file. A task block has one
// part; a task a component generates has the class's task block, with
// ${name} and the class's params bound, and then the component's task and
// file blocks for it (DSL-010, DSL-012).
struct TaskPart {
    std::vector<const Stmt*> stmts;
    std::string file;
    std::string component;           // the component's name, which ${name} is; empty for a task block
    std::string component_file;
    Pos component_pos;
    std::vector<ClassParam> params;  // bound in this part's statements
    // The variables of the for each loops of its class around its task
    // block, each with its element (DSL-038).
    std::vector<std::pair<std::string, Value>> loop_vars;
    bool component_files = false;    // the component's file blocks: they apply where they match
    bool inherited = false;          // a base task's statements (DSL-019)
    std::string base_task;           // for those, the base task that has them (ENGINE-009)
    std::string class_name;          // the class whose task block they are (DSL-010, ENGINE-009)
    std::vector<Guard> guards;       // the cases of switches it is in, which must apply (DSL-013)
    // An override's body (DSL-028), which applies after the task's own, and
    // the presets of the override's workspace, which its use preset lines
    // name (DSL-022).
    bool override_ = false;
    std::function<std::optional<PresetDef>(const std::string&)> presets{};
};

// A case of a switch in a class or a component, which must apply for what
// it holds to apply: a task it generates, a task or file block, a value
// (DSL-013).
struct Guard {
    const Stmt* stmt = nullptr;  // the switch
    const Body* body = nullptr;  // its case that must apply
    std::string file;
    TaskPart scope;  // the names its subject sees: name, and its class's params (no statements)
};

// Whether every guard applies in the configuration, its reads recorded as
// ctx says; or the error of evaluating one.
std::variant<bool, Error> GuardsHold(const std::vector<Guard>& guards, const Config& config, EvalContext ctx);

// A task block in a jolt.build file, or a task a component generates.
struct TaskDef {
    std::string name;
    // Its name in its own workspace, which its fingerprints hold, once the
    // engine named it under its include entry's namespace (DSL-030); empty
    // when that is name.
    std::string local;
    std::string file;  // workspace-relative; its directory is the task's
    Pos pos;
    const Stmt* stmt = nullptr;
    std::shared_ptr<const File> ast;  // keeps stmt alive
    std::vector<TaskPart> parts;      // for a generated task; empty for a task block
    std::vector<std::shared_ptr<const File>> keep;  // keeps the parts' statements alive
    std::string origin;               // for a generated task: the component "net" in net/jolt.build line 1
    std::string base;                 // task <name> : <base> (DSL-019); empty if none
    Pos base_pos;
    bool abstract_ = false;           // abstract task <name> { ... }: only a base (DSL-019)
    // For a task generated in a case of a switch: the cases that must apply
    // for it to exist in a configuration (DSL-013).
    std::vector<Guard> guards;
};

// override task <task> { ... } in a jolt.build (DSL-028): statements that
// amend a task of a workspace the override's workspace includes.
struct OverrideDef {
    std::string task;
    std::string file;
    Pos pos;
    const Stmt* stmt = nullptr;
    std::shared_ptr<const File> ast;  // keeps stmt alive
};

// The override blocks of a parsed jolt.build, or the error for one that
// doesn't name a task with override task <task>, or for a statement an
// override can't hold: anything but values, requires, use preset lines and
// use rule.<name> lines and blocks (DSL-028).
std::variant<std::vector<OverrideDef>, Error> CollectOverrides(std::shared_ptr<const File> f);

// Adds an override's body to the task, after its body and the overrides
// added before it; its use preset lines name the presets that presets finds
// (DSL-028).
void Amend(TaskDef& t, const OverrideDef& o, std::function<std::optional<PresetDef>(const std::string&)> presets);

// The preset blocks of a parsed jolt.build, their bodies checked.
std::variant<std::vector<PresetDef>, Error> CollectPresets(std::shared_ptr<const File> f);

// Whether s is a use preset.<name> line, and the preset's name if so.
std::optional<std::string> UsedPreset(const Stmt& s);

// Whether s is a use caps.<name> line (SANDBOX-004).
bool UsesCapability(const Stmt& s);

// The error for a use caps.<name> line where a capability isn't allowed: a
// task body, a component, a class or a preset (SANDBOX-004).
Error MisplacedCapability(const std::string& file, const Stmt& s);

// The error for a use caps.<name> line that names no capability, or nothing
// if it names one; name is set to the capability's name (SANDBOX-004):
// network, kvm (SANDBOX-005), device.<name> (SANDBOX-006),
// secret.<name>, a name in lower case (SANDBOX-007), sandbox
// (SANDBOX-009) or emulation (SANDBOX-010).
std::optional<Error> UnknownCapability(const std::string& file, const Stmt& s, std::string& name);

// Whether s is a use host.<name> line (DSL-015).
bool UsesHost(const Stmt& s);

// The error for a use host.<name> line where a task can't grant a host
// program: a task body outside a use block, a component, a class or a
// preset (DSL-015).
Error MisplacedHost(const std::string& file, const Stmt& s);

// Whether s is a use config.<name> line (DSL-007).
bool UsesConfig(const Stmt& s);

// The error for a use config.<name> line where it isn't allowed: a
// component, a class or a preset (DSL-007).
Error MisplacedConfig(const std::string& file, const Stmt& s);

// The configuration a task pins with use config.<name> in its body (DSL-007).
struct PinnedConfig {
    std::string name;
    std::string file;
    Pos pos;

    // "use config.<name> in <file> line <line>", for messages.
    std::string Where() const;
};

// The configuration a task pins, if it pins one, or the error for a use
// config line that isn't allowed: a second one, one in a switch, one in a
// task a component or class generates, or one naming exec (DSL-007).
std::variant<std::optional<PinnedConfig>, Error> PinnedConfigOf(const TaskDef& t);

// An inheriting task with its base's parts first: all of the base's
// statements, each still in the file it was written in (DSL-019).
TaskDef Inherit(const TaskDef& task, const TaskDef& base);

// The parts of a task's body: its own block's statements, or a generated
// task's parts.
std::vector<TaskPart> PartsOf(const TaskDef& t);

// The directory that relative paths and glob patterns written in the
// part's statements resolve against: for the parts a component gives a
// task, its classes' included, the component's recipe directory (DSL-010);
// for any other part, its file's directory (DSL-002), also for a base
// task's part (DSL-019).
std::string PathDir(const TaskPart& part);

// The names a part's statements see besides the task's params: name, the
// component's name, and the class's params with the component's values,
// converted to their types (DSL-010). config may be null.
std::variant<std::vector<std::pair<std::string, Value>>, Error> PartValues(const TaskPart& part, const Config* config, EvalContext ctx);

// A task name written as a name or a dotted name, with ${...} patterns
// evaluated in scope: lib, net.tidy, ${name}.test (DSL-004, DSL-010).
std::variant<std::string, Error> TaskName(const Expr& e, const Scope& scope, const EvalContext& ctx);

// The task blocks of a parsed recipe, or an error for a task without a
// proper name.
std::variant<std::vector<TaskDef>, Error> CollectTasks(std::shared_ptr<const File> f);

struct ParamDecl {
    std::string name;
    ValueType type;
    std::optional<Value> allowed;  // a list
    const Expr* default_value = nullptr;
    Pos pos;
    std::string file{};  // where it is declared
    std::optional<IntRange> range{};  // of an int param that declares one, in place of allowed (DSL-043)
};

// The params a task declares, in the order written.
std::variant<std::vector<ParamDecl>, Error> DeclaredParams(const TaskDef& t);

// A value bound to a parameter: a string from the command line, converted
// to the parameter's type, or a value from a binding in requires.
struct Binding {
    std::string name;
    std::variant<std::string, Value> value;
    std::string where;  // the file of a binding in requires, or "" for the command line
    Pos pos;
    // The directory a relative path in a binding in requires resolves
    // against, if not where's: the component's for one in a class (DSL-010).
    std::optional<std::string> path_dir{};
    // Where the value of a binding in requires starts, for an error about
    // the value itself, as one outside the allowed values (DSL-004 rule 7).
    std::optional<Pos> value_pos{};
    // A command-line value that is an unquoted none: the literal none for a
    // param of an optional type, the string none for a string param
    // (DSL-033).
    bool none = false;
};

using BoundParams = std::vector<std::pair<std::string, Value>>;  // in declaration order

// Binds every parameter (DSL-004): from bindings, else the default,
// evaluated in configuration config. Errors for an unknown parameter (listing
// the declared ones, ENGINE-002), an unbound one, or a value outside the
// allowed values.
std::variant<BoundParams, Error> BindParams(const TaskDef& t, const std::vector<Binding>& bindings, const Config& config,
                                            EvalContext ctx);

// The value text gives the parameter p of the task t, as the command line
// binds it (DSL-004): of the parameter's type and among its allowed values;
// otherwise an error message naming the parameter and the type or the
// allowed values.
// With none, the text is an unquoted none (DSL-033).
std::variant<Value, std::string> ParamFromText(const TaskDef& t, const ParamDecl& p, const std::string& text, bool none = false);

// The error of an unquoted none on the command line for a param whose type
// isn't optional nor string, a usage error (DSL-033); nothing otherwise.
std::optional<std::string> NoneForParam(const TaskDef& t, const ParamDecl& p);

// A parameter's value as a build request writes it (DSL-004): in single
// quotes, or in double quotes if it holds a single quote, when it holds ",",
// ":", "@", a space or a quote, so that the request reads it back
// (ENGINE-002).
std::string RequestValue(const std::string& value);

// <task>[:<param>=<value>[,<param>=<value>...]]@<config>, with the
// parameters given, in their order, separated by commas: with every
// parameter, the full name python jobs get as task (DSL-025); with those of
// PrintedParams, the task instance as Jolt prints it (ENGINE-002).
std::string InstanceName(const std::string& task, const BoundParams& params, const std::string& config);

// The parameters of params bound to a value other than the default the task
// declares, in declaration order: a parameter without a default always, and
// one whose default can't be evaluated too. A value that jolt build -d gives
// isn't a default (DSL-004). These name a task instance where Jolt prints it
// and in its output and log directories (ENGINE-002, ENGINE-004, ENGINE-006).
BoundParams PrintedParams(const TaskDef& t, const BoundParams& params, const Config& config, EvalContext ctx);

// One entry of requires (DSL-007).
struct DepRef {
    std::string task;
    std::vector<Binding> bindings;
    std::optional<std::string> config;  // @<name>
    bool exec = false;                   // @exec
    bool private_ = false;
    std::string file;
    Pos pos;
    // An entry of a list<task> value written elsewhere, as a class's param
    // that the component sets (DSL-038): where the requires statement that
    // used it is. file and pos are where the entry is written.
    std::string via_file;
    Pos via_pos;
};

// The requires entries of a task instance: requires = and += at the top of
// its body and in the cases of switch statements that apply (DSL-013).
// local, if not null, is set to the task's local value (DIST-006), which is
// found as requires is, also in its class, component and base task: false
// unless a local = true applies.
std::variant<std::vector<DepRef>, Error> EvaluateRequires(const TaskDef& t, const BoundParams& params,
                                                          const Config& config, EvalContext ctx, bool* local = nullptr);

// A Scope with the task instance's parameters, and the allowed values of
// those decls declares them for (DSL-013).
Scope ParamScope(const BoundParams& params, const std::vector<ParamDecl>& decls = {});

}  // namespace jolt::dsl
