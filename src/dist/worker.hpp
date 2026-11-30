// A worker (DIST-002, DIST-003, DIST-001): registers with the scheduler
// through Workers.Work of contracts/scheduler.proto over TLS 1.3 with its
// worker token (SEC-001), reports what it holds, receives jobs, stages
// their inputs and dependency artifacts from the shared cache by tree,
// recomputes and checks their fingerprints (ADR-0006, CACHE-INV-004), runs
// them in the sandbox with the local executor (SANDBOX-001), publishes
// their artifacts to the shared cache and reports the results. It
// reconnects as DIST-002 and DIST-004 say, and drains and deregisters when
// asked to stop.
//
// A job that needs the build's Nix environment (DIST-005) runs with it: the
// worker prepares each environment once, realising the store paths of its
// closure it doesn't hold and rooting them (dist::NixRoots), and resolves
// the job's programs, libraries and Nix toolchain through the environment's
// variables. A worker that can't realise a store path hands the job back
// with EnvironmentUnavailable.
#pragma once

#include "dist/nix_store.hpp"
#include "dist/worker_toolchains.hpp"
#include "download/download.hpp"
#include "engine/machine.hpp"

#include <gopp/chan.hpp>
#include <gopp/io.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dist {

struct WorkerOptions {
    std::string scheduler;  // https://<host>[:<port>]
    std::string cache;      // the shared cache, https://<host>[:<port>]
    std::string ca_pem;     // certificates trusted besides the OS's roots (SEC-001)
    std::string token;      // the worker token; never logged
    std::filesystem::path cache_dir;           // the local cache (CACHE-001)
    std::optional<std::uint64_t> cache_size;   // its size limit
    std::optional<int> cpus;                   // the CPU limit (ENGINE-005)
    std::filesystem::path cpu_slots_dir;       // where it is shared; CpuSlots::DefaultDir if empty (tests give their own)
    std::optional<std::uint64_t> memory_threshold;  // ENGINE-005; 10% of total RAM if unset
    std::string id;                            // the worker id (DIST-002)
    std::vector<WorkerToolchain> toolchains;   // what it offers, identified
    std::string version;                       // Jolt's version
    // DIST-005: a store at /nix/store and nix-store on PATH; the store, the
    // Nix binary caches of worker.conf it realises store paths from, and its
    // Nix store size limit (DIST-002). The store is SystemNixStore of
    // cache_dir/worker/nix-roots if unset; tests give their own.
    bool has_nix = false;
    std::shared_ptr<NixStore> nix_store;
    std::vector<std::string> nix_caches;
    std::optional<std::uint64_t> nix_store_size;  // DefaultNixStoreSize if unset
    // What it offers jobs with capabilities: /dev/kvm, the devices and the
    // secrets directory of worker.conf, and its environment's
    // JOLT_SECRET_<NAME> (SANDBOX-005, SANDBOX-006, SANDBOX-007). It
    // reports their names in RegisterWorker.caps (DIST-002).
    engine::Machine machine;

    // Waits between attempts to connect (principles.md: 1, 4, 10, 15, 20,
    // 25, 35 and 40 s; the last is repeated). Tests shorten them.
    std::vector<std::chrono::milliseconds> backoff;
    // CACHE-002's timeout for calls to the shared cache.
    std::chrono::milliseconds cache_timeout{10000};
    // Whether the sandbox can be set up (ADR-0008); sandbox::Unavailable
    // if unset.
    std::function<std::optional<std::string>()> sandbox_unavailable;
    // A toolchain's identity now, before each job (DIST-002);
    // IdentifyToolchain if unset.
    std::function<std::variant<WorkerToolchain, std::string>(const WorkerToolchain&)> identify;
    // How http jobs send their requests (DOWNLOAD-001); tests give a
    // transport that trusts their server.
    download::Options http;
};

// The staging error of a job whose description says its toolchain is the
// Nix toolchain of the environment it names, but whose toolchain identity
// isn't one of that environment's Nix toolchains (found): it names the
// job, both identities and the environment (DIST-005).
std::string NixToolchainMismatch(const std::string& job, const ident::Digest& wanted, const ident::Digest& environment,
                                 const std::vector<WorkerToolchain>& found);

// The principles.md backoff.
std::vector<std::chrono::milliseconds> DefaultBackoff();

// Runs the worker until it is asked to stop: each value received on stops
// is one request (SIGTERM, SIGINT). Logs to log, one line per event.
// Returns the exit code: 0 after a first request once its running jobs
// have finished and uploaded and it has deregistered; 1 after a second
// request, which stops its running jobs at once; and 1, without
// registering, if the sandbox can't be set up or the scheduler refuses it
// (another fingerprint format version or protocol, or its token), with an
// error naming the scheduler and why.
int RunWorker(const WorkerOptions& o, gopp::io::Writer& log, gopp::chan<bool> stops);

}  // namespace jolt::dist
