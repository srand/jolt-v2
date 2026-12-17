#include "cli/build.hpp"

#include "cli/live.hpp"
#include "cli/scheduler.hpp"
#include "engine/client_config.hpp"
#include "engine/session.hpp"
#include "engine/sigexit.hpp"

#include <gopp/chan.hpp>
#include <gopp/fmt.hpp>

#include <chrono>
#include <format>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

namespace jolt::cli {

using namespace gopp;

std::vector<std::string> RegionLines(const engine::BuildStatus& s, std::size_t rows) {
    std::vector<std::string> lines;
    const std::size_t h = engine::WindowHeight(rows);
    const std::size_t from = s.window.size() > h ? s.window.size() - h : 0;
    lines.assign(s.window.begin() + static_cast<std::ptrdiff_t>(from), s.window.end());
    for (auto& t : engine::TransferLines(s.transfers)) lines.push_back(std::move(t));
    lines.push_back(engine::StatusText(s, std::numeric_limits<std::size_t>::max()));
    return lines;
}

int Build(const BuildOptions& bo, const std::string& cwd, io::Writer& out, io::Writer& err) {
    engine::SessionOptions opts;
    opts.started = std::chrono::steady_clock::now();  // the total time counts from here (ENGINE-006)
    opts.cwd = cwd;
    opts.keep_going = bo.keep_going;
    opts.force = bo.force;
    opts.salt = bo.salt;
    opts.probe_toolchains = bo.probe_toolchains;
    opts.verbosity = bo.verbosity;
    opts.requests = bo.requests;
    opts.defaults = bo.defaults;
    opts.mode = bo.mode;
    opts.mode_option = bo.mode_option;
    opts.priority = bo.priority;
    opts.jobs = bo.jobs;
    opts.jobserver = bo.jobserver;
    opts.jolt_version = std::string(JoltVersion);
    opts.compdb = bo.compdb;  // IDE-002
    opts.client_config = engine::DefaultClientConfig();  // DSL-026
    // The process exits after the build: its memory isn't freed first.
    opts.exits_after = bo.exits_after;
    // On a terminal, the transfer lines and the status line stay at the
    // bottom, and lines go above them, each change one frame (ENGINE-006);
    // otherwise no escape codes are written.
    auto width = [&bo]() -> std::size_t {
        if (bo.width) {
            if (std::size_t w = bo.width()) return w;
        }
        return bo.columns;
    };
    auto height = [&bo]() -> std::size_t {
        if (bo.height) {
            if (std::size_t h = bo.height()) return h;
        }
        return bo.rows;
    };
    // The output window and the running lines (ENGINE-006 rules 29 to 31).
    // The output window is disabled for now (ENGINE-006 rule 29, user's
    // decision 2026-12-13); the engine still keeps its lines.
    opts.window = false;
    opts.mute = bo.mute;
    opts.running_lines = !bo.terminal;
    auto live = std::make_shared<Live>(out, bo.terminal, width, err, bo.red_stderr, bo.grey_stdout);
    opts.print = [live](const std::string& text) { live->Print(text); };
    // A job's output on the streams its commands wrote it to (ENGINE-006
    // rules 7 and 28).
    opts.print_job = [live](const std::string& line, const std::vector<sandbox::OutputPart>& output) { live->PrintJob(line, output); };
    // The cursor comes back also when SIGINT or SIGTERM ends jolt outside
    // the build.
    std::optional<std::uint64_t> atExit;
    if (bo.terminal) {
        opts.status = [live, height](const engine::BuildStatus& s) {
            live->Update(RegionLines(s, height()));
        };
        atExit = engine::AtSignalExit([live] { live->Close(); });
    }
    // SIGINT and SIGTERM interrupt the build instead of ending jolt
    // (ENGINE-003): the first stops scheduling, the second cancels the
    // running jobs; jolt then exits with 130, its terminal restored and its
    // jobserver's slots given back as the build ends.
    auto interrupts = make_chan<int>(16);
    opts.interrupts = interrupts;
    engine::SetInterruptHandler([interrupts] { interrupts.trySend(1); });
    engine::SessionResult r = engine::RunSession(opts);
    engine::ClearInterruptHandler();
    live->Close();  // the status line goes when the build ends
    if (atExit) engine::RemoveAtSignalExit(*atExit);
    for (const auto& n : r.notes) fmt::Println(err, "{}", n);
    for (const auto& e : r.errors) fmt::Println(err, "{}", e);
    // Its result and total time, last (ENGINE-003, ENGINE-006).
    if (!r.summary.empty()) fmt::Println(err, "{}", r.summary);
    // jolt compdb's database, last (IDE-002 rule 15).
    if (r.compdb_entries) fmt::Println(err, "{}", CompdbLine(r.compdb_path, *r.compdb_entries));
    return r.exit_code;
}

std::string CompdbLine(const std::string& path, std::size_t entries) {
    return std::format("wrote {}: {} {}", path, entries, entries == 1 ? "entry" : "entries");
}

}  // namespace jolt::cli
