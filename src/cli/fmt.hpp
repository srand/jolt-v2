// jolt fmt: rewrite recipe files into their canonical format (DSL-017).
#pragma once

#include <gopp/io.hpp>

#include <span>
#include <string>

namespace jolt::cli {

// Runs jolt fmt with its arguments (after "fmt"): [--check] path...
// Returns the exit code: 0 when every file is canonical (or, without
// --check, has been made canonical); 1 when --check found a file that isn't,
// or a file has a syntax error; 2 for a usage error.
int Fmt(std::span<const std::string> args, gopp::io::Writer& out, gopp::io::Writer& err);

}  // namespace jolt::cli
