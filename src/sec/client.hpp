// The client's and worker's side of SEC-001: the token they authenticate
// with (JOLT_TOKEN or the token file, which jolt login writes), and TLS 1.3
// verified against the OS's root certificates plus the workspace's ca
// (ADR-0010, SEC-INV-001).
//
//     auto t = sec::LoadToken(sec::TokenSource::FromEnvironment());  // a token, none, or an error
//     auto tlsConfig = sec::ClientTLS(caPem);                         // or an error
//     grpc::WithPerRPCCredentials(sec::BearerCredentials(token))
#pragma once

#include <gopp/crypto/tls.hpp>
#include <gopp/grpc.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace jolt::sec {

// The token file: $XDG_CONFIG_HOME/jolt/token or ~/.config/jolt/token on
// Linux and macOS, %APPDATA%\jolt\token on Windows (SEC-001).
std::filesystem::path TokenFilePath();

// Where a client's token comes from: JOLT_TOKEN, if it is set, and
// otherwise the token file.
struct TokenSource {
    std::optional<std::string> env;  // JOLT_TOKEN's value, if set
    std::filesystem::path file;      // the token file
    static TokenSource FromEnvironment();
};

// The token to use: JOLT_TOKEN's if set, otherwise the token file's;
// nothing if neither is there. A token file that anyone but its owner can
// read or write is refused, with an error naming it and saying how to
// restrict it. Never contains the token.
struct TokenError {
    std::string message;
};
std::variant<std::optional<std::string>, TokenError> LoadToken(const TokenSource& source);

// jolt login: writes token to file, creating its directory (owner-only)
// and the file with mode 0600, replacing what was there. An error names the
// file, never the token.
std::optional<std::string> WriteTokenFile(const std::filesystem::path& file, std::string_view token);

// The TLS configuration of a client of a Jolt server: TLS 1.3 only, with
// the server's certificate verified against the OS's trusted roots plus the
// certificates in ca_pem (the workspace's ca, SEC-001), if any. An error if
// ca_pem has no certificate.
std::variant<gopp::tls::Config, std::string> ClientTLS(std::string_view ca_pem);

// The OS's trusted root certificates as PEM, as OpenSSL and Go find them
// on Linux and macOS: SSL_CERT_FILE and SSL_CERT_DIR if set, otherwise the
// system's bundle. Empty if none is found.
std::string SystemRootsPEM();

// Per-call credentials that send "authorization: Bearer <token>" only over
// TLS (ADR-0010), so never before the server's certificate has verified.
gopp::ptr<gopp::grpc::credentials::PerRPCCredentials> BearerCredentials(std::string token);

}  // namespace jolt::sec
