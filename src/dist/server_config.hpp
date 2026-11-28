// The scheduler's configuration file (DIST-004), by default
// /etc/jolt/scheduler.conf, in the block syntax of jolt.workspace (DSL-001):
//
//   scheduler {
//     listen         = ":9091"
//     certificate    = "/etc/jolt/tls/sched.pem"
//     key            = "/etc/jolt/tls/sched.key"
//     token_store    = "/var/lib/jolt/scheduler/token-store"
//     retention      = 180 s
//     worker_timeout = 60 s
//     no_worker_wait = 60 s
//     max_returns    = 3
//     heartbeat      = 10 s
//   }
//
// Only certificate and key are required (SEC-001). Relative paths are
// relative to the file's directory.
#pragma once

#include "dist/scheduler.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace jolt::dist {

inline constexpr std::string_view DefaultSchedulerConfig = "/etc/jolt/scheduler.conf";
inline constexpr std::string_view DefaultSchedulerListen = ":9091";
inline constexpr std::string_view DefaultSchedulerTokenStore = "/var/lib/jolt/scheduler/token-store";

struct SchedulerFileConfig {
    std::string listen{DefaultSchedulerListen};
    std::optional<std::filesystem::path> certificate;
    std::optional<std::filesystem::path> key;
    std::filesystem::path token_store{DefaultSchedulerTokenStore};
    // retention, worker_timeout, no_worker_wait, max_returns and heartbeat,
    // with DIST-004's defaults.
    SchedulerConfig cluster;
};

// The settings of the file; an error names the file, and the setting if
// one is at fault.
std::variant<SchedulerFileConfig, std::string> LoadSchedulerConfig(const std::filesystem::path& file);

// The configuration's errors that stop the scheduler before it listens,
// after command-line options were applied: a missing certificate or key.
std::optional<std::string> CheckSchedulerConfig(const SchedulerFileConfig& c, const std::filesystem::path& file);

// A duration as a command-line option gives it, as in recipes (DSL-001):
// a number with s, min or h, such as "180 s" or "3min". More than zero.
std::optional<std::chrono::seconds> ParseDuration(std::string_view s);

}  // namespace jolt::dist
