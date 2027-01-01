// jolt build (ENGINE-001 to ENGINE-003, so far as they are implemented).
#pragma once

#include "engine/build_mode.hpp"
#include "engine/session.hpp"
#include "util/clock.hpp"

#include <gopp/chan.hpp>
#include <gopp/io.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace jolt::cli {

struct BuildOptions {
    std::vector<std::string> requests;  // build requests, as lib:debug=true@linux-amd64-gcc
    // -d, --default <task>:<param>=<value>[,...] (DSL-004): each option as
    // given, as "-d lib:debug=true", and its argument.
    std::vector<std::pair<std::string, std::string>> defaults;
    bool keep_going = false;            // --keep-going (ENGINE-003)
    bool force = false;                 // --force (ENGINE-007)
    std::string salt;                   // --salt (ENGINE-008)
    bool probe_toolchains = false;      // --probe-toolchains (IDENT-003)
    // --audit and --no-audit (SANDBOX-011): whether the build checks its
    // jobs for sandbox violations; neither given, the workspace says.
    std::optional<bool> audit;
    bool evaluate = false;              // --evaluate (ENGINE-020 rule 7)
    int verbosity = 0;                  // -v (ENGINE-006)
    // -l, -ll, -r, -rr and their long forms (DIST-007): the build mode, and
    // the option as given; client.conf's or local if unset.
    std::optional<engine::BuildMode> mode;
    std::string mode_option;
    int priority = 0;                   // --priority (DIST-001)
    std::optional<int> jobs;            // -j, --jobs (ENGINE-005)
    std::optional<std::string> jobserver;  // --jobserver (ENGINE-005)
    bool terminal = false;              // stdout is a terminal: draw a status line (ENGINE-006)
    // stderr is a terminal and NO_COLOR isn't set to a value: a job's
    // stderr is printed in red (ENGINE-006 rule 28).
    bool red_stderr = false;
    // stdout is a terminal and NO_COLOR isn't set to a value: a job's
    // stdout is printed in grey (ENGINE-006 rule 28).
    bool grey_stdout = false;
    std::size_t columns = 80;           // the terminal's width
    // The terminal's width now, asked before each frame, as it may be
    // resized; 0 or unset for columns.
    std::function<std::size_t()> width;
    // -m, --mute (ENGINE-006 rule 31): no output window, and no output
    // after the line of a job that succeeded.
    bool mute = false;
    std::size_t rows = 20;              // the terminal's height (a window of 10 lines if unknown)
    // The terminal's height now, asked before each frame; 0 or unset for
    // rows.
    std::function<std::size_t()> height;
    bool exits_after = false;           // the process exits after the build (engine::SessionOptions::exits_after)
    // jolt generate compdb (IDE-002): write the compilation database instead of
    // building, to -o's path, or compile_commands.json at the workspace
    // root if empty.
    std::optional<std::string> compdb;
    // The email report (ENGINE-015 rule 4): --email-when=<when>, if given,
    // replaces when for this build; --no-email sends none.
    std::optional<dsl::EmailWhen> email_when;
    bool no_email = false;
    // The address dialled for the mail server's host:port; tests give their
    // server's.
    std::function<std::string(const std::string&)> email_dial;
    // The user's interrupts (ENGINE-003); SIGINT and SIGTERM if unset.
    // Tests send their own.
    std::optional<gopp::chan<int>> interrupts;
    // Where Build puts the build's last line it printed, "" if it printed
    // none (ENGINE-006 rule 10): for jolt monitor (ENGINE-017 rule 6).
    std::shared_ptr<std::string> summary;
    // Where Build puts whether the build stopped for an error in the
    // recipes, whatever its exit code (engine::SessionResult::recipe_error):
    // for jolt monitor (ENGINE-017 rule 7).
    std::shared_ptr<bool> recipe_error;
};

// The lines of the live region (ENGINE-006 rule 14): the window's last
// WindowHeight(rows) lines, the transfer lines, and the status line, last.
std::vector<std::string> RegionLines(const engine::BuildStatus& s, std::size_t rows);

// The line jolt generate compdb ends with (IDE-002 rule 15): the database's path
// and its number of entries.
std::string CompdbLine(const std::string& path, std::size_t entries);

// Runs jolt build, or jolt generate compdb, from directory cwd. Returns the exit code (ENGINE-003):
// 0 succeeded, 1 failed, 2 for an error before the build starts.
int Build(const BuildOptions& opts, const std::string& cwd, gopp::io::Writer& out, gopp::io::Writer& err);

// Sends the email report of a build that started (ENGINE-015), unless
// when = "failure" and it succeeded, or when = "never"; the warning to print if it couldn't
// be sent to every recipient.
std::optional<std::string> SendEmailReport(const BuildOptions& bo, const engine::SessionResult& r, std::chrono::system_clock::time_point started,
                                           util::SteadyClock::duration took);

}  // namespace jolt::cli
