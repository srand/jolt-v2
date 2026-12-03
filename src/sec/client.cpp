#include "sec/client.hpp"

#include <gopp/string.hpp>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <sstream>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace jolt::sec {

namespace fs = std::filesystem;
using namespace gopp;

namespace {

std::optional<std::string> readAll(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string trimmed(std::string s) {
    auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && space(s.back())) s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && space(s[i])) ++i;
    return s.substr(i);
}

}  // namespace

fs::path TokenFilePath() {
#if defined(_WIN32)
    const char* appdata = std::getenv("APPDATA");
    return fs::path(appdata ? appdata : ".") / "jolt" / "token";
#else
    if (const char* x = std::getenv("XDG_CONFIG_HOME"); x && *x) return fs::path(x) / "jolt" / "token";
    const char* home = std::getenv("HOME");
    return fs::path(home ? home : ".") / ".config" / "jolt" / "token";
#endif
}

TokenSource TokenSource::FromEnvironment() {
    TokenSource s;
    if (const char* t = std::getenv("JOLT_TOKEN")) s.env = std::string(t);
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
    struct stat st{};
    if (::stat(source.file.c_str(), &st) != 0) return std::optional<std::string>{};
    // Only its owner may read or write it (SEC-001).
    if ((st.st_mode & 077) != 0) {
        return TokenError{std::format("{}: the token file can be read or written by others than its owner; restrict it with: chmod 600 {}",
                                      source.file.string(), source.file.string())};
    }
#else
    // TODO(SEC-001): refuse a token file with an ACL entry for another user,
    // once Jolt builds for Windows.
    std::error_code ec;
    if (!fs::exists(source.file, ec)) return std::optional<std::string>{};
#endif
    auto text = readAll(source.file);
    if (!text) return TokenError{std::format("{}: can't read the token file", source.file.string())};
    std::string t = trimmed(*text);
    if (t.empty()) return std::optional<std::string>{};
    return std::optional<std::string>(std::move(t));
}

std::optional<std::string> WriteTokenFile(const fs::path& file, std::string_view token) {
    std::error_code ec;
    fs::path dir = file.parent_path();
    if (!dir.empty() && !fs::exists(dir, ec)) {
        fs::create_directories(dir, ec);
        if (ec) return std::format("{}: can't create the directory: {}", dir.string(), ec.message());
        fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
    }
    // Written aside with mode 0600 from the start, then renamed over the old one.
    std::mt19937_64 rng(std::random_device{}());
    fs::path tmp = file;
    tmp += std::format(".{:016x}.tmp", rng());
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return std::format("{}: can't write the token file: {}", file.string(), std::strerror(errno));
    std::string content = std::string(token) + "\n";
    bool ok = ::fchmod(fd, 0600) == 0;
    for (std::size_t off = 0; ok && off < content.size();) {
        auto n = ::write(fd, content.data() + off, content.size() - off);
        if (n <= 0) ok = false;
        else off += static_cast<std::size_t>(n);
    }
    ok = ::fsync(fd) == 0 && ok;
    ok = ::close(fd) == 0 && ok;
    if (!ok) {
        fs::remove(tmp, ec);
        return std::format("{}: can't write the token file", file.string());
    }
    fs::rename(tmp, file, ec);
    if (ec) {
        std::error_code rec;
        fs::remove(tmp, rec);
        return std::format("{}: can't write the token file: {}", file.string(), ec.message());
    }
    return std::nullopt;
}

std::string SystemRootsPEM() {
    // As Go's crypto/x509 on Linux, and OpenSSL's defaults (SSL_CERT_FILE,
    // SSL_CERT_DIR).
    std::string out;
    auto addFile = [&](const fs::path& p) -> bool {
        auto t = readAll(p);
        if (!t || t->find("-----BEGIN CERTIFICATE-----") == std::string::npos) return false;
        out += *t;
        if (!out.ends_with("\n")) out += "\n";
        return true;
    };
    auto addDir = [&](const fs::path& d) -> bool {
        bool any = false;
        std::error_code ec;
        for (fs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fec;
            if (fs::is_regular_file(it->path(), fec) && addFile(it->path())) any = true;
        }
        return any;
    };
    const char* file = std::getenv("SSL_CERT_FILE");
    const char* dir = std::getenv("SSL_CERT_DIR");
    if (file || dir) {
        if (file) addFile(file);
        if (dir) {
            std::string dirs = dir;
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
