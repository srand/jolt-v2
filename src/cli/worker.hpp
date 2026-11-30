// jolt worker: runs a worker from its configuration file (DIST-002).
#pragma once

#include "dist/worker.hpp"

#include <gopp/chan.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace jolt::cli {

struct WorkerCliOptions {
    // --config; /etc/jolt/worker.conf (%ProgramData%\jolt\worker.conf) without it.
    std::optional<std::filesystem::path> config;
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
    std::function<std::optional<std::string>()> sandbox_unavailable;
    std::function<std::variant<dist::WorkerToolchain, std::string>(const dist::WorkerToolchain&)> identify;
    download::Options http;
    // DIST-005: whether it has Nix (a store at /nix/store and nix-store on
    // PATH if unset), and its Nix store (dist::SystemNixStore if unset).
    std::optional<bool> has_nix;
    std::shared_ptr<dist::NixStore> nix_store;
    // Where the CPU limit is shared (engine::CpuSlots::DefaultDir if empty).
    std::filesystem::path cpu_slots_dir;
    // Called with the settings the worker runs with, before it starts.
    std::function<void(const dist::WorkerOptions&)> on_start;
};

// jolt worker: runs the worker until it is stopped, logging to err.
// Returns the exit code (dist::RunWorker), or 1 for a configuration error
// naming the file and the setting.
int Worker(const WorkerCliOptions& o, gopp::io::Writer& err);

}  // namespace jolt::cli
