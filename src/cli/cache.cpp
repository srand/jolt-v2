#include "cli/cache.hpp"
#include "files/paths.hpp"

#include "cache/server.hpp"
#include "cache/server_config.hpp"
#include "sec/grpc.hpp"

#include <gopp/fmt.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <chrono>
#include <format>
#include <memory>

namespace jolt::cli {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// The path made absolute against the working directory.
std::string absolute(const std::string& p) { return filepath::Abs(p).first.str(); }

// How long calls in progress may run once the server is asked to stop.
constexpr time::Duration StopGrace = 30 * time::Second;

// One line per event on err, each starting with the UTC time.
struct LogSink {
    io::Writer& err;
    sync::Mutex mu;
    void operator()(const std::string& line) {
        auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
        std::lock_guard g(mu);
        fmt::Println(err, "{:%Y-%m-%dT%H:%M:%SZ} {}", now, line);
    }
};

}  // namespace

int CacheServe(const CacheServeOptions& o, io::Writer& err) {
    std::string file = o.config ? *o.config : std::string(cache::DefaultCacheConfig);
    auto loaded = cache::LoadServerConfig(file);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    cache::ServerConfig c = std::get<cache::ServerConfig>(loaded);
    if (o.listen) c.listen = *o.listen;
    if (o.storage) c.storage = absolute(*o.storage);
    if (o.certificate) c.certificate = absolute(*o.certificate);
    if (o.key) c.key = absolute(*o.key);
    if (o.token_store) c.token_store = absolute(*o.token_store);
    if (o.size_limit) {
        auto n = cache::ParseSize(*o.size_limit);
        if (!n) {
            fmt::Println(err, "--size-limit \"{}\" isn't a size: write bytes, or a number with B, KiB, MiB, GiB or TiB", *o.size_limit);
            return 1;
        }
        c.size_limit = *n;
    }
    if (o.min_free) {
        auto n = cache::ParseSize(*o.min_free, true);
        if (!n) {
            fmt::Println(err, "--min-free \"{}\" isn't a size: write bytes, or a number with B, KiB, MiB, GiB or TiB", *o.min_free);
            return 1;
        }
        c.min_free = *n;
    }
    if (auto e = cache::CheckServerConfig(c, file)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    if (o.fs_size) c.fs_size = o.fs_size;
    if (auto e = cache::CheckMinFree(c, o.min_free ? std::string_view("--min-free") : std::string_view(file))) {
        fmt::Println(err, "{}", *e);
        return 1;
    }

#if defined(__APPLE__)
    // Only the tests run the server on macOS (docs/macos-port.md).
    fmt::Println(err, "the shared cache's store runs only on Linux");
    return 1;
#endif

    auto sink = std::make_shared<LogSink>(err);
    cache::ServerLog log = [sink](const std::string& line) { (*sink)(line); };
    auto started = cache::CacheServer::Start(c, log);
    if (auto* e = std::get_if<std::string>(&started)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    auto server = std::move(std::get<std::unique_ptr<cache::CacheServer>>(started));

    chan<os::Signal> signals;
    bool own = !o.signals;
    if (own) {
        signals = make_chan<os::Signal>(2);
        os::signal::Notify(signals, os::Interrupt, syscall::SIGTERM_);
    } else {
        signals = *o.signals;
    }
    if (o.on_listening) o.on_listening(server->Addr());


    cache::CacheServer* s = server.get();
    auto served = make_chan<gopp::error>(1);  // Serve returned
    auto stopped = make_chan<bool>(1);        // Shutdown returned
    go([s, served] { served.send(s->Serve()); });

    int code = 0;
    bool stopping = false, servedDone = false, stoppedDone = false, atOnce = false;
    while (!atOnce && !(servedDone && (!stopping || stoppedDone))) {
        select(recv(served,
                    [&](gopp::error e) {
                        servedDone = true;
                        if (e && !stopping) {
                            log(std::format("serving failed: {}", e.Error().view()));
                            code = 1;
                        }
                    }),
               recv(stopped, [&](bool) { stoppedDone = true; }),
               recv(signals, [&](os::Signal) {
                   if (!stopping) {
                       stopping = true;
                       go([s, stopped] { stopped.send(s->Shutdown(StopGrace)); });
                       return;
                   }
                   // A second request: stop at once. Uploads that weren't
                   // published are discarded.
                   log("stopping at once");
                   s->Close();
                   code = 1;
                   atOnce = true;
               }));
    }
    if (!servedDone) served.recv();
    if (stopping && !stoppedDone) stopped.recv();
    if (own) os::signal::Stop(signals);
    server.reset();
    log(std::format("stopped with exit code {}", code));
    return code;
}

int CacheCheck(const std::optional<std::string>& config, io::Writer& err) {
    std::string file = config ? *config : std::string(cache::DefaultCacheConfig);
    auto loaded = cache::LoadServerConfig(file);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    const auto& c = std::get<cache::ServerConfig>(loaded);
    if (!c.certificate) {
        fmt::Println(err, "{}: the certificate is missing: set certificate to the PEM file of the server's certificate chain", file);
        return 1;
    }
    return sec::CheckServer("jolt cache check", c.listen, *c.certificate, err);
}

}  // namespace jolt::cli
