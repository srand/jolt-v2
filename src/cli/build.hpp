// jolt build (ENGINE-001 to ENGINE-003, so far as they are implemented).
#pragma once

#include <gopp/io.hpp>

#include <filesystem>
#include <span>
#include <string>

namespace jolt::cli {

// Runs jolt build with its arguments (after "build"), from directory cwd.
// Returns the exit code (ENGINE-003): 0 succeeded, 1 failed, 2 for an error
// before the build starts.
int Build(std::span<const std::string> args, const std::filesystem::path& cwd, gopp::io::Writer& out,
          gopp::io::Writer& err);

}  // namespace jolt::cli
