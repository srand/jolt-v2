// The jolt command line: a gopp::cmd (cobra) command tree (ADR-0011).
#pragma once

#include <gopp/io.hpp>

#include <functional>
#include <string>
#include <vector>

namespace jolt::cli {

// Runs jolt with its arguments (without the program's name), from directory
// cwd, and returns the exit code (ENGINE-003). An invalid command line
// exits with 2.
// terminal_columns: the width of the terminal that out is, or 0 if it isn't
// one (ENGINE-006's status line).
// exits_after: the process exits once Main returns, as the jolt program
// does: jolt build doesn't free the memory of the build first.
// terminal_width: the terminal's width now, as it may be resized; 0 or
// unset for terminal_columns.
// err_terminal: err is a terminal; jolt build then prints what jobs wrote to
// stderr in red, unless NO_COLOR is set to a value (ENGINE-006 rule 28).
// terminal_rows, terminal_height: the terminal's height, and its height now
// (the output window's height, ENGINE-006 rule 29); 10 lines if unknown.
int Main(std::vector<std::string> args, const std::string& cwd, gopp::io::Writer& out, gopp::io::Writer& err,
         std::size_t terminal_columns = 0, bool exits_after = false, std::function<std::size_t()> terminal_width = {},
         bool err_terminal = false, std::size_t terminal_rows = 0, std::function<std::size_t()> terminal_height = {});

}  // namespace jolt::cli
