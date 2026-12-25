// The checks of CXX-019: what a call of a check function (DSL-044) compiles,
// and how its answer is read from what the compiler gave. A check never
// runs a program it built: a size, an alignment and the byte order are read
// from the bytes of an object.
#pragma once

#include "cxx/primitives.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::cxx {

// The call, as the fields of a cxx.check job hold it.
struct Check {
    std::string language;  // "c" or "cxx"
    std::string function;  // has_header, sizeof, ...
    std::vector<std::string> args;
    std::vector<std::string> includes;
    std::string prefix;
};

// What the job does with the source.
enum class CheckStep {
    preprocess,  // has_header
    compile,     // to an object
    link,        // to a program, which is never run
};

// How the answer is read.
enum class CheckAnswer {
    accepted,  // true when the step succeeds
    value,     // an int in the object: sizeof, alignment; -1 when the compile fails
    order,     // "little" or "big", from the object
};

struct CheckPlan {
    CheckStep step = CheckStep::compile;
    CheckAnswer answer = CheckAnswer::accepted;
    std::string source;  // the whole source the job compiles
    // has_argument and has_link_argument: the flag as it is tested, and
    // that the compiler, or the linker, must treat what it doesn't know as
    // an error (CXX-019 rule 11).
    std::string flag;
    bool strict_compile = false;
    bool strict_link = false;
    // has_library: the library the link names (CXX-019 rule 12).
    std::string library;
};

// The plan of a check with a gcc, clang or msvc toolchain (kind). The
// function is one of dsl::CheckFunctions(), with its arguments.
CheckPlan PlanCheck(const Check& c, std::string_view kind);

// The kind of a check job (DSL-044): no recipe declares one, a call of a
// check function does. It writes its answer to the output CheckResultFile:
// true or false, an int, or little or big, then a newline.
inline constexpr const char* CheckKind = "cxx.check";
inline constexpr const char* CheckResultFile = "result";
// Its log, beside its answer in its artifact (DSL-044 rules 4 and 9).
inline constexpr const char* CheckLogFile = "log";
// Where the job's command writes what its answer is read from, in ${tmp}.
inline constexpr const char* CheckObjectFile = "check.o";

// What a check's command is made from, besides its plan.
struct CheckSettings {
    std::string std;
    std::vector<std::string> defines, flags, ldflags;
    std::vector<std::string> libs;  // of the system libraries it requires, as -l takes them
};

// The command of the check job for c in ctx's configuration: its source, a
// file in ${tmp}, and one command, or with msvc for a check that links,
// two steps. An error for a toolchain that is none of gcc, clang and msvc.
std::variant<Command, std::string> CheckCommand(const Check& c, const CheckSettings& s, const Context& ctx);

// The answer of a check job whose command ended with exit_code and printed
// output, with what CheckObjectFile holds, if it was written: "true",
// "false", an int, "little" or "big". An error when the check couldn't be
// performed (DSL-044 rule 6): the compiler was killed or failed inside,
// or its object doesn't hold the value.
struct CheckOutcome {
    std::string answer;
    std::string error;  // not empty: the check couldn't be performed
};
CheckOutcome CheckAnswerOf(const Check& c, std::string_view kind, int exit_code, std::string_view output, const std::optional<std::string>& object);

// The lines every check's source starts with: #include <name> for each of
// includes, then prefix, ending in a newline if it has text.
std::string CheckPreamble(const Check& c);

// The int a value check's object holds, and the byte order an order
// check's object holds, "little" or "big"; nothing if the bytes don't hold
// one.
std::optional<std::int64_t> CheckValueIn(std::string_view object);
std::optional<std::string> CheckOrderIn(std::string_view object);

}  // namespace jolt::cxx
