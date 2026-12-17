#include "cache/server.hpp"

#include <gopp/chan.hpp>
#include <gopp/context.hpp>
#include <gopp/runtime.hpp>

#include <format>

namespace jolt::cache {

using namespace gopp;

std::variant<std::unique_ptr<CacheServer>, std::string> CacheServer::Start(const ServerConfig& config, ServerLog log) {
    if (!config.certificate || !config.key) return "the certificate and key are missing";
    std::unique_ptr<CacheServer> s(new CacheServer());
    s->config_ = config;
    s->log_ = log ? std::move(log) : [](const std::string&) {};
    const ServerLog& out = s->log_;

    // Never a key or a token: the key's path only.
    out(std::format("starting: listen {}, storage {}, certificate {}, key {}, token store {}, size limit {}, minimum free space {}",
                    config.listen, config.storage, *config.certificate, *config.key, config.TokenStore(),
                    config.size_limit ? std::format("{} bytes", *config.size_limit) : std::string("80% of the file system"),
                    config.min_free ? std::format("{} bytes", *config.min_free) : std::string("10% of the file system")));

    SharedStoreOptions so;
    so.limit = config.size_limit;
    so.min_free = config.min_free;
    so.free_space = config.free_space;
    so.fs_size = config.fs_size;
    so.on_evict = [out](const EvictionReport& r) {
        out(std::format("evicted {} artifacts, the include records of {} base fingerprints, {} Nix store paths and {} objects: {} bytes",
                        r.artifacts, r.include_records, r.nix_paths, r.objects, r.bytes));
    };
    auto opened = SharedStore::Open(config.storage, std::move(so));
    if (auto* e = std::get_if<StoreError>(&opened)) return e->message;
    s->store_ = std::move(std::get<std::unique_ptr<SharedStore>>(opened));

    auto certs = sec::CertificateFiles::Load(*config.certificate, *config.key, out);
    if (auto* e = std::get_if<std::string>(&certs)) return *e;
    s->certs_ = std::get<std::shared_ptr<sec::CertificateFiles>>(certs);

    s->verifier_ = std::make_unique<sec::Verifier>(config.TokenStore(), sec::Verifier::Options{.log = out, .now = {}});

    auto [ln, lerr] = net::Listen("tcp", config.listen);
    if (lerr) return std::format("can't listen on {}: {}", config.listen, lerr.Error().view());
    s->listener_ = ln;

    // Every call is counted, so that the server is destroyed only once its
    // handlers have returned.
    Interceptors guard = CacheInterceptors(*s->verifier_, out);
    auto* calls = &s->calls_;
    grpc::serverOptions o;
    grpc::UnaryInterceptor([guard, calls](ptr<context::Context> ctx, const proto::Message& req, const grpc::UnaryServerInfo& info,
                                          const grpc::UnaryHandler& h) {
        calls->Add(1);
        struct done {
            sync::WaitGroup* wg;
            ~done() { wg->Done(); }
        } d{calls};
        return guard.unary(ctx, req, info, h);
    }).apply(o);
    grpc::StreamInterceptor([guard, calls](ptr<object> srv, ptr<grpc::ServerStream> stream, const grpc::StreamServerInfo& info,
                                           const grpc::StreamHandler& h) {
        calls->Add(1);
        struct done {
            sync::WaitGroup* wg;
            ~done() { wg->Done(); }
        } d{calls};
        return guard.stream(srv, stream, info, h);
    }).apply(o);
    s->grpc_ = make_ptr<grpc::Server>(std::move(o));
    s->services_ = make_ptr<CacheServices>(*s->store_, out);
    v1::RegisterCacheServer(*s->grpc_, s->services_);
    v1::RegisterObjectStoreServer(*s->grpc_, s->services_);

    s->http_ = std::make_unique<http::Server>();
    s->http_->Handler = sec::WithPeer(s->grpc_);
    s->http_->Protocols = sec::HTTP2Only();
    return s;
}

CacheServer::~CacheServer() {
    Close();
    calls_.Wait();
    checks_.Wait();
}

void CacheServer::stopChecking() {
    if (!checksStopped_.exchange(true)) stopChecks_.close();
}

std::string CacheServer::Addr() const { return std::string(listener_->Addr()->String().view()); }

gopp::error CacheServer::Serve() {
    if (closed_) return nullptr;
    log_(std::format("ready on {} with storage {}", config_.listen, config_.storage));
    // Between uploads, the size limit and the minimum of free space are
    // checked at least once a minute (CACHE-002 rules 10 and 15).
    checks_.Add(1);
    go([this] {
        struct done {
            sync::WaitGroup* wg;
            ~done() { wg->Done(); }
        } d{&checks_};
        auto ticker = time::NewTicker(time::Duration(config_.check_interval));
        bool stop = false;
        while (!stop) {
            select(recv(ticker->C, [&](time::Time) { store_->EvictToLimit(); }), recv(stopChecks_, [&](bool) { stop = true; }));
        }
        ticker->Stop();
    });
    gopp::error err = http_->Serve(tls::NewListener(listener_, sec::ServerTLS(certs_)));
    // Stopping closes the listener first, so that a Serve that starts late
    // returns at once too.
    if (closed_ || err == http::ErrServerClosed) return nullptr;
    return err;
}

bool CacheServer::Shutdown(time::Duration timeout) {
    log_("stopping: no new connections or calls; waiting for the calls in progress");
    closed_ = true;
    stopChecking();
    listener_->Close();
    auto [ctx, cancel] = context::WithTimeout(context::Background(), timeout);
    http_->Shutdown(ctx);
    // Shutdown also reports the listener that was closed above; only the
    // time limit counts.
    bool late = ctx->Err() != nullptr;
    cancel();
    if (late) {
        log_("calls still in progress after the time limit are stopped");
        http_->Close();
    }
    return !late;
}

void CacheServer::Close() {
    closed_ = true;
    stopChecking();
    if (http_) http_->Close();
    if (listener_) listener_->Close();
}

}  // namespace jolt::cache
