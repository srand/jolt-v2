#include "sec/client.hpp"
#include "files/paths.hpp"

#include "files/acl.hpp"

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/string.hpp>
#include <gopp/syscall.hpp>

#include <format>
#include <random>
#include <system_error>

namespace jolt::sec {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

std::optional<std::string> readAll(const std::string& p) {
    auto [data, err] = os::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(asStringView(data));
}

// strerror's message for a system call's error, as std::error_code gave it.
std::string message(const gopp::error& err) {
    if (const auto* e = errors::As<syscall::Errno>(err)) return std::generic_category().message(e->Code);
    return std::string(err->Error().view());
}

// The variable's value, or fallback if it isn't set.
std::string envOr(std::string_view name, std::string_view fallback) {
    auto [v, ok] = os::LookupEnv(name);
    return ok ? v.str() : std::string(fallback);
}

std::string trimmed(std::string s) {
    auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && space(s.back())) s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && space(s[i])) ++i;
    return s.substr(i);
}

}  // namespace

std::string TokenFilePath() {
#if defined(_WIN32)
    return filepath::Join(envOr("APPDATA", "."), "jolt", "token").str();
#else
    if (auto x = os::Getenv("XDG_CONFIG_HOME"); !x.empty()) return filepath::Join(x, "jolt", "token").str();
    return filepath::Join(envOr("HOME", "."), ".config", "jolt", "token").str();
#endif
}

TokenSource TokenSource::FromEnvironment() {
    TokenSource s;
    if (auto [t, ok] = os::LookupEnv("JOLT_TOKEN"); ok) s.env = t.str();
    s.file = TokenFilePath();
    return s;
}

std::variant<std::optional<std::string>, TokenError> LoadToken(const TokenSource& source) {
    if (source.env) {
        std::string t = trimmed(*source.env);
        if (t.empty()) return std::optional<std::string>{};
        return std::optional<std::string>(std::move(t));
    }
#if !defined(_WIN32)
    auto [st, err] = os::Stat(source.file);
    if (err) return std::optional<std::string>{};
    // Only its owner may read or write it (SEC-001).
    if ((st->Mode() & 077) != 0) {
        return TokenError{std::format("{}: the token file can be read or written by others than its owner; restrict it with: chmod 600 {}",
                                      source.file, source.file)};
    }
#else
    if (os::Stat(source.file).second) return std::optional<std::string>{};
    // Only its owner, SYSTEM and the Administrators group may have access
    // through its ACL (SEC-001 rule 11).
    auto seen = files::ExposedTo(source.file);
    if (seen.error) return TokenError{*seen.error};
    if (seen.exposed) {
        return TokenError{std::format("{}: the token file can be read or written by others than its owner: its ACL grants {} access; remove "
                                      "that entry, for example with: {}",
                                      source.file, seen.exposed->account, files::IcaclsHint(source.file, seen.exposed->owner))};
    }
#endif
    auto text = readAll(source.file);
    if (!text) return TokenError{std::format("{}: can't read the token file", source.file)};
    std::string t = trimmed(*text);
    if (t.empty()) return std::optional<std::string>{};
    return std::optional<std::string>(std::move(t));
}

std::optional<std::string> WriteTokenFile(const std::string& file, std::string_view token) {
    // The directory, as std::filesystem::path::parent_path gave it: none
    // for a file name without one.
    const auto slash = file.rfind('/');
    std::string dir = slash == std::string::npos ? std::string() : file.substr(0, slash);
    if (slash == 0) dir = "/";
    if (!dir.empty() && os::Stat(dir).second) {
        if (auto err = os::MkdirAll(dir, 0777)) return std::format("{}: can't create the directory: {}", dir, message(err));
        (void)os::Chmod(dir, 0700);
    }
    // Written aside with mode 0600 from the start, then renamed over the old one.
    std::mt19937_64 rng(std::random_device{}());
    const std::string tmp = file + std::format(".{:016x}.tmp", rng());
    auto [f, oerr] = os::OpenFile(tmp, os::O_WRONLY_ | os::O_CREATE_ | os::O_EXCL_, 0600);
    if (oerr) return std::format("{}: can't write the token file: {}", file, message(oerr));
    std::string content = std::string(token) + "\n";
    bool ok = !f->Chmod(0600);
    if (ok) ok = !f->WriteString(content).second;
    ok = !f->Sync() && ok;
    ok = !f->Close() && ok;
    if (!ok) {
        (void)os::Remove(tmp);
        return std::format("{}: can't write the token file", file);
    }
    // On Windows, an ACL of its owner, SYSTEM and the Administrators group
    // alone, which LoadToken accepts (SEC-001 rule 11).
    if (auto e = files::RestrictToOwner(tmp)) {
        (void)os::Remove(tmp);
        return *e;
    }
    if (auto err = os::Rename(tmp, file)) {
        (void)os::Remove(tmp);
        return std::format("{}: can't write the token file: {}", file, message(err));
    }
    return std::nullopt;
}

std::string SystemRootsPEM() {
    // As Go's crypto/x509 on Linux, and OpenSSL's defaults (SSL_CERT_FILE,
    // SSL_CERT_DIR).
    std::string out;
    auto addFile = [&](const std::string& p) -> bool {
        auto t = readAll(p);
        if (!t || t->find("-----BEGIN CERTIFICATE-----") == std::string::npos) return false;
        out += *t;
        if (!out.ends_with("\n")) out += "\n";
        return true;
    };
    auto addDir = [&](const std::string& d) -> bool {
        bool any = false;
        auto [entries, err] = os::ReadDir(d);
        for (const auto& e : entries) {
            const std::string p = filepath::Join(d, e->Name()).str();
            if (auto [fi, serr] = os::Stat(p); !serr && fi->Mode().IsRegular() && addFile(p)) any = true;
        }
        return any;
    };
    auto [file, hasFile] = os::LookupEnv("SSL_CERT_FILE");
    auto [dir, hasDir] = os::LookupEnv("SSL_CERT_DIR");
    if (hasFile || hasDir) {
        if (hasFile) addFile(file.str());
        if (hasDir) {
            std::string dirs = dir.str();
            for (std::size_t start = 0; start <= dirs.size();) {
                auto colon = dirs.find(':', start);
                std::string d = dirs.substr(start, colon == std::string::npos ? std::string::npos : colon - start);
                if (!d.empty()) addDir(d);
                if (colon == std::string::npos) break;
                start = colon + 1;
            }
        }
        return out;
    }
    for (const char* f : {"/etc/ssl/certs/ca-certificates.crt",                 // Debian, Ubuntu, Gentoo, Arch
                          "/etc/pki/tls/certs/ca-bundle.crt",                   // Fedora, RHEL 6
                          "/etc/ssl/ca-bundle.pem",                             // openSUSE
                          "/etc/pki/tls/cacert.pem",                            // OpenELEC
                          "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // CentOS, RHEL 7
                          "/etc/ssl/cert.pem"}) {                               // Alpine, macOS
        if (addFile(f)) return out;
    }
    for (const char* d : {"/etc/ssl/certs", "/etc/pki/tls/certs"}) {
        if (addDir(d)) return out;
    }
    return out;
}

std::variant<tls::Config, std::string> ClientTLS(std::string_view ca_pem) {
    tls::Config cfg;
    cfg.MinVersion = tls::VersionTLS13;
    cfg.MaxVersion = tls::VersionTLS13;
    if (!ca_pem.empty()) {
        // With RootCAs set, only its certificates are trusted: the OS's, then
        // the workspace's.
        auto pool = x509::NewCertPool();
        if (!pool->AppendCertsFromPEM(ca_pem)) return std::string("it holds no PEM certificate");
        std::string roots = SystemRootsPEM();
        if (!roots.empty()) pool->AppendCertsFromPEM(roots);
        cfg.RootCAs = pool;
    }
    return cfg;
}

namespace {

class Bearer final : public grpc::credentials::PerRPCCredentials {
public:
    explicit Bearer(std::string t) : token_(std::move(t)) {}
    std::pair<std::map<string, string>, gopp::error> GetRequestMetadata(ptr<context::Context>, std::span<const string>) override {
        return {{{string("authorization"), string("Bearer " + token_)}}, nullptr};
    }
    bool RequireTransportSecurity() const override { return true; }

private:
    std::string token_;
};

}  // namespace

ptr<grpc::credentials::PerRPCCredentials> BearerCredentials(std::string token) { return make_ptr<Bearer>(std::move(token)); }

}  // namespace jolt::sec
