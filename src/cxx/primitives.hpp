// The C/C++ primitives cxx.compile, cxx.archive and cxx.link (CXX-004):
// their fields, and the commands they run, which own the differences
// between toolchains. A primitive job becomes an ordinary job whose command
// is symbolic: the toolchain's programs and the job's directories are
// placeholders, and its sources are paths (DSL-008).
#pragma once

#include "dsl/value.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::cxx {

// Whether kind is a primitive job kind.
bool IsPrimitive(const std::string& kind);

// A field of a primitive, typed like a param.
struct FieldDecl {
    std::string name;
    dsl::ValueType type;
    std::vector<std::string> allowed;  // for a string: its allowed values, if limited
    bool required = false;
};

// The fields of a primitive job kind, in the order the requirement lists them.
const std::vector<FieldDecl>& Fields(const std::string& kind);

using FieldValues = std::map<std::string, dsl::Value>;

struct Context {
    std::string toolchain;  // gcc, clang or msvc
    std::string target_os;
    std::string task_name;  // for the names of archives, libraries and executables
    bool sysroot = false;   // the toolchain has a sysroot (DSL-016, DSL-005)
    std::string task_dir;   // the workspace path of the task's recipe directory
    // The headers a compile may read: the task's headers and those of the
    // headers artifacts of its dependencies (IDENT-002).
    std::vector<dsl::Value> candidate_headers;
    // The language of the compile job that produces a generated object, if
    // it is one of the task's own compiles.
    std::function<std::optional<std::string>(const dsl::Value& object)> object_language;
};

// The command of a primitive job: its run arguments, inputs and outputs.
struct Command {
    std::vector<dsl::Value> run;
    std::vector<dsl::Value> inputs;
    std::vector<std::string> outputs;  // relative to ${out}
    std::string language;              // for a compile: c, c++ or asm
};

// The command for a primitive job with these fields, or an error message.
std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& fields, const Context& ctx);

// The language a source's extension implies (CXX-002): c, c++ or asm;
// nothing for any other extension.
std::optional<std::string> LanguageOf(const std::string& path);

}  // namespace jolt::cxx
