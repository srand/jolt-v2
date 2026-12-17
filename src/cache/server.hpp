// The shared cache server (CACHE-003): the services of contracts/cache.proto
// over a SharedStore, on one TLS 1.3 listener with HTTP/2 and no clear-text
// listener of any kind (SEC-INV-001). Every call is authenticated with a
// token of the server's token store (SEC-001), which is reread when it
// changes, as is the certificate.
//
//     auto s = CacheServer::Start(config, log);   // or an error, before it listens
//     s->Serve();                                  // prints the ready line first
//     ...
//     s->Shutdown(30 * time::Second);              // from another fiber
#pragma once

#include "cache/server_config.hpp"
#include "cache/service.hpp"
#include "cache/shared_store.hpp"
#include "sec/grpc.hpp"
#include "sec/token.hpp"

#include <gopp/chan.hpp>
#include <gopp/grpc.hpp>
#include <gopp/net.hpp>
#include <gopp/net/http.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <atomic>
#include <memory>
#include <string>
#include <variant>

namespace jolt::cache {

class CacheServer {
public:
    // Logs the configuration, opens the storage (creating it, removing
    // partial uploads and expired holds), loads the certificate and the
    // token store, and listens. An error names what is at fault: the
    // storage directory, a certificate file or the address.
    static std::variant<std::unique_ptr<CacheServer>, std::string> Start(const ServerConfig& config, ServerLog log);
    ~CacheServer();
    CacheServer(const CacheServer&) = delete;
    CacheServer& operator=(const CacheServer&) = delete;

    // The address it listens on, as "host:port".
    std::string Addr() const;
    SharedStore& Store() { return *store_; }

    // Logs that it is ready, naming the address and the storage directory,
    // and serves until Shutdown or Close. Answers no request before that
    // line.
    gopp::error Serve();
    // Stops accepting connections and new calls, and lets calls in progress
    // finish for up to timeout, then closes what is left. Whether every
    // call finished in time.
    bool Shutdown(gopp::time::Duration timeout);
    // Closes the listener and every connection now.
    void Close();

private:
    CacheServer() = default;
    void stopChecking();

    ServerConfig config_;
    ServerLog log_;
    std::unique_ptr<SharedStore> store_;
    std::shared_ptr<sec::CertificateFiles> certs_;
    std::unique_ptr<sec::Verifier> verifier_;
    gopp::ptr<CacheServices> services_;
    gopp::ptr<gopp::grpc::Server> grpc_;
    gopp::ptr<gopp::net::Listener> listener_;
    std::unique_ptr<gopp::http::Server> http_;
    gopp::sync::WaitGroup calls_;
    std::atomic<bool> closed_{false};  // Shutdown or Close was called
    // The periodic check of the size limit and free space, which Serve
    // starts and Shutdown and Close stop.
    gopp::chan<bool> stopChecks_ = gopp::make_chan<bool>();
    std::atomic<bool> checksStopped_{false};
    gopp::sync::WaitGroup checks_;
};

}  // namespace jolt::cache
