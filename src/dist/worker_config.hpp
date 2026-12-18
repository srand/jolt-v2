// The worker's configuration file (DIST-002), by default
// /etc/jolt/worker.conf (%ProgramData%\jolt\worker.conf on Windows), in the
// block syntax of jolt.workspace (DSL-001), like scheduler.conf (DIST-004):
//
//   worker {
//     scheduler        = "https://sched.example:9091"
//     cache            = "https://cache.example:9092"
//     ca               = "/etc/jolt/ca.pem"          // optional (SEC-001)
//     token_file       = "/etc/jolt/worker.token"    // unless JOLT_TOKEN is set (SEC-001)
//     cache_dir        = "/var/cache/jolt"           // the local cache (CACHE-001)
//     cache_size       = 50 GiB                      // its size limit (CACHE-001)
//     cpus             = 8                           // the CPU limit (ENGINE-005)
//     memory_threshold = 4 GiB                       // ENGINE-005
//     id               = "gpu-a"                     // the host name if unset
//     toolchain { kind = "gcc"  driver = "/opt/gcc-14/bin/gcc" }  // replaces detection; repeatable
//     nix_caches       = ["https://nixcache.example"]             // DIST-005
//     nix_store_size   = 50 GiB                                   // DIST-005
//     devices          { board1 = "/dev/ttyUSB0" }                // SANDBOX-006
//     secrets_dir      = "/etc/jolt/secrets"                      // SANDBOX-007
//     credentials      { "npm.example.com" { kind = "bearer" secret = "npm_token" } }  // DOWNLOAD-003
//   }
//
// DIST-002 lists what the file holds but not the settings' names; these
// follow scheduler.conf's pattern (see the open question in
// requirements/verification/traceability.yaml, DIST-002). A relative path
// is relative to the file's directory, and a command-line option has its
// setting's name with dashes, such as --cache-dir.
#pragma once

#include "download/credentials.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::dist {

// The default configuration file (DIST-002 rule 1): /etc/jolt/worker.conf
// on Linux and macOS; %ProgramData%\jolt\worker.conf on Windows, in Jolt's
// /-separated form (DSL-002 rule 10), C:/ProgramData/jolt/worker.conf if
// ProgramData isn't set.
std::string DefaultWorkerConfig();

// A toolchain the file lists: its kind and driver path (DIST-002).
struct ConfiguredToolchain {
    std::string kind;  // gcc, clang, msvc, go, rust, zig, python, perl or java (a rust toolchain's driver is its rustc, a python one's its python3, a perl one's its perl)
    std::string driver;
};

struct WorkerFileConfig {
    std::string scheduler;  // https only (SEC-INV-001)
    std::string cache;      // https only
    std::optional<std::string> ca;
    std::optional<std::string> token_file;
    std::optional<std::string> cache_dir;            // the default local cache's if unset (CACHE-001)
    std::optional<std::uint64_t> cache_size;         // CACHE-001's default if unset
    std::optional<int> cpus;                         // the logical CPUs if unset (ENGINE-005)
    std::optional<std::uint64_t> memory_threshold;   // 10% of total RAM if unset (ENGINE-005)
    std::optional<std::string> id;                   // the host name if unset
    std::optional<std::vector<ConfiguredToolchain>> toolchains;  // replaces detection
    std::vector<std::string> nix_caches;             // DIST-005
    std::optional<std::uint64_t> nix_store_size;     // DIST-005
    std::map<std::string, std::string> devices;  // by name (SANDBOX-006)
    std::optional<std::string> secrets_dir;      // SANDBOX-007
    std::vector<download::Credential> credentials;  // DOWNLOAD-003 rule 1
};

// The settings of the file; an error names the file, and the setting if
// one is at fault: an unknown setting, a value of the wrong type, or a url
// that isn't https.
std::variant<WorkerFileConfig, std::string> LoadWorkerConfig(const std::string& file);

// The errors that stop the worker once command-line options are applied:
// a scheduler or cache url that is missing or isn't https, and no token
// (neither JOLT_TOKEN nor a token file). Each names the file and the
// setting.
std::optional<std::string> CheckWorkerConfig(const WorkerFileConfig& c, const std::string& file, bool have_env_token);

// Whether a url is https://<host>[:<port>] (SEC-INV-001).
bool IsHttpsUrl(std::string_view url);

}  // namespace jolt::dist
