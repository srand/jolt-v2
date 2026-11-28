#include "dist/serve.hpp"

#include <gopp/fmt.hpp>
#include <gopp/net.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <format>
#include <memory>
#include <mutex>
#include <variant>

namespace jolt::dist {

namespace {

// The scheduler's log: one line per event, each starting with the UTC time
// (DIST-004).
struct timedLog {
    explicit timedLog(gopp::io::Writer& w) : w(w) {}
    void operator()(const std::string& line) {
        std::string t(gopp::time::Now().UTC().Format("2006-01-02T15:04:05.000Z").view());
        std::lock_guard g(mu);
        gopp::fmt::Println(w, "{} {}", t, line);
    }
    gopp::io::Writer& w;
    gopp::sync::Mutex mu;
};

}  // namespace

Authenticate TokenStoreAuthentication(std::shared_ptr<sec::Verifier> verifier) {
    return [verifier = std::move(verifier)](std::string_view token) -> Authentication {
        sec::Verified v = verifier->Verify(token);
        if (auto* id = std::get_if<sec::Identity>(&v)) return {Caller{id->token_id, std::string(sec::RoleName(id->role))}, id->token_id};
        const auto& refused = std::get<sec::Refused>(v);
        return {std::nullopt, refused.token_id.value_or("")};
    };
}

int RunScheduler(const ServeSettings& s, gopp::io::Writer& logw, gopp::chan<bool> stop, const std::function<void(const std::string&)>& ready) {
#ifndef __linux__
    gopp::fmt::Println(logw, "jolt scheduler: the scheduler runs only on Linux");
    return 2;
#endif
    auto log = std::make_shared<timedLog>(logw);
    if (s.cert.empty()) {
        (*log)("jolt scheduler: no certificate chain file is configured; the scheduler needs one (SEC-001)");
        return 1;
    }
    if (s.key.empty()) {
        (*log)("jolt scheduler: no private key file is configured; the scheduler needs one (SEC-001)");
        return 1;
    }
    auto [cert, cerr] = gopp::tls::LoadX509KeyPair(s.cert, s.key);
    if (cerr) {
        (*log)(std::format("jolt scheduler: the certificate {} and key {} can't be used: {}", s.cert, s.key, cerr.Error().view()));
        return 1;
    }
    gopp::tls::Config tls;
    tls.Certificates = {cert};

    auto [lis, lerr] = gopp::net::Listen("tcp", s.listen);
    if (lerr) {
        (*log)(std::format("jolt scheduler: can't listen on {}: {}", s.listen, lerr.Error().view()));
        return 1;
    }

    ServerOptions opts;
    opts.config = s.cluster;
    opts.config.jolt_version = s.version;
    opts.authenticate = s.authenticate;
    opts.log = [log](const std::string& line) { (*log)(line); };
    opts.verbose = s.verbose;
    opts.now = s.now;
    auto server = std::make_shared<SchedulerServer>(std::move(opts));

    auto served = gopp::make_chan<gopp::error>(1);
    gopp::go([server, lis, tls, served] { served.send(server->Serve(lis, tls)); });
    (*log)(std::format("Jolt {} scheduler listening on {}: ready", s.version, s.listen));
    if (ready) ready(s.listen);

    int code = 0;
    gopp::select(gopp::recv(stop, [&] {
                     (*log)("stopping");
                     server->Stop();
                     served.recv();
                 }),
                 gopp::recv(served, [&](gopp::error err) {
                     if (err) {
                         (*log)(std::format("jolt scheduler: serving on {} failed: {}", s.listen, err.Error().view()));
                         code = 1;
                     }
                 }));
    return code;
}

int CheckScheduler(std::string_view address, gopp::tls::Config verify, gopp::io::Writer& err) {
    verify.MinVersion = gopp::tls::VersionTLS13;
    verify.MaxVersion = 0;
    verify.InsecureSkipVerify = false;
    if (verify.ServerName.empty()) {
        auto [host, port, serr] = gopp::net::SplitHostPort(address);
        if (!serr) verify.ServerName = host;
    }
    auto [conn, derr] = gopp::net::Dial("tcp", address);
    if (derr) {
        gopp::fmt::Println(err, "jolt scheduler check: {}: {}", address, derr.Error().view());
        return 1;
    }
    auto t = gopp::tls::Client(conn, verify);
    if (auto herr = t->Handshake()) {
        t->Close();
        gopp::fmt::Println(err, "jolt scheduler check: {}: {}", address, herr.Error().view());
        return 1;
    }
    t->Close();
    return 0;
}

}  // namespace jolt::dist
