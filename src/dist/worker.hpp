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
#include <gopp/sync.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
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
    std::string cache_dir;                     // the local cache (CACHE-001)
    std::optional<std::uint64_t> cache_size;   // its size limit
    std::optional<int> cpus;                   // the CPU limit (ENGINE-005)
    std::string cpu_slots_dir;                 // where it is shared; CpuSlots::DefaultDir if empty (tests give their own)
    std::optional<std::uint64_t> memory_threshold;  // ENGINE-005; 10% of total RAM if unset
    std::string id;                            // the worker id (DIST-002)
    std::vector<WorkerToolchain> toolchains;   // what it offers, identified
    // The PATH it found its toolchains on, and a gcc or clang toolchain's
    // clang-tidy (CXX-010 rule 12); this process's if empty.
    std::string path;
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
    // Why this account can't audit a job, if it can't (SANDBOX-011 rule 9);
    // sandbox::AuditUnavailable if unset.
    std::function<std::optional<std::string>()> audit_unavailable;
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

// Hands a job's output on while it runs, in few events (ENGINE-006 rules 16
// and 29): Write only appends, so that it never blocks the sandbox that
// calls it; a fiber sends what is pending every `every`, or at once when
// `max` bytes are pending, each part with its stream and in the order it
// was written. Flush sends the rest in the caller's fiber; Stop ends the
// fiber and sends nothing more, which a cancelled attempt calls before it
// finishes. send is never called concurrently.
class OutputBatcher {
public:
    explicit OutputBatcher(std::function<void(std::string, bool)> send, std::chrono::milliseconds every = std::chrono::milliseconds(100),
                           std::size_t max = 64 * 1024);
    OutputBatcher(const OutputBatcher&) = delete;
    OutputBatcher& operator=(const OutputBatcher&) = delete;
    ~OutputBatcher();

    void Write(std::string_view data, bool to_stderr);
    void Flush();
    void Stop();
    // How many bytes were written so far.
    std::size_t Written();

private:
    void flushPending();

    std::function<void(std::string, bool)> send_;
    std::chrono::milliseconds every_;
    std::size_t max_;
    gopp::sync::Mutex mu_;      // pending_, size_, written_, stopped_
    gopp::sync::Mutex sendMu_;  // one send at a time, in order
    std::vector<std::pair<std::string, bool>> pending_;
    std::size_t size_ = 0, written_ = 0;
    bool stopped_ = false;
    gopp::chan<bool> stop_, wake_;
    gopp::sync::WaitGroup fiber_;
};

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
