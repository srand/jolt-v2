// jolt fmt: rewrite recipe files into their canonical format (DSL-017).
#pragma once

#include <gopp/io.hpp>

#include <filesystem>
#include <vector>
#include <string>

namespace jolt::cli {

struct FmtOptions {
    std::vector<std::string> paths;  // without any, the whole workspace
    bool check = false;              // --check
};

// Runs jolt fmt from directory cwd. Without paths, it formats every recipe
// file of the workspace that contains cwd: jolt.workspace, every recipe
// that discovery finds (ENGINE-001) and the *.rules and *.classes files of
// its rules directory (DSL-011). Returns the exit code: 0 when every file
// is canonical (or, without --check, has been made canonical); 1 when
// --check found a file that isn't, or a file has a syntax error; 2 when
// there is no workspace.
int Fmt(const FmtOptions& opts, const std::filesystem::path& cwd, gopp::io::Writer& out, gopp::io::Writer& err);

}  // namespace jolt::cli
