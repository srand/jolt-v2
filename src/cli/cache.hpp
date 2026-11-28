// jolt cache serve: run the shared cache server (CACHE-003).
#pragma once

#include <gopp/chan.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace jolt::cli {

struct CacheServeOptions {
    // --config; /etc/jolt/cache.conf without it.
    std::optional<std::filesystem::path> config;
    // Command-line options, which override the file's settings of the same
    // name: --listen, --storage, --certificate, --key, --token-store and
    // --size-limit.
    std::optional<std::string> listen, storage, certificate, key, token_store, size_limit;
    // Where requests to stop arrive: SIGTERM and SIGINT if unset.
    std::optional<gopp::chan<gopp::os::Signal>> signals;
    // Called once the server listens, with its address; for tests.
    std::function<void(const std::string&)> on_listening;
};

// Runs the server until it is asked to stop, logging to err (CACHE-003).
// Returns the exit code: 1 for an error before it listens; after the first
// request to stop, 0 once calls in progress finished (for up to 30 s); 1 at
// once on a second request.
int CacheServe(const CacheServeOptions& o, gopp::io::Writer& err);

}  // namespace jolt::cli
