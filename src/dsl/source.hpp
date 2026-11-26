// Recipe source files and positions in them (DSL-001).
#pragma once

#include <string>
#include <string_view>

namespace jolt::dsl {

// A position in a source file. Lines and columns count from 1; a column
// counts bytes, so a tab or a multi-byte character is one column per byte.
struct Pos {
    int line = 1;
    int col = 1;
};

// The kinds of file that use the recipe syntax (DSL-001).
enum class FileKind {
    build,      // jolt.build
    workspace,  // jolt.workspace
    rules,      // *.rules
    classes,    // *.classes
};

// The kind of a file, from its name: jolt.build, jolt.workspace, *.rules or
// *.classes. Any other name is treated as jolt.build.
FileKind KindOf(std::string_view path);

struct SourceFile {
    std::string path;  // as it is shown in errors, relative to the workspace root
    std::string text;
    FileKind kind = FileKind::build;
};

// An error in a recipe file: a syntax error (DSL-001), with what was
// expected there, or an evaluation error (DSL-002), with the file, line and
// column of the expression.
struct Error {
    std::string path;
    Pos pos;
    std::string message;

    // "<path>:<line>:<column>: <message>"
    std::string String() const;
};

using SyntaxError = Error;
using EvalError = Error;

}  // namespace jolt::dsl
