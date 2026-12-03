#include "sec/grpc.hpp"

#include <gopp/encoding/base64.hpp>
#include <gopp/errors.hpp>
#include <gopp/fmt.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include <sys/stat.h>

namespace jolt::sec {

namespace fs = std::filesystem;
using namespace gopp;

std::variant<std::shared_ptr<CertificateFiles>, std::string> CertificateFiles::Load(fs::path cert, fs::path key, Log log) {
    auto c = std::make_shared<CertificateFiles>(std::move(cert), std::move(key), std::move(log));
    std::lock_guard g(c->mu_);
    if (auto err = c->load()) return *err;
    return c;
}

CertificateFiles::Stamp CertificateFiles::stampOf(const fs::path& p) const {
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return std::nullopt;
    return std::pair{static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec, static_cast<std::uint64_t>(st.st_ino)};
}

std::optional<std::string> CertificateFiles::load() {
    Stamp cs = stampOf(cert_), ks = stampOf(key_);
    certStamp_ = cs;
    keyStamp_ = ks;
    if (!cs) return std::format("can't read the certificate {}", cert_.string());
    if (!ks) return std::format("can't read the key {}", key_.string());
    auto [pair, err] = tls::LoadX509KeyPair(cert_.string(), key_.string());
    if (err) return std::format("can't load the certificate {} and key {}: {}", cert_.string(), key_.string(), err.Error().view());
    current_ = pair;
    return std::nullopt;
}

tls::Certificate CertificateFiles::Current() {
    std::lock_guard g(mu_);
    if (stampOf(cert_) != certStamp_ || stampOf(key_) != keyStamp_) {
        if (auto err = load()) {
            if (log_) log_(std::format("certificate reload failed, keeping the current certificate: {}", *err));
        } else if (log_) {
            log_(std::format("reloaded the certificate {} and key {}", cert_.string(), key_.string()));
        }
    }
    return current_;
}

tls::Config ServerTLS(std::shared_ptr<CertificateFiles> certs) {
    tls::Config cfg;
    cfg.GetCertificate = [certs = std::move(certs)](const tls::ClientHelloInfo&) -> std::pair<std::optional<tls::Certificate>, gopp::error> {
        return {certs->Current(), nullptr};
    };
    cfg.NextProtos = {string("h2")};
    cfg.MinVersion = tls::VersionTLS13;
    cfg.MaxVersion = tls::VersionTLS13;
    return cfg;
}

namespace {

// The DER of the first certificate of a PEM file, or an error.
struct Leaf {
    std::string der;
    std::string err;
};

Leaf leafOf(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return {{}, std::format("can't read the certificate {}", file.string())};
    std::stringstream ss;
    ss << in.rdbuf();
    std::string pem = ss.str();
    constexpr std::string_view begin = "-----BEGIN CERTIFICATE-----", end = "-----END CERTIFICATE-----";
    auto b = pem.find(begin);
    auto e = b == std::string::npos ? std::string::npos : pem.find(end, b);
    if (e == std::string::npos) return {{}, std::format("{} holds no PEM certificate", file.string())};
    std::string body;
    for (char c : std::string_view(pem).substr(b + begin.size(), e - b - begin.size())) {
        if (c != '\n' && c != '\r' && c != ' ' && c != '\t') body += c;
    }
    auto [der, err] = base64::StdEncoding.DecodeString(body);
    if (err || der.size() == 0) return {{}, std::format("{} holds no PEM certificate", file.string())};
    return {std::string(reinterpret_cast<const char*>(der.data()), der.size()), {}};
}

}  // namespace

int CheckServer(std::string_view command, std::string_view address, const fs::path& certificate, io::Writer& err) {
    Leaf leaf = leafOf(certificate);
    if (!leaf.err.empty()) {
        fmt::Println(err, "{}: {}: {}", command, address, leaf.err);
        return 1;
    }
    tls::Config cfg;
    cfg.MinVersion = tls::VersionTLS13;
    cfg.MaxVersion = tls::VersionTLS13;
    cfg.NextProtos = {string("h2")};
    // Pinned: the server's leaf must be the file's, whoever issued it and
    // whatever names it holds. The handshake itself proves the server
    // holds its key.
    cfg.InsecureSkipVerify = true;
    cfg.VerifyPeerCertificate = [want = leaf.der, certificate](const std::vector<slice<byte>>& raw,
                                                                const std::vector<std::vector<slice<byte>>>&) -> gopp::error {
        if (raw.empty()) return errors::New("the server presented no certificate");
        if (std::string_view(reinterpret_cast<const char*>(raw[0].data()), raw[0].size()) != want) {
            return errors::New(string(std::format("the server's certificate isn't the one in {}", certificate.string())));
        }
        return nullptr;
    };
    auto [conn, derr] = net::Dial("tcp", address);
    if (derr) {
        fmt::Println(err, "{}: {}: {}", command, address, derr.Error().view());
        return 1;
    }
    auto t = tls::Client(conn, cfg);
    if (auto herr = t->Handshake()) {
        t->Close();
        fmt::Println(err, "{}: {}: {}", command, address, herr.Error().view());
        return 1;
    }
    t->Close();
    return 0;
}

namespace {

const char peerKey = 0;

struct peerValue final : object {
    explicit peerValue(std::string a) : addr(std::move(a)) {}
    std::string addr;
};

class peerHandler final : public http::Handler {
public:
    explicit peerHandler(ptr<grpc::Server> s) : s_(std::move(s)) {}
    void ServeHTTP(http::ResponseWriter& w, http::Request& r) override {
        auto ctx = context::WithValue(r.Context(), &peerKey, make_ptr<peerValue>(std::string(r.RemoteAddr.view())));
        auto r2 = r.WithContext(ctx);
        s_->ServeHTTP(w, *r2);
    }

private:
    ptr<grpc::Server> s_;
};

}  // namespace

http::Protocols HTTP2Only() {
    http::Protocols p;
    p.SetHTTP2(true);
    return p;
}

ptr<http::Handler> WithPeer(ptr<grpc::Server> h) { return make_ptr<peerHandler>(std::move(h)); }

std::string PeerOf(const ptr<context::Context>& ctx) {
    if (!ctx) return {};
    auto v = dynamic_pointer_cast<peerValue>(ctx->Value(&peerKey));
    return v ? v->addr : std::string();
}

CallAuth Authenticate(Verifier& verifier, const ptr<context::Context>& ctx) {
    std::vector<std::string> values;
    for (const auto& v : grpc::metadata::ValueFromIncomingContext(ctx, "authorization")) values.emplace_back(v.view());
    Verified r = verifier.VerifyAuthorization(values);
    CallAuth out;
    if (auto* id = std::get_if<Identity>(&r)) {
        out.identity = *id;
        out.token_id = id->token_id;
        return out;
    }
    const auto& refused = std::get<Refused>(r);
    out.token_id = refused.token_id;
    out.err = grpc::status::Error(grpc::codes::Unauthenticated, RefusalMessage(refused.reason));
    return out;
}

std::string CodeName(grpc::codes::Code c) {
    using grpc::codes::Code;
    switch (c) {
        case Code::OK: return "OK";
        case Code::Canceled: return "CANCELLED";
        case Code::Unknown: return "UNKNOWN";
        case Code::InvalidArgument: return "INVALID_ARGUMENT";
        case Code::DeadlineExceeded: return "DEADLINE_EXCEEDED";
        case Code::NotFound: return "NOT_FOUND";
        case Code::AlreadyExists: return "ALREADY_EXISTS";
        case Code::PermissionDenied: return "PERMISSION_DENIED";
        case Code::ResourceExhausted: return "RESOURCE_EXHAUSTED";
        case Code::FailedPrecondition: return "FAILED_PRECONDITION";
        case Code::Aborted: return "ABORTED";
        case Code::OutOfRange: return "OUT_OF_RANGE";
        case Code::Unimplemented: return "UNIMPLEMENTED";
        case Code::Internal: return "INTERNAL";
        case Code::Unavailable: return "UNAVAILABLE";
        case Code::DataLoss: return "DATA_LOSS";
        case Code::Unauthenticated: return "UNAUTHENTICATED";
    }
    return std::format("CODE({})", static_cast<unsigned>(c));
}

}  // namespace jolt::sec
