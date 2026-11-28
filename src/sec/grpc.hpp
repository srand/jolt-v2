// What a Jolt gRPC server needs of SEC-001 (ADR-0010, SEC-INV-001): TLS 1.3
// with HTTP/2 only, with a certificate reloaded when its files change, the
// peer's address for the log, and the check of each call's token. Shared by
// the shared cache (CACHE-003) and the scheduler (DIST-004), as is the
// pinned check of jolt cache check and jolt scheduler check.
//
//     auto certs = sec::CertificateFiles::Load(cert, key, log);    // or an error
//     auto grpcServer = grpc::NewServer({grpc::UnaryInterceptor(...), ...});
//     http::Server srv{.Handler = sec::WithPeer(grpcServer)};
//     srv.Protocols = sec::HTTP2Only();
//     srv.Serve(tls::NewListener(tcpListener, sec::ServerTLS(certs)));
//
//     // in an interceptor, before any handler runs:
//     auto auth = sec::Authenticate(verifier, ctx);
//     if (auth.err) return auth.err;                     // UNAUTHENTICATED
#pragma once

#include "sec/token.hpp"

#include <gopp/context.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/grpc.hpp>
#include <gopp/io.hpp>
#include <gopp/net.hpp>
#include <gopp/net/http.hpp>
#include <gopp/sync.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::sec {

// A server's certificate chain and private key, from PEM files the operator
// configures (SEC-001). Safe from concurrent fibers.
class CertificateFiles {
public:
    using Log = std::function<void(const std::string&)>;

    // Reads and checks both files; an error names the file and the reason.
    static std::variant<std::shared_ptr<CertificateFiles>, std::string> Load(std::filesystem::path cert, std::filesystem::path key,
                                                                             Log log = {});

    // The certificate for a new connection. If either file changed, they
    // are read again first; a pair that doesn't load (such as a
    // certificate replaced before its key) is logged and the last good one
    // stays in use.
    gopp::tls::Certificate Current();

    CertificateFiles(std::filesystem::path cert, std::filesystem::path key, Log log) :
        cert_(std::move(cert)), key_(std::move(key)), log_(std::move(log)) {}

private:
    using Stamp = std::optional<std::pair<std::int64_t, std::uint64_t>>;  // mtime ns, inode
    Stamp stampOf(const std::filesystem::path& p) const;
    std::optional<std::string> load();  // under mu_; an error

    std::filesystem::path cert_, key_;
    Log log_;
    gopp::sync::Mutex mu_;
    Stamp certStamp_, keyStamp_;
    gopp::tls::Certificate current_;
};

// The TLS configuration of a Jolt server: TLS 1.3 only, ALPN "h2" only, and
// each handshake's certificate from certs (tls::Config::GetCertificate), so
// that new connections get a reloaded certificate.
gopp::tls::Config ServerTLS(std::shared_ptr<CertificateFiles> certs);

// The check of jolt scheduler check and jolt cache check (DIST-004,
// CACHE-003): connects to address and completes a TLS 1.3 handshake that
// succeeds only if the server presents the leaf certificate of the PEM file
// certificate, and so proves it holds its key. No CA and no host name are
// checked; no token and no request are sent. Returns 0 if it completes, and
// otherwise 1 with an error on err, after command, naming the address and
// the reason.
int CheckServer(std::string_view command, std::string_view address, const std::filesystem::path& certificate, gopp::io::Writer& err);

// HTTP/2 over TLS only: no HTTP/1, no clear-text HTTP/2.
gopp::http::Protocols HTTP2Only();

// An http::Handler that serves h's gRPC calls with the peer's address in
// each call's context, for PeerOf.
gopp::ptr<gopp::http::Handler> WithPeer(gopp::ptr<gopp::grpc::Server> h);
// The peer's "host:port" of a call served through WithPeer, or "".
std::string PeerOf(const gopp::ptr<gopp::context::Context>& ctx);

// The check of a call's token (its "authorization: Bearer" metadata).
struct CallAuth {
    std::optional<Identity> identity;     // when it is accepted
    std::optional<std::string> token_id;  // the token's id, if known: identity's, or a revoked token's
    gopp::error err;                      // UNAUTHENTICATED with RefusalMessage, when refused
};
CallAuth Authenticate(Verifier& verifier, const gopp::ptr<gopp::context::Context>& ctx);

// A status code as the gRPC specification spells it: "UNAUTHENTICATED".
std::string CodeName(gopp::grpc::codes::Code c);

}  // namespace jolt::sec
