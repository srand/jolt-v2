// Classes and components (DSL-010): a class defines a reusable set of tasks,
// and a component in a jolt.build applies classes, which stamp out tasks
// named from it.
#pragma once

#include "dsl/ast.hpp"
#include "dsl/source.hpp"
#include "dsl/task.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dsl {

// class <name> { ... } in a *.classes file.
struct ClassDef {
    std::string name;
    std::string file;
    Pos pos;
    const Stmt* stmt = nullptr;
    std::shared_ptr<const File> ast;
};

// component <name> { ... } in a jolt.build.
struct ComponentDef {
    std::string name;
    std::string file;
    Pos pos;
    const Stmt* stmt = nullptr;
    std::shared_ptr<const File> ast;
};

// The class blocks of a parsed *.classes file.
std::variant<std::vector<ClassDef>, Error> CollectClasses(std::shared_ptr<const File> f);

// The component blocks of a parsed jolt.build.
std::variant<std::vector<ComponentDef>, Error> CollectComponents(std::shared_ptr<const File> f);

// Finds a class by name, waiting if it may still be parsed; nothing if
// there is none.
using ClassLookup = std::function<std::optional<ClassDef>(const std::string&)>;

// The tasks a component generates: each class it uses, and each class those
// use, adds its tasks, with ${name} the component's name and each param the
// class declares bound to the component's values and its use blocks'. Errors
// for an unknown class, a cycle between classes, two classes declaring one
// param with different types, a component value no class declares, and a
// task block for a task the component doesn't generate.
std::variant<std::vector<TaskDef>, Error> ExpandComponent(const ComponentDef& c, const ClassLookup& classes);

}  // namespace jolt::dsl
