// jolt cache serve and jolt cache check: run the shared cache server, and
// check that it is ready (CACHE-003).
#pragma once

#include <gopp/chan.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace jolt::cli {

struct CacheServeOptions {
    // --config; /etc/jolt/cache.conf without it.
    std::optional<std::string> config;
    // Command-line options, which override the file's settings of the same
    // name: --listen, --storage, --certificate, --key, --token-store,
    // --size-limit and --min-free.
    std::optional<std::string> listen, storage, certificate, key, token_store, size_limit, min_free;
    // Where requests to stop arrive: SIGTERM and SIGINT if unset.
    std::optional<gopp::chan<gopp::os::Signal>> signals;
    // Called once the server listens, with its address; for tests.
    std::function<void(const std::string&)> on_listening;
    // The size of the storage's file system, for tests; statvfs if unset.
    std::function<std::optional<std::uint64_t>()> fs_size;
};

// Runs the server until it is asked to stop, logging to err (CACHE-003).
// Returns the exit code: 1 for an error before it listens; after the first
// request to stop, 0 once calls in progress finished (for up to 30 s); 1 at
// once on a second request.
int CacheServe(const CacheServeOptions& o, gopp::io::Writer& err);

// jolt cache check: connects to the server that the configuration file
// (config, or /etc/jolt/cache.conf) names and completes a TLS 1.3
// handshake that succeeds only if it presents the leaf certificate of the
// configuration's certificate file, sending no token and no request.
// Returns 0 if it does, and otherwise 1 with an error on err naming the
// address and the reason.
int CacheCheck(const std::optional<std::string>& config, gopp::io::Writer& err);

}  // namespace jolt::cli
