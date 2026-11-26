// The parser of recipe files (DSL-001): jolt.build, jolt.workspace, *.rules
// and *.classes.
#pragma once

#include "dsl/ast.hpp"
#include "dsl/source.hpp"

#include <optional>

namespace jolt::dsl {

struct ParseResult {
    std::optional<File> file;          // set when there is no error
    std::optional<SyntaxError> error;  // the first syntax error in the file
};

// Parses one recipe file. It stops at the first syntax error, which names the
// file, line and column and what was expected there.
ParseResult Parse(const SourceFile& src);

}  // namespace jolt::dsl
