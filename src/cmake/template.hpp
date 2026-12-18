// rule.cmake.template (CMAKE-004): the primitive cmake.template, which Jolt
// performs itself, without running cmake, expands one template written for
// CMake's configure_file(... @ONLY) into the file CMake would write: its
// @NAME@ references, #cmakedefine and #cmakedefine01 lines, with the
// values the task gives.
#pragma once

#include "cxx/primitives.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::cmake::tmpl {

inline constexpr const char* Kind = "cmake.template";

// Its fields: template (the template file), values (map<string, string>)
// and template_dir (string), as the rule's params give them.
const std::vector<cxx::FieldDecl>& Fields();

// The name of a template's expanded file: its file name without its last
// suffix .in, or else without its last suffix .cmake (rule 3); nothing for
// a name that ends in neither, or is exactly .in or .cmake.
std::optional<std::string> OutputName(std::string_view fileName);

// Why template_dir isn't a relative path with / as separator without
// empty, . or .. parts, if it isn't (rule 2); "" is valid.
std::optional<std::string> DirError(std::string_view dir);

// Whether a name may be a key of values, and be referenced as @NAME@: one
// or more of A-Z, a-z, 0-9, _, /, ., + and - (rules 2 and 4).
bool IsName(std::string_view name);

// The job's output path: <template_dir>/<name>, or <name> (rule 3).
std::string OutputPath(const std::string& templateDir, const std::string& name);

// Its command: none, as Jolt expands the template itself; its input, the
// template, whose producer it waits for; its output, the expanded file.
std::variant<cxx::Command, std::string> Translate(const cxx::FieldValues& fields);

// Whether CMake's configure_file treats a value as off for #cmakedefine
// and #cmakedefine01 (rule 8).
bool IsOff(std::string_view value);

// A reference whose name has no entry in values (rule 5).
struct Missing {
    int line = 0;  // counted from 1
    std::string name;
};

struct Expanded {
    std::string text;
    std::vector<Missing> missing;  // in the order of the template
};

// The template's text expanded as configure_file(... @ONLY) expands it
// (rules 4 to 9): line by line, as CMake reads them, each without one \r
// at its end, and written with \n, as CMake writes them, the last line
// also when the template's doesn't end with a newline.
Expanded Expand(std::string_view input, const std::map<std::string, std::string>& values);

}  // namespace jolt::cmake::tmpl
