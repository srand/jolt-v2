// rule.cxx.config (CXX-020): the primitive cxx.config, which Jolt performs
// itself, writes one configuration header from named values: whole, or by
// filling a config.h.in written for Meson's configure_file (#mesondefine
// lines and @NAME@ references) or for autoheader (#undef lines).
#pragma once

#include "cxx/primitives.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::cxx::config {

inline constexpr const char* Kind = "cxx.config";

// Its fields, as the rule's params give them: output (string), defines and
// defines01 (map<string, bool>), values and strings (map<string, string>),
// template (path?) and template_format (enum { meson, autoheader }).
const std::vector<FieldDecl>& Fields();

// Its command: none, as Jolt writes the header itself; its input, the
// template, if it has one, whose producer it waits for; its output, the
// header.
std::variant<Command, std::string> Translate(const FieldValues& fields);

// Whether a name is a C identifier: a letter or _ followed by letters,
// digits and _ (rule 4).
bool IsIdentifier(std::string_view name);

// Why output isn't the header's path in the job's output, if it isn't: it
// is empty, absolute or holds a .. part (rule 4), or names a directory.
std::optional<std::string> OutputError(std::string_view output);

// The param an entry comes from.
enum class Param { defines, defines01, values, strings };
const char* ParamName(Param p);

// One macro (rule 3).
struct Entry {
    Param param = Param::defines;
    bool on = false;    // of defines and defines01
    std::string value;  // of values and strings, as the task gives it
};

// The entries of the four params together, by name in byte order.
using Entries = std::map<std::string, Entry>;
Entries EntriesOf(const FieldValues& fields);

// What is wrong with a job's fields (rule 4), found when its task is
// evaluated: the field, the name of its entry, if it is about one, and the
// error, which names the task.
struct FieldError {
    std::string field;
    std::string key;
    std::string message;
};
std::optional<FieldError> Check(const FieldValues& fields, const std::string& task);

// value as a C string literal, with its quotes: \ before each backslash
// and double quote, and \n for a newline (rule 3).
std::string Quoted(std::string_view value);

// The line of a name (rule 3), without its newline: #define <name>,
// #undef <name>, #define <name> 1, #define <name> 0, #define <name> <value>
// or #define <name> "<value>". A value that is empty gives #define <name>.
std::string Line(const std::string& name, const Entry& entry);

// The header without a template (rule 5).
std::string Header(const Entries& entries);

enum class Format { meson, autoheader };

// What fails the job of a template (rule 8).
struct Problem {
    enum class Kind {
        missing,  // an @<name>@ whose name no param has
        define,   // an @<name>@ whose name is in defines
        unused,   // an entry whose name the template never uses
    };
    Kind kind = Kind::missing;
    int line = 0;  // counted from 1; 0 for unused
    std::string name;
};

struct Filled {
    std::string text;
    std::vector<Problem> problems;  // those of the template's lines in its order, then the unused names in byte order
};

// The template filled (rules 6 and 7).
//
// meson: a line is read as Meson reads it, up to its \n, \r\n or \r. A line
// that holds, after optional spaces and tabs, # followed by optional spaces
// and tabs, mesondefine, spaces or tabs, one name and nothing else but
// spaces and tabs is replaced by the name's line, or /* undef <name> */,
// and a \n. In every other line, each @<name>@, whose name is one or more
// of A-Z, a-z, 0-9, _ and -, is replaced by the name's value, and a
// backslash before @ escapes as in Meson: \@<name>\@ gives @<name>@, an
// @<name>@ after a backslash is kept, and each pair of backslashes before
// an @ or a \@ gives one backslash.
//
// autoheader: a line is read up to its \n, without one \r at its end. A
// line that holds, after optional spaces and tabs, # followed by optional
// spaces and tabs, undef, spaces or tabs, one C identifier and nothing else
// but spaces and tabs is replaced by the name's line, or
// /* #undef <name> */, and a \n.
//
// Every other byte is copied as it is.
Filled Fill(std::string_view input, Format format, const Entries& entries);

// A problem as the job's error names it: the template, the line and the
// name.
std::string Message(const Problem& p, const std::string& tmpl, Format format, const Entries& entries);

}  // namespace jolt::cxx::config
