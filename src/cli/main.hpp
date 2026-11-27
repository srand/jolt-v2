// The jolt command line: a gopp::cmd (cobra) command tree (ADR-0011).
#pragma once

#include <gopp/io.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace jolt::cli {

// Runs jolt with its arguments (without the program's name), from directory
// cwd, and returns the exit code (ENGINE-003). An invalid command line
// exits with 2.
int Main(std::vector<std::string> args, const std::filesystem::path& cwd, gopp::io::Writer& out, gopp::io::Writer& err);

}  // namespace jolt::cli
