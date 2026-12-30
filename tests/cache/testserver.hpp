// A real shared cache server in process for tests of its clients
// (CACHE-002, SEC-001): jolt cache serve's CacheServer on a loopback port,
// with TLS 1.3 and the test certificate of localhost and 127.0.0.1 issued
// by test CA 1, and tokens of its token store.
#pragma once

#include "cache/server.hpp"
#include "sec/testcert.hpp"
#include "sec/token.hpp"

#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <string>
#include <vector>

// Skips the test on Windows, where the shared cache doesn't run: its server
// is Linux's (docs/windows-port.md). On macOS only the tests run it, for the
// client and the worker (docs/macos-port.md).
#if defined(_WIN32)
#define JOLT_SKIP_WITHOUT_SHARED_CACHE() GTEST_SKIP() << "the shared cache runs only on Linux (docs/windows-port.md)"
#else
#define JOLT_SKIP_WITHOUT_SHARED_CACHE() (void)0
#endif

// Skips a test of the commands jolt scheduler and jolt cache serve on macOS,
// where they refuse to run (DIST-004 rule 1).
#if defined(__APPLE__)
#define JOLT_SKIP_WHERE_SERVERS_REFUSE() GTEST_SKIP() << "the scheduler and the shared cache run only on Linux: their commands refuse"
#else
#define JOLT_SKIP_WHERE_SERVERS_REFUSE() (void)0
#endif

namespace jolt::testing {

class TestCacheServer {
public:
    // A server whose storage, certificate and token store are under dir.
    explicit TestCacheServer(std::string dir) : dir_(std::move(dir)) {
        const std::string tls = gopp::filepath::Join(dir_, "tls").str();
        (void)gopp::os::MkdirAll(tls, 0777);
        (void)gopp::os::WriteFile(gopp::filepath::Join(tls, "cache.pem").str(), certs::Leaf1, 0666);
        (void)gopp::os::WriteFile(gopp::filepath::Join(tls, "cache.key").str(), certs::LeafKey1, 0666);
        config_.listen = "127.0.0.1:0";
        config_.storage = gopp::filepath::Join(dir_, "storage").str();
        config_.certificate = gopp::filepath::Join(tls, "cache.pem").str();
        config_.key = gopp::filepath::Join(tls, "cache.key").str();
        // Independent of the test machine's free space; tests of the
        // minimum set it (CACHE-002 rule 15).
        config_.min_free = 0;
    }
    ~TestCacheServer() { Stop(); }

    cache::ServerConfig& Config() { return config_; }

    // Starts it; listen overrides the address, such as a port chosen
    // earlier.
    void Start() {
        auto r = cache::CacheServer::Start(config_, [this](const std::string& l) {
            std::lock_guard g(mu_);
            log_.push_back(l);
        });
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<cache::CacheServer>>(r)) << std::get<std::string>(r);
        server_ = std::move(std::get<std::unique_ptr<cache::CacheServer>>(r));
        served_ = gopp::make_chan<gopp::error>(1);
        cache::CacheServer* s = server_.get();
        auto ch = served_;
        gopp::go([s, ch] { ch.send(s->Serve()); });
        for (int i = 0; i < 500 && !Logged("ready on"); ++i) gopp::time::Sleep(10 * gopp::time::Millisecond);
    }
    void Stop() {
        if (!server_) return;
        server_->Shutdown(5 * gopp::time::Second);
        served_.recv();
        server_.reset();
    }

    std::string Addr() const { return server_->Addr(); }
    // https://127.0.0.1:<port>
    std::string Url() const { return "https://" + Addr(); }
    cache::SharedStore& Store() { return server_->Store(); }

    std::string Token(sec::Role role) {
        auto r = sec::TokenStore(config_.TokenStore()).Create(role);
        return std::get<sec::TokenStore::Created>(r).token;
    }
    // Revokes every token of the store.
    void RevokeAll() {
        sec::TokenStore store(config_.TokenStore());
        auto list = store.List();
        for (const auto& t : std::get<std::vector<sec::TokenInfo>>(list)) store.Revoke(t.id);
    }

    bool Logged(std::string_view part) {
        std::lock_guard g(mu_);
        for (const auto& l : log_) {
            if (l.find(part) != std::string::npos) return true;
        }
        return false;
    }
    std::string Log() {
        std::lock_guard g(mu_);
        std::string out;
        for (const auto& l : log_) out += l + "\n";
        return out;
    }

private:
    std::string dir_;
    cache::ServerConfig config_;
    std::unique_ptr<cache::CacheServer> server_;
    gopp::chan<gopp::error> served_;
    gopp::sync::Mutex mu_;
    std::vector<std::string> log_;
};

// A TCP listener on a loopback port that never accepts, so that a TLS
// handshake with it never completes: a server that doesn't answer.
class SilentServer {
public:
    SilentServer() {
        auto [ln, err] = gopp::net::Listen("tcp", "127.0.0.1:0");
        EXPECT_FALSE(err) << err;
        ln_ = ln;
    }
    ~SilentServer() {
        if (ln_) ln_->Close();
    }
    std::string Url() const { return "https://" + std::string(ln_->Addr()->String().view()); }

private:
    gopp::ptr<gopp::net::Listener> ln_;
};

// A loopback port that nothing listens on (any more).
inline std::string FreeAddr() {
    auto [ln, err] = gopp::net::Listen("tcp", "127.0.0.1:0");
    std::string addr(ln->Addr()->String().view());
    ln->Close();
    return addr;
}

}  // namespace jolt::testing
