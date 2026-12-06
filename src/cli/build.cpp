#include "cli/build.hpp"

#include "cli/scheduler.hpp"
#include "engine/client_config.hpp"
#include "engine/session.hpp"

#include <gopp/fmt.hpp>
#include <gopp/sync.hpp>

#include <chrono>

namespace jolt::cli {

using namespace gopp;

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
    opts.remote = bo.remote;
    opts.priority = bo.priority;
    opts.jobs = bo.jobs;
    opts.jobserver = bo.jobserver;
    opts.jolt_version = std::string(JoltVersion);
    opts.client_config = engine::DefaultClientConfig();  // DSL-026
    // The process exits after the build: its memory isn't freed first.
    opts.exits_after = bo.exits_after;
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
    // Its result and total time, last (ENGINE-003, ENGINE-006).
    if (!r.summary.empty()) fmt::Println(err, "{}", r.summary);
    return r.exit_code;
}

}  // namespace jolt::cli
