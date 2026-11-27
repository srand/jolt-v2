#include "cli/build.hpp"

#include "engine/session.hpp"

#include <gopp/fmt.hpp>
#include <gopp/sync.hpp>

namespace jolt::cli {

using namespace gopp;

int Build(const BuildOptions& bo, const std::filesystem::path& cwd, io::Writer& out, io::Writer& err) {
    engine::SessionOptions opts;
    opts.cwd = cwd;
    opts.keep_going = bo.keep_going;
    opts.force = bo.force;
    opts.salt = bo.salt;
    opts.verbosity = bo.verbosity;
    opts.requests = bo.requests;
    // On a terminal, the bottom line is the status line; lines go above it
    // (ENGINE-006). Otherwise no escape codes are written.
    gopp::sync::Mutex mu;
    std::string status;
    auto redraw = [&] {
        if (!status.empty()) fmt::Print(out, "\r\x1b[K{}", status);
    };
    opts.print = [&](const std::string& text) {
        std::lock_guard lock(mu);
        if (bo.terminal) fmt::Print(out, "\r\x1b[K");
        fmt::Print(out, "{}", text);
        if (bo.terminal) redraw();
    };
    if (bo.terminal) {
        opts.status = [&](const engine::BuildStatus& s) {
            std::lock_guard lock(mu);
            status = engine::StatusText(s, bo.columns);
            redraw();
        };
    }
    engine::SessionResult r = engine::RunSession(opts);
    if (bo.terminal) fmt::Print(out, "\r\x1b[K");  // the status line goes when the build ends
    for (const auto& n : r.notes) fmt::Println(err, "{}", n);
    for (const auto& e : r.errors) fmt::Println(err, "{}", e);
    if (r.exit_code == 2) return 2;
    if (r.exit_code != 0) {
        fmt::Println(err, "build failed: {} succeeded, {} failed, {} cancelled", r.report.succeeded_jobs, r.report.failed_jobs,
                     r.report.cancelled_jobs);
        return r.exit_code;
    }
    return 0;
}

}  // namespace jolt::cli
