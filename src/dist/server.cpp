#include "dist/server.hpp"

#include "scheduler_grpc.pb.hpp"
#include "sec/grpc.hpp"

#include <gopp/context.hpp>
#include <gopp/grpc.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <atomic>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace jolt::dist {

using gopp::chan;
using gopp::make_chan;
using gopp::make_ptr;
using gopp::ptr;
namespace grpc = gopp::grpc;
namespace codes = gopp::grpc::codes;
namespace http = gopp::http;
namespace context = gopp::context;

namespace {

codes::Code grpcCode(Code c) {
    switch (c) {
    case Code::ok: return codes::OK;
    case Code::invalid_argument: return codes::InvalidArgument;
    case Code::permission_denied: return codes::PermissionDenied;
    case Code::already_exists: return codes::AlreadyExists;
    case Code::not_found: return codes::NotFound;
    case Code::failed_precondition: return codes::FailedPrecondition;
    }
    return codes::Unknown;
}

gopp::error toError(const Status& s) {
    if (s.ok()) return nullptr;
    return grpc::status::Error(grpcCode(s.code), s.message);
}

// What a call's context carries to end its stream early: the request body
// that its receiving fiber reads. Closing it ends that read, so that the
// handler can return without leaving a fiber on a request that is gone.
const char bodyKey = 0;

struct bodyRef final : gopp::object {
    explicit bodyRef(ptr<gopp::io::ReadCloser> b) : body(std::move(b)) {}
    ptr<gopp::io::ReadCloser> body;
};

void closeBody(const ptr<context::Context>& ctx) {
    auto ref = gopp::dynamic_pointer_cast<bodyRef>(ctx ? ctx->Value(&bodyKey) : nullptr);
    if (ref && ref->body) ref->body->Close();
}

// The HTTP/2 handler in front of the gRPC server: it lends each call's
// context its request body, and its peer's address (sec::PeerOf).
struct frontHandler final : http::Handler {
    explicit frontHandler(ptr<grpc::Server> s) : next(jolt::sec::WithPeer(std::move(s))) {}
    void ServeHTTP(http::ResponseWriter& w, http::Request& r) override {
        auto ctx = context::WithValue(r.Context(), &bodyKey, make_ptr<bodyRef>(r.Body));
        auto r2 = r.WithContext(ctx);
        next->ServeHTTP(w, *r2);
    }
    ptr<http::Handler> next;
};

std::string hexId(std::string_view s) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (unsigned char c : s) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

}  // namespace

struct SchedulerServer::impl final : pb::BuildsServer, pb::WorkersServer {
    ServerOptions opts;
    gopp::sync::Mutex mu;  // the core
    Scheduler core;

    gopp::sync::Mutex callsMu;
    std::set<std::shared_ptr<chan<bool>>> calls;  // each open call's wake-up
    chan<bool> stopping = make_chan<bool>();      // closed by Stop
    std::atomic<bool> stopped{false};

    gopp::sync::Mutex serveMu;
    std::vector<std::shared_ptr<http::Server>> servers;
    ptr<pb::ClusterServer> cluster;  // DIST-008, if set

    explicit impl(ServerOptions o)
        : opts(std::move(o)), core(opts.config, opts.trees, opts.log, opts.verbose) {
        if (!opts.now) opts.now = [] { return Clock::now(); };
    }

    Clock::time_point now() const { return opts.now(); }

    void log(const std::string& line) const {
        if (opts.log) opts.log(line);
    }

    // Wakes every call to send what the core has for it.
    void wakeAll() {
        std::lock_guard g(callsMu);
        for (const auto& c : calls) c->trySend(true);
    }

    void tick() {
        {
            std::lock_guard g(mu);
            core.Tick(now());
        }
        wakeAll();
    }

    std::shared_ptr<chan<bool>> addCall() {
        auto c = std::make_shared<chan<bool>>(make_chan<bool>(1));
        std::lock_guard g(callsMu);
        calls.insert(c);
        return c;
    }
    void removeCall(const std::shared_ptr<chan<bool>>& c) {
        std::lock_guard g(callsMu);
        calls.erase(c);
    }

    // The caller of a call, from its "authorization: Bearer <token>"
    // metadata (SEC-001), or the UNAUTHENTICATED error that ends it.
    std::pair<Caller, gopp::error> authenticate(const ptr<context::Context>& ctx, std::string_view method) {
        auto values = grpc::metadata::ValueFromIncomingContext(ctx, "authorization");
        std::string token;
        if (values.size() == 1) {
            std::string_view v = values[0].view();
            constexpr std::string_view bearer = "Bearer ";
            if (v.starts_with(bearer)) token = std::string(v.substr(bearer.size()));
        }
        if (token.empty()) {
            log(std::format("{} refused as unauthenticated: no token", method));
            return {{}, grpc::status::Error(codes::Unauthenticated, "the call has no token")};
        }
        Authentication a = opts.authenticate ? opts.authenticate(token) : Authentication{};
        if (!a.caller) {
            if (a.token_id.empty()) {
                log(std::format("{} refused as unauthenticated: an unknown token", method));
            } else {
                log(std::format("{} refused as unauthenticated: token {} isn't valid", method, a.token_id));
            }
            return {{}, grpc::status::Error(codes::Unauthenticated, "the token isn't valid")};
        }
        return {*a.caller, nullptr};
    }

    void refused(std::string_view method, const Caller& who, const Status& s) {
        if (s.code == Code::permission_denied) {
            log(std::format("{} refused as permission denied: token {} ({}): {}", method, who.token_id, who.role, s.message));
        }
    }

    // ---- Builds.Build

    gopp::error Build(ptr<grpc::BidiStreamingServer<pb::ClientEvent, pb::BuildEvent>> stream) override {
        constexpr std::string_view method = pb::Builds_Build_FullMethodName;
        auto ctx = stream->Context();
        auto [who, aerr] = authenticate(ctx, method);
        if (aerr) return aerr;
        auto [first, rerr] = stream->Recv();
        if (rerr) return rerr == gopp::io::EOF_ ? grpc::status::Error(codes::InvalidArgument, "the call sent no message") : rerr;

        Scheduler::Connected c;
        {
            std::lock_guard g(mu);
            c = core.Connect(who, *first, now());
            if (c.status.ok()) core.Tick(now());
        }
        if (!c.status.ok()) {
            if (!first->Attach) refused(method, who, c.status);  // the core logs a refused attach
            return toError(c.status);
        }
        wakeAll();
        const std::string build = c.build;
        const std::uint64_t connection = c.connection;
        auto finished = std::make_shared<std::atomic<bool>>(false);
        return serveCall(
            stream, ctx,
            [this, build, connection, finished](const pb::ClientEvent& e) {
                if (e.Finish) finished->store(true);
                std::lock_guard g(mu);
                Status s = core.FromClient(build, connection, e, now());
                core.Tick(now());
                return s;
            },
            [this, build, connection] { return core.TakeEvents(build, connection); },
            [this, build, connection] { return core.ClientCallEnded(build, connection); },
            [this, build, finished]() -> gopp::error {
                if (finished->load() || !core.HasBuild(build)) return nullptr;
                return grpc::status::Error(codes::FailedPrecondition, std::format("another call attached to the build {}", hexId(build)));
            },
            [this, build, connection] { core.ClientGone(build, connection, now()); });
    }

    // ---- Workers.Work

    gopp::error Work(ptr<grpc::BidiStreamingServer<pb::WorkerEvent, pb::WorkerCommand>> stream) override {
        constexpr std::string_view method = pb::Workers_Work_FullMethodName;
        auto ctx = stream->Context();
        auto [who, aerr] = authenticate(ctx, method);
        if (aerr) return aerr;
        auto [first, rerr] = stream->Recv();
        if (rerr) return rerr == gopp::io::EOF_ ? grpc::status::Error(codes::InvalidArgument, "the call sent no message") : rerr;

        Scheduler::Registered r;
        {
            std::lock_guard g(mu);
            r = core.Connect(who, *first, now());
            if (r.status.ok()) core.Tick(now());
        }
        if (!r.status.ok()) {
            refused(method, who, r.status);
            return toError(r.status);
        }
        wakeAll();
        const std::string worker = r.worker;
        const std::uint64_t connection = r.connection;
        auto deregistered = std::make_shared<std::atomic<bool>>(false);
        return serveCall(
            stream, ctx,
            [this, worker, connection, deregistered](const pb::WorkerEvent& e) {
                if (e.Deregister) deregistered->store(true);
                std::lock_guard g(mu);
                Status s = core.FromWorker(worker, connection, e, now());
                core.Tick(now());
                return s;
            },
            [this, worker, connection] { return core.TakeCommands(worker, connection); },
            [this, worker, connection] { return core.WorkerCallEnded(worker, connection); },
            [this, worker, deregistered]() -> gopp::error {
                if (deregistered->load()) return nullptr;
                // Lost without a message for the worker timeout: it
                // registers again, as after a lost connection.
                if (!core.HasWorker(worker)) return grpc::status::Error(codes::Unavailable, std::format("the worker {} was lost", worker));
                return grpc::status::Error(codes::FailedPrecondition, std::format("the worker {} registered on another call", worker));
            },
            [this, worker, connection] { core.WorkerGone(worker, connection, now()); });
    }

    // One connected call: a fiber feeds the core what arrives, while this
    // one sends what the core has, until the call ends for the core, the
    // stream fails, an incoming message is refused or the server stops.
    // take, ended and endStatus run under the core's lock; gone runs under
    // it once the call is over.
    template <class Stream, class Feed, class Take, class Ended, class EndStatus, class Gone>
    gopp::error serveCall(const ptr<Stream>& stream, const ptr<context::Context>& ctx, Feed feed, Take take, Ended ended, EndStatus endStatus,
                          Gone gone) {
        auto wake = addCall();
        auto recvDone = make_chan<gopp::error>(1);
        gopp::go([this, stream, recvDone, feed] {
            for (;;) {
                auto [m, err] = stream->Recv();
                if (err) {
                    recvDone.send(err);
                    return;
                }
                Status s = feed(*m);
                wakeAll();
                if (!s.ok()) {
                    recvDone.send(toError(s));
                    return;
                }
            }
        });

        gopp::error result;
        bool receiving = true;
        bool ending = false;  // after a refused message or Stop: send what is left, then end
        for (;;) {
            bool over = false;
            decltype(take()) out;
            {
                std::lock_guard g(mu);
                out = take();
                if (!ending && ended()) {
                    over = true;
                    result = endStatus();
                }
            }
            for (const auto& m : out) {
                if (auto err = stream->Send(m)) {
                    if (!ending) result = err;
                    over = true;
                    break;
                }
            }
            if (over || ending) break;
            auto noteRecv = [&](gopp::error err) {
                receiving = false;
                // The client closed its side: keep sending until the call
                // ends. Any other error, or a refused message, ends it.
                if (err != gopp::io::EOF_) {
                    result = err;
                    ending = true;
                }
            };
            auto noteStop = [&] {
                result = grpc::status::Error(codes::Unavailable, "the scheduler is stopping");
                ending = true;
            };
            if (receiving) {
                gopp::select(gopp::recv(*wake, [] {}), gopp::recv(recvDone, noteRecv), gopp::recv(stopping, noteStop));
            } else {
                gopp::select(gopp::recv(*wake, [] {}), gopp::recv(stopping, noteStop));
            }
        }
        removeCall(wake);
        if (receiving) {
            closeBody(ctx);
            recvDone.recv();
        }
        {
            std::lock_guard g(mu);
            gone();
        }
        wakeAll();
        return result;
    }
};

SchedulerServer::SchedulerServer(ServerOptions opts) : impl_(make_ptr<impl>(std::move(opts))) {}

SchedulerServer::~SchedulerServer() { Stop(); }

gopp::error SchedulerServer::Serve(ptr<gopp::net::Listener> lis, gopp::tls::Config tls) {
    tls.MinVersion = gopp::tls::VersionTLS13;  // SEC-001: TLS 1.3 only
    tls.MaxVersion = 0;
    auto g = grpc::NewServer({grpc::MaxRecvMsgSize(MaxMessageSize), grpc::MaxSendMsgSize(MaxMessageSize)});
    pb::RegisterBuildsServer(*g, ptr<pb::BuildsServer>(impl_.get()));
    pb::RegisterWorkersServer(*g, ptr<pb::WorkersServer>(impl_.get()));
    {
        std::lock_guard l(impl_->serveMu);
        if (impl_->cluster) pb::RegisterClusterServer(*g, impl_->cluster);
    }

    auto srv = std::make_shared<http::Server>();
    srv->Handler = make_ptr<frontHandler>(g);
    http::Protocols p;
    p.SetHTTP2(true);  // HTTP/2 over TLS, and nothing else (SEC-INV-001)
    srv->Protocols = p;
    srv->TLSConfig = tls;
    {
        std::lock_guard l(impl_->serveMu);
        if (impl_->stopped) {
            lis->Close();
            return nullptr;
        }
        impl_->servers.push_back(srv);
    }

    // The periodic tick, until the server stops.
    auto self = impl_;
    gopp::go([self] {
        auto t = gopp::time::NewTicker(gopp::time::Duration(self->opts.tick));
        bool stop = false;
        while (!stop) {
            gopp::select(gopp::recv(t->C, [&] { self->tick(); }), gopp::recv(self->stopping, [&] { stop = true; }));
        }
        t->Stop();
    });

    gopp::error err = srv->ServeTLS(lis, "", "");
    if (err == http::ErrServerClosed) return nullptr;
    return err;
}

void SchedulerServer::Stop() {
    if (impl_->stopped.exchange(true)) return;
    std::vector<std::shared_ptr<http::Server>> servers;
    {
        std::lock_guard l(impl_->serveMu);
        servers = impl_->servers;
    }
    // Every open call ends with UNAVAILABLE; give them a moment to send
    // it before the connections close.
    impl_->stopping.close();
    for (int k = 0; k < 100; ++k) {
        {
            std::lock_guard g(impl_->callsMu);
            if (impl_->calls.empty()) break;
        }
        gopp::time::Sleep(std::chrono::milliseconds(10));
    }
    for (auto& s : servers) s->Close();
}

void SchedulerServer::SetCluster(ptr<pb::ClusterServer> cluster) {
    std::lock_guard l(impl_->serveMu);
    impl_->cluster = std::move(cluster);
}

std::pair<Caller, gopp::error> SchedulerServer::Authenticate(const ptr<context::Context>& ctx, std::string_view method) {
    return impl_->authenticate(ctx, method);
}

void SchedulerServer::LogPermissionDenied(std::string_view method, const Caller& who, const std::string& why) {
    impl_->refused(method, who, Status{Code::permission_denied, why});
}

std::pair<std::vector<Scheduler::WorkerSummary>, std::vector<Scheduler::ClientSummary>> SchedulerServer::Summary() {
    std::lock_guard g(impl_->mu);
    return {impl_->core.Workers(), impl_->core.Clients()};
}

void SchedulerServer::Tick() { impl_->tick(); }

void SchedulerServer::WithCore(const std::function<void(Scheduler&)>& f) {
    {
        std::lock_guard g(impl_->mu);
        f(impl_->core);
    }
    impl_->wakeAll();
}

}  // namespace jolt::dist
