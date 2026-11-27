// The canonical format of recipe files (DSL-017), which jolt fmt produces
// and the build enforces.
#pragma once

#include "dsl/ast.hpp"
#include "dsl/source.hpp"

#include <optional>
#include <string>
#include <variant>

namespace jolt::dsl {

// The file in canonical format, or an error: a syntax error (DSL-001), or a
// comment in a place the format can't keep it.
std::variant<std::string, SyntaxError> Format(const SourceFile& src);

// Formats a parsed file. Fails, like Format, if the file has stray comments.
std::variant<std::string, SyntaxError> Format(const File& f);

// Checks that a file is in canonical format. Returns the syntax error, or an
// error naming the first line that differs from the canonical format and
// saying to run jolt fmt, or nothing if the file is canonical.
std::optional<SyntaxError> CheckFormat(const SourceFile& src);

// An expression or a type as jolt fmt writes it, on one line if it fits.
std::string FormatExpr(const Expr& e);
std::string FormatType(const Type& t);

}  // namespace jolt::dsl
