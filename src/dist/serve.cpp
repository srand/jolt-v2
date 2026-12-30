#include "dist/serve.hpp"

#include "sec/grpc.hpp"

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
#if defined(_WIN32)  // on macOS the tests run it; jolt scheduler refuses (DIST-004 rule 1)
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
    auto loaded = sec::CertificateFiles::Load(s.cert, s.key, [log](const std::string& line) { (*log)(line); });
    if (auto* e = std::get_if<std::string>(&loaded)) {
        (*log)(std::format("jolt scheduler: {}", *e));
        return 1;
    }
    gopp::tls::Config tls = sec::ServerTLS(std::get<std::shared_ptr<sec::CertificateFiles>>(loaded));

    Authenticate authenticate = s.authenticate;
    if (!authenticate) {
        auto verifier = std::make_shared<sec::Verifier>(
            s.token_store, sec::Verifier::Options{.log = [log](const std::string& line) { (*log)(line); }, .now = {}});
        authenticate = TokenStoreAuthentication(verifier);
    }

    auto [lis, lerr] = gopp::net::Listen("tcp", s.listen);
    if (lerr) {
        (*log)(std::format("jolt scheduler: can't listen on {}: {}", s.listen, lerr.Error().view()));
        return 1;
    }

    ServerOptions opts;
    opts.config = s.cluster;
    opts.config.jolt_version = s.version;
    opts.authenticate = authenticate;
    opts.log = [log](const std::string& line) { (*log)(line); };
    opts.verbose = s.verbose;
    opts.now = s.now;
    auto server = std::make_shared<SchedulerServer>(std::move(opts));
    if (s.cluster_service) server->SetCluster(s.cluster_service(*server));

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

int CheckScheduler(std::string_view address, const std::string& certificate, gopp::io::Writer& err) {
    return sec::CheckServer("jolt scheduler check", address, certificate, err);
}

}  // namespace jolt::dist
