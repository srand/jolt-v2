// jolt scheduler and jolt scheduler check: run the scheduler, and check
// that it answers (DIST-004).
#pragma once

#include <gopp/chan.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace jolt::cli {

// The Jolt version the scheduler names in its ready line and sends workers.
// How Jolt's version is set isn't specified yet (see the open question in
// requirements/verification/traceability.yaml, DIST-004).
inline constexpr std::string_view JoltVersion = "0.0.0-dev";

struct SchedulerOptions {
    // --config; /etc/jolt/scheduler.conf without it.
    std::optional<std::filesystem::path> config;
    // Command-line options, which override the file's settings of the same
    // name: --listen, --certificate, --key, --token-store, --retention,
    // --worker-timeout, --no-worker-wait, --max-returns and --heartbeat.
    std::optional<std::string> listen, certificate, key, token_store, retention, worker_timeout, no_worker_wait, max_returns, heartbeat;
    bool verbose = false;  // -v: a line per job state change
    // Where requests to stop arrive: SIGTERM and SIGINT if unset.
    std::optional<gopp::chan<gopp::os::Signal>> signals;
    // Called once the scheduler is ready, with its listen address; for tests.
    std::function<void(const std::string&)> on_ready;
};

// jolt scheduler: runs the scheduler until SIGTERM or SIGINT, logging to
// err. Returns the exit code: 0 once stopped, 2 on a system other than
// Linux, and 1 for an error before it listens, naming the file and the
// setting, what is missing, or the address it can't bind.
int Scheduler(const SchedulerOptions& o, gopp::io::Writer& err);

// jolt scheduler check: the TLS check of the scheduler that the
// configuration file (o.config, or /etc/jolt/scheduler.conf) names.
// Returns 0 if it passes, and otherwise 1 with an error on err.
int SchedulerCheck(const std::optional<std::filesystem::path>& config, gopp::io::Writer& err);

}  // namespace jolt::cli
