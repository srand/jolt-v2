#include "cli/cache.hpp"

#include "cache/server.hpp"
#include "cache/server_config.hpp"
#include "sec/grpc.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <chrono>
#include <filesystem>
#include <format>
#include <memory>

namespace jolt::cli {

namespace fs = std::filesystem;
using namespace gopp;

namespace {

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
    fs::path file = o.config ? fs::path(*o.config) : fs::path(cache::DefaultCacheConfig);
    auto loaded = cache::LoadServerConfig(file);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    cache::ServerConfig c = std::get<cache::ServerConfig>(loaded);
    if (o.listen) c.listen = *o.listen;
    if (o.storage) c.storage = fs::absolute(*o.storage);
    if (o.certificate) c.certificate = fs::absolute(*o.certificate);
    if (o.key) c.key = fs::absolute(*o.key);
    if (o.token_store) c.token_store = fs::absolute(*o.token_store);
    if (o.size_limit) {
        auto n = cache::ParseSize(*o.size_limit);
        if (!n) {
            fmt::Println(err, "--size-limit \"{}\" isn't a size: write bytes, or a number with B, KiB, MiB, GiB or TiB", *o.size_limit);
            return 1;
        }
        c.size_limit = *n;
    }
    if (auto e = cache::CheckServerConfig(c, file)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }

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
    fs::path file = config ? fs::path(*config) : fs::path(cache::DefaultCacheConfig);
    auto loaded = cache::LoadServerConfig(file);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    const auto& c = std::get<cache::ServerConfig>(loaded);
    if (!c.certificate) {
        fmt::Println(err, "{}: the certificate is missing: set certificate to the PEM file of the server's certificate chain", file.string());
        return 1;
    }
    return sec::CheckServer("jolt cache check", c.listen, *c.certificate, err);
}

}  // namespace jolt::cli
