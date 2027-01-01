#include "cli/build.hpp"

#include "cli/live.hpp"
#include "cli/scheduler.hpp"
#include "engine/client_config.hpp"
#include "engine/email_report.hpp"
#include "engine/session.hpp"
#include "engine/sigexit.hpp"
#include "util/clock.hpp"

#include <gopp/chan.hpp>
#include <gopp/fmt.hpp>
#include <gopp/os.hpp>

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
    opts.started = util::SteadyClock::now();  // the total time counts from here (ENGINE-006)
    opts.cwd = cwd;
    opts.keep_going = bo.keep_going;
    opts.force = bo.force;
    opts.salt = bo.salt;
    opts.probe_toolchains = bo.probe_toolchains;
    opts.audit = bo.audit;  // SANDBOX-011
    opts.kept = true;  // ENGINE-020
    opts.evaluate = bo.evaluate;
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
    // The email report: jolt build's alone, not jolt generate compdb's (ENGINE-015
    // rule 5), and not with --no-email.
    if (!bo.compdb && !bo.no_email) opts.email = engine::EmailRequest{bo.email_when};
    const auto startedAt = std::chrono::system_clock::now();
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
    auto interrupts = bo.interrupts ? *bo.interrupts : make_chan<int>(16);
    opts.interrupts = interrupts;
    if (!bo.interrupts) engine::SetInterruptHandler([interrupts] { interrupts.trySend(1); });
    engine::SessionResult r = engine::RunSession(opts);
    if (!bo.interrupts) engine::ClearInterruptHandler();
    live->Close();  // the status line goes when the build ends
    if (atExit) engine::RemoveAtSignalExit(*atExit);
    for (const auto& n : r.notes) fmt::Println(err, "{}", n);
    for (const auto& e : r.errors) fmt::Println(err, "{}", e);
    // Its result and total time, last (ENGINE-003, ENGINE-006).
    if (!r.summary.empty()) fmt::Println(err, "{}", r.summary);
    if (bo.summary) *bo.summary = r.summary;
    if (bo.recipe_error) *bo.recipe_error = r.recipe_error;
    // jolt generate compdb's database, last (IDE-002 rule 15).
    if (r.compdb_entries) fmt::Println(err, "{}", CompdbLine(r.compdb_path, *r.compdb_entries));
    // The email report, after the build's last line and before jolt build
    // exits (ENGINE-015 rule 6); a report that can't be sent is a warning,
    // and the exit code stays the build's (rule 11).
    if (r.email) {
        if (auto warning = SendEmailReport(bo, r, startedAt, util::SteadyClock::now() - *opts.started)) fmt::Println(err, "{}", *warning);
    }
    return r.exit_code;
}

std::optional<std::string> SendEmailReport(const BuildOptions& bo, const engine::SessionResult& r, std::chrono::system_clock::time_point started,
                                           util::SteadyClock::duration took) {
    const engine::EmailData& d = *r.email;
    if (d.plan.when == dsl::EmailWhen::never) return std::nullopt;                       // rule 6
    if (r.exit_code == 0 && d.plan.when == dsl::EmailWhen::failure) return std::nullopt;  // when = "failure" (rule 6)
    auto [hostname, herr] = gopp::os::Hostname();
    engine::ReportInput in;
    in.exit_code = r.exit_code;
    in.requests = bo.requests;
    in.host = herr ? std::string("localhost") : std::string(hostname.view());
    in.started = started;
    in.duration = took;
    in.failed_jobs = r.report.failed_jobs;
    in.cancelled_jobs = r.report.cancelled_jobs;
    in.failed = r.report.failed;
    in.errors = r.errors;
    in.data = d;
    engine::ReportBody body = engine::ComposeReport(in);
    std::string message = engine::Message(d.plan, body, std::chrono::system_clock::now(), in.host);
    engine::SendOptions so;
    // The password from JOLT_SMTP_PASSWORD alone (rule 3).
    if (auto [pw, set] = gopp::os::LookupEnv("JOLT_SMTP_PASSWORD"); set) so.password = std::string(pw.view());
    so.hello = in.host;
    so.dial = bo.email_dial;
    return engine::SendWarning(d.plan, engine::SendReport(d.plan, message, so));
}

std::string CompdbLine(const std::string& path, std::size_t entries) {
    return std::format("wrote {}: {} {}", path, entries, entries == 1 ? "entry" : "entries");
}

}  // namespace jolt::cli
