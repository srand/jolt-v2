// jolt worker: runs a worker from its configuration file (DIST-002).
#pragma once

#include "dist/worker.hpp"

#include <gopp/chan.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <functional>
#include <optional>
#include <string>

namespace jolt::cli {

struct WorkerCliOptions {
    // --config; /etc/jolt/worker.conf (%ProgramData%\jolt\worker.conf) without it.
    std::optional<std::string> config;
    // Command-line options, which override the file's settings of the same
    // name: --scheduler, --cache, --ca, --token-file, --cache-dir,
    // --cache-size, --cpus, --memory-threshold, --id and --nix-store-size.
    std::optional<std::string> scheduler, cache, ca, token_file, cache_dir, cache_size, cpus, memory_threshold, id, nix_store_size;
    // Where requests to stop arrive: SIGTERM and SIGINT if unset.
    std::optional<gopp::chan<gopp::os::Signal>> signals;

    // For tests: PATH for toolchain detection and nix-store (the process's
    // if unset), JOLT_TOKEN (the process's if unset), and the seams of
    // dist::WorkerOptions.
    std::optional<std::string> path;
    std::optional<std::optional<std::string>> env_token;
    std::vector<std::chrono::milliseconds> backoff;
    std::function<std::optional<std::string>()> sandbox_unavailable, audit_unavailable;
    std::function<std::variant<dist::WorkerToolchain, std::string>(const dist::WorkerToolchain&)> identify;
    download::Options http;
    // DIST-005: whether it has Nix (a store at /nix/store and nix-store on
    // PATH if unset), and its Nix store (dist::SystemNixStore if unset).
    std::optional<bool> has_nix;
    std::shared_ptr<dist::NixStore> nix_store;
    // Where the CPU limit is shared (engine::CpuSlots::DefaultDir if empty).
    std::string cpu_slots_dir;
    // Where device locks are shared (engine::DefaultDeviceLocksDir if
    // empty), the KVM device's path (/dev/kvm if unset), and the
    // environment whose JOLT_SECRET_<NAME> give secrets (the process's if
    // unset): SANDBOX-005, SANDBOX-006, SANDBOX-007.
    std::string device_locks_dir;
    std::optional<std::string> kvm_device;
    // The binfmt_misc directory whose registrations make it offer
    // caps.emulation (/proc/sys/fs/binfmt_misc if unset): SANDBOX-010.
    std::optional<std::string> binfmt_dir;
    std::optional<std::vector<std::pair<std::string, std::string>>> environment;
    // Called with the settings the worker runs with, before it starts.
    std::function<void(const dist::WorkerOptions&)> on_start;
};

// jolt worker: runs the worker until it is stopped, logging to err.
// Returns the exit code (dist::RunWorker), or 1 for a configuration error
// naming the file and the setting.
int Worker(const WorkerCliOptions& o, gopp::io::Writer& err);

}  // namespace jolt::cli
