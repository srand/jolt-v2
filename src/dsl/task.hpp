// Tasks, their parameters and their dependencies (DSL-004, DSL-007), as far
// as instantiating them needs (ENGINE-002).
#pragma once

#include "dsl/ast.hpp"
#include "dsl/config.hpp"
#include "dsl/eval.hpp"
#include "dsl/value.hpp"

#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dsl {

// A task block in a jolt.build file.
struct TaskDef {
    std::string name;
    std::string file;  // workspace-relative
    Pos pos;
    const Stmt* stmt = nullptr;
    std::shared_ptr<const File> ast;  // keeps stmt alive
};

// The task blocks of a parsed recipe, or an error for a task without a
// proper name.
std::variant<std::vector<TaskDef>, Error> CollectTasks(std::shared_ptr<const File> f);

struct ParamDecl {
    std::string name;
    ValueType type;
    std::optional<Value> allowed;  // a list
    const Expr* default_value = nullptr;
    Pos pos;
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
};

using BoundParams = std::vector<std::pair<std::string, Value>>;  // in declaration order

// Binds every parameter (DSL-004): from bindings, else the default,
// evaluated in configuration config. Errors for an unknown parameter (listing
// the declared ones, ENGINE-002), an unbound one, or a value outside the
// allowed values.
std::variant<BoundParams, Error> BindParams(const TaskDef& t, const std::vector<Binding>& bindings, const Config& config,
                                            EvalContext ctx);

// A task instance's name (ENGINE-002): <task>:<param>=<value>...@<config>,
// with every parameter, in declaration order.
std::string InstanceName(const std::string& task, const BoundParams& params, const std::string& config);

// One entry of requires (DSL-007).
struct DepRef {
    std::string task;
    std::vector<Binding> bindings;
    std::optional<std::string> config;  // [config = <name>]
    bool exec = false;                   // [config = exec]
    bool private_ = false;
    std::string file;
    Pos pos;
};

// The requires entries of a task instance: requires = and += at the top of
// its body and in the cases of switch statements that apply (DSL-013).
std::variant<std::vector<DepRef>, Error> EvaluateRequires(const TaskDef& t, const BoundParams& params,
                                                          const Config& config, EvalContext ctx);

// A Scope with the task instance's parameters.
Scope ParamScope(const BoundParams& params);

}  // namespace jolt::dsl
