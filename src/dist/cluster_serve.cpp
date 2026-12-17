#include "dist/cluster_serve.hpp"

#include "cache/server.hpp"
#include "dist/serve.hpp"
#include "dist/server_config.hpp"
#include "sec/grpc.hpp"

#include "scheduler_grpc.pb.hpp"

#include <gopp/context.hpp>
#include <gopp/crypto/subtle.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/crypto/x509.hpp>
#include <gopp/encoding/pem.hpp>
#include <gopp/fmt.hpp>
#include <gopp/grpc.hpp>
#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>

#include <atomic>
#include <format>
#include <map>
#include <memory>
#include <mutex>

namespace jolt::dist {

using namespace gopp;
namespace codes = gopp::grpc::codes;

namespace {

// How long the shared cache's calls in progress may run once it is asked
// to stop (CACHE-003).
constexpr time::Duration StopGrace = 30 * time::Second;

std::string utcNow() { return std::string(time::Now().UTC().Format("2006-01-02T15:04:05.000Z").view()); }

// The log of jolt cluster serve: each line prefixed with the part it is
// of, "scheduler", "cache" or "cluster".
struct ClusterLog {
    explicit ClusterLog(io::Writer& w) : w(w) {}
    // A line of its own or the cache's, after the time.
    void line(std::string_view prefix, std::string_view text) { raw(std::format("{}: {} {}", prefix, utcNow(), text)); }
    void raw(std::string_view text) {
        std::lock_guard g(mu);
        fmt::Println(w, "{}", text);
    }
    io::Writer& w;
    sync::Mutex mu;
};

// The scheduler's log, whose lines start with the time: each one prefixed.
struct PrefixWriter final : io::Writer {
    PrefixWriter(std::shared_ptr<ClusterLog> log, std::string prefix) : log(std::move(log)), prefix(std::move(prefix)) {}
    std::pair<isize, error> Write(std::span<const byte> p) override {
        std::lock_guard g(mu);
        pending.append(reinterpret_cast<const char*>(p.data()), p.size());
        for (auto nl = pending.find('\n'); nl != std::string::npos; nl = pending.find('\n')) {
            log->raw(std::format("{}: {}", prefix, std::string_view(pending).substr(0, nl)));
            pending.erase(0, nl + 1);
        }
        return {static_cast<isize>(p.size()), nullptr};
    }
    std::shared_ptr<ClusterLog> log;
    std::string prefix;
    sync::Mutex mu;
    std::string pending;
};

slice<byte> toSlice(std::string_view s) { return slice<byte>::of(as_bytes(s)); }

// The DER of a PEM certificate.
std::string derOf(const std::string& pemText) {
    auto [block, rest] = pem::Decode(pemText);
    (void)rest;
    if (!block) return {};
    return std::string(reinterpret_cast<const char*>(block->Bytes.data()), block->Bytes.size());
}

// Whether a machine name may be recorded: not empty, and no control
// character, which would break a log line.
bool validMachine(std::string_view m) {
    if (m.empty()) return false;
    for (unsigned char c : m) {
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

// The Cluster service of contracts/scheduler.proto (DIST-008).
struct ClusterService final : pb::ClusterServer {
    ClusterInfo info;
    std::shared_ptr<ClusterLog> log;
    std::string serveSecret;
    std::atomic<SchedulerServer*> scheduler{nullptr};
    std::atomic<cache::CacheServer*> cache{nullptr};
    std::atomic<bool> cacheReady{false};

    void say(const std::string& line) { log->line("cluster", line); }

    std::pair<ptr<pb::EnrollResponse>, error> Enroll(ptr<context::Context> ctx, const pb::EnrollRequest& in) override {
        std::string peer = sec::PeerOf(ctx);
        if (peer.empty()) peer = "an unknown peer";
        std::string_view secret(reinterpret_cast<const char*>(in.JoinSecret.data()), in.JoinSecret.size());
        std::string machine = in.Machine.str();
        // Never the join secret, nor the machine name of a malformed request.
        if (secret.size() != sec::JoinSecretSize || !validMachine(machine)) {
            say(std::format("refused an enrollment from {}: a malformed request", peer));
            return {nullptr, grpc::status::Error(codes::InvalidArgument,
                                                 "a malformed enrollment: the join secret must be 32 bytes and the machine name not empty, without "
                                                 "control characters")};
        }
        auto role = RoleOfJoinSecret(info.files, secret);
        if (auto* e = std::get_if<std::string>(&role)) {
            say(std::format("refused an enrollment from {}: the join secrets can't be read: {}", peer, *e));
            return {nullptr, grpc::status::Error(codes::Unavailable, "the cluster can't read its join secrets")};
        }
        auto r = std::get<std::optional<sec::Role>>(role);
        if (!r) {
            say(std::format("refused an enrollment from {}: its join secret isn't one the cluster holds", peer));
            return {nullptr, grpc::status::Error(codes::Unauthenticated, "the join secret isn't one this cluster holds")};
        }
        auto created = sec::EnrolledTokens(info.files.SchedulerTokens(), info.files.CacheTokens()).Enroll(*r, machine);
        if (auto* e = std::get_if<sec::StoreError>(&created)) {
            say(std::format("refused an enrollment from {}: {}", peer, e->message));
            return {nullptr, grpc::status::Error(codes::Unavailable, "the cluster can't write its token stores")};
        }
        const auto& c = std::get<sec::TokenStore::Created>(created);
        say(std::format("enrolled token {} with role {} for the machine {} from {}", c.info.id, sec::RoleName(c.info.role), machine, peer));
        auto res = make_ptr<pb::EnrollResponse>();
        res->Token = string(c.token);
        res->TokenId = string(c.info.id);
        res->Role = string(sec::RoleName(c.info.role));
        res->CaCertificate = toSlice(derOf(info.ca_pem));
        return {res, nullptr};
    }

    std::pair<ptr<pb::ListResponse>, error> List(ptr<context::Context> ctx, const pb::ListRequest&) override {
        auto values = grpc::metadata::ValueFromIncomingContext(ctx, "authorization");
        std::string_view want = serveSecret;
        bool ok = values.size() == 1 && values[0].view().starts_with("Bearer ") &&
                  subtle::ConstantTimeCompare(as_bytes(values[0].view().substr(7)), as_bytes(want)) == 1;
        if (!ok) return {nullptr, grpc::status::Error(codes::Unauthenticated, "jolt cluster ls authenticates with the secret of the running jolt cluster serve")};

        // Machine names by token id (SEC-001 rule 5).
        std::map<std::string, std::string> machines;
        auto tokens = sec::TokenStore(info.files.SchedulerTokens()).List();
        if (auto* list = std::get_if<std::vector<sec::TokenInfo>>(&tokens)) {
            for (const auto& t : *list) {
                if (t.machine) machines[t.id] = *t.machine;
            }
        }
        auto machineOf = [&](const std::string& id) {
            auto it = machines.find(id);
            return it == machines.end() ? std::string() : it->second;
        };
        auto res = make_ptr<pb::ListResponse>();
        res->Scheduler = make_ptr<pb::ServerState>();
        res->Scheduler->Address = string(info.SchedulerAddress());
        res->Scheduler->Ready = scheduler.load() != nullptr;
        res->Cache = make_ptr<pb::ServerState>();
        res->Cache->Address = string(info.CacheAddress());
        if (auto* c = cache.load(); c && cacheReady) {
            res->Cache->Ready = true;
            res->Cache->UsedSize = c->Store().Size();
            res->Cache->SizeLimit = c->Store().Limit();
        }
        if (auto* s = scheduler.load()) {
            auto [workers, clients] = s->Summary();
            for (const auto& w : workers) {
                auto m = make_ptr<pb::WorkerState>();
                m->WorkerId = string(w.id);
                m->TokenId = string(w.token_id);
                m->Machine = string(machineOf(w.token_id));
                m->Os = string(w.os);
                m->Arch = string(w.arch);
                m->Cpus = w.cpus;
                m->Running = w.running;
                m->Connection = w.state == Scheduler::WorkerSummary::State::connected  ? pb::WorkerState_Connection::CONNECTED
                                : w.state == Scheduler::WorkerSummary::State::draining ? pb::WorkerState_Connection::DRAINING
                                                                                       : pb::WorkerState_Connection::DISCONNECTED;
                res->Workers = append(std::move(res->Workers), m);
            }
            for (const auto& c : clients) {
                auto m = make_ptr<pb::ClientState>();
                m->TokenId = string(c.token_id);
                m->Machine = string(machineOf(c.token_id));
                m->Role = string(c.role);
                m->Builds = c.builds;
                res->Clients = append(std::move(res->Clients), m);
            }
        }
        return {res, nullptr};
    }
};

}  // namespace

int ServeCluster(const ClusterServeOptions& o, io::Writer& logw) {
    auto loaded = LoadCluster(o.dir);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(logw, "jolt cluster serve: {}", *e);
        return 1;
    }
    const ClusterInfo info = std::get<ClusterInfo>(loaded);
    const ClusterFiles& files = info.files;

    auto sl = LoadSchedulerConfig(files.SchedulerConf());
    if (auto* e = std::get_if<std::string>(&sl)) {
        fmt::Println(logw, "jolt cluster serve: {}", *e);
        return 1;
    }
    SchedulerFileConfig sc = std::get<SchedulerFileConfig>(sl);
    if (auto e = CheckSchedulerConfig(sc, files.SchedulerConf())) {
        fmt::Println(logw, "jolt cluster serve: {}", *e);
        return 1;
    }
    auto cl = cache::LoadServerConfig(files.CacheConf());
    if (auto* e = std::get_if<std::string>(&cl)) {
        fmt::Println(logw, "jolt cluster serve: {}", *e);
        return 1;
    }
    cache::ServerConfig cc = std::get<cache::ServerConfig>(cl);
    if (o.cache_settings) o.cache_settings(cc);
    if (auto e = cache::CheckServerConfig(cc, files.CacheConf())) {
        fmt::Println(logw, "jolt cluster serve: {}", *e);
        return 1;
    }
    if (auto e = cache::CheckMinFree(cc, files.CacheConf())) {
        fmt::Println(logw, "jolt cluster serve: {}", *e);
        return 1;
    }

    auto log = std::make_shared<ClusterLog>(logw);
    auto say = [log](const std::string& line) { log->line("cluster", line); };

    // The secret jolt cluster ls authenticates with, while it runs.
    auto service = make_ptr<ClusterService>();
    service->info = info;
    service->log = log;
    service->serveSecret = sec::NewToken();
    if (auto e = WriteClusterFile(files.ServeSecret(), service->serveSecret + "\n", 0600)) {
        fmt::Println(logw, "jolt cluster serve: {}", *e);
        return 1;
    }
    struct removeSecret {
        std::string p;
        ~removeSecret() { (void)os::Remove(p); }
    } cleanup{files.ServeSecret()};

    // The shared cache (CACHE-003).
    auto started = cache::CacheServer::Start(cc, [log](const std::string& line) { log->line("cache", line); });
    if (auto* e = std::get_if<std::string>(&started)) {
        log->line("cache", std::format("jolt cluster serve: the shared cache can't start: {}", *e));
        return 1;
    }
    auto cacheServer = std::move(std::get<std::unique_ptr<cache::CacheServer>>(started));
    cache::CacheServer* cs = cacheServer.get();
    service->cache = cs;
    auto served = make_chan<gopp::error>(1);
    service->cacheReady = true;
    go([cs, served] { served.send(cs->Serve()); });

    // The scheduler (DIST-004), with the Cluster service.
    ServeSettings s;
    s.listen = sc.listen;
    s.cert = *sc.certificate;
    s.key = *sc.key;
    s.token_store = sc.token_store;
    s.cluster = sc.cluster;
    if (o.scheduler_settings) o.scheduler_settings(s.cluster);
    s.version = o.version;
    s.cluster_service = [service](SchedulerServer& srv) -> ptr<pb::ClusterServer> {
        service->scheduler = &srv;
        return service;
    };
    auto schedLog = std::make_shared<PrefixWriter>(log, "scheduler");
    auto stopScheduler = make_chan<bool>();
    auto schedReady = make_chan<std::string>(1);
    auto schedExit = make_chan<int>(1);
    go([s, schedLog, stopScheduler, schedReady, schedExit] {
        schedExit.send(RunScheduler(s, *schedLog, stopScheduler, [schedReady](const std::string& a) { schedReady.send(a); }));
    });
    bool schedulerUp = false;
    select(recv(schedReady, [&](std::string) { schedulerUp = true; }), recv(schedExit, [&](int) {}));
    if (!schedulerUp) {
        service->scheduler = nullptr;
        service->cacheReady = false;
        cs->Close();
        served.recv();
        say("jolt cluster serve: the scheduler couldn't start; stopped with exit code 1");
        return 1;
    }

    say(std::format("ready at {}: the scheduler on port {}, the shared cache on port {}", info.advertise, info.scheduler_port, info.cache_port));
    if (o.on_ready) o.on_ready(info);

    // The server certificate is renewed while it runs (rule 10); the
    // servers reload it for their next connections (SEC-001).
    auto now = o.now ? o.now : [] { return time::Now(); };
    auto renew = [&] {
        Renewal r = RenewServerCertificate(files, now());
        if (!r.error.empty()) {
            say(std::format("can't renew the server certificate {}: {}", files.ServerCert(), r.error));
        } else if (r.renewed) {
            say(std::format("renewed the server certificate {} from the cluster's CA, valid until {}", files.ServerCert(),
                            std::string(r.not_after.UTC().Format("2006-01-02T15:04:05Z").view())));
        }
    };
    renew();
    auto ticker = time::NewTicker(time::Duration(o.renew_check));

    // Asked to stop (rule 9): the scheduler as DIST-004, the shared cache
    // as CACHE-003; a second request stops at once.
    int code = 0;
    bool stopping = false, atOnce = false, schedDone = false, cacheServed = false, cacheStopped = false;
    auto stopped = make_chan<bool>(1);
    auto beginStop = [&] {
        stopping = true;
        say("stopping");
        service->cacheReady = false;
        stopScheduler.close();
        go([cs, stopped] { stopped.send(cs->Shutdown(StopGrace)); });
    };
    while (!(schedDone && cacheServed && (stopping ? cacheStopped : true))) {
        select(recv(o.stops,
                    [&](bool) {
                        if (!stopping) {
                            beginStop();
                        } else if (!atOnce) {
                            // Uploads that weren't published are discarded.
                            say("stopping at once");
                            atOnce = true;
                            code = 1;
                            cs->Close();
                        }
                    }),
               recv(schedExit,
                    [&](int c) {
                        schedDone = true;
                        service->scheduler = nullptr;
                        if (!stopping) {
                            say("the scheduler stopped; stopping the shared cache");
                            code = c ? c : 1;
                            beginStop();
                        }
                    }),
               recv(served,
                    [&](gopp::error e) {
                        cacheServed = true;
                        if (!stopping) {
                            say(std::format("the shared cache stopped{}{}; stopping the scheduler", e ? ": " : "", e ? e.Error().str() : ""));
                            code = 1;
                            beginStop();
                        }
                    }),
               recv(stopped, [&](bool) { cacheStopped = true; }), recv(ticker->C, [&](time::Time) { renew(); }));
    }
    ticker->Stop();
    service->cache = nullptr;
    cacheServer.reset();
    say(std::format("stopped with exit code {}", code));
    return code;
}

int ListCluster(const std::string& dir, io::Writer& out, io::Writer& err) {
    auto loaded = LoadCluster(dir);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "jolt cluster ls: {}", *e);
        return 1;
    }
    const ClusterInfo& info = std::get<ClusterInfo>(loaded);
    auto notRunning = [&](std::string_view why) {
        fmt::Println(err, "jolt cluster ls: the cluster in {} isn't running: start it with jolt cluster serve --dir {} ({})", dir, dir, why);
        return 1;
    };
    auto [data, rerr] = os::ReadFile(info.files.ServeSecret());
    if (rerr) return notRunning("no jolt cluster serve runs on it");
    std::string secret(asStringView(data));
    while (!secret.empty() && (secret.back() == '\n' || secret.back() == '\r')) secret.pop_back();

    // The scheduler on this machine, verified against the cluster's CA for
    // the advertise address.
    tls::Config cfg;
    cfg.MinVersion = tls::VersionTLS13;
    cfg.MaxVersion = tls::VersionTLS13;
    cfg.RootCAs = x509::NewCertPool();
    cfg.RootCAs->AppendCertsFromPEM(info.ca_pem);
    cfg.ServerName = string(info.advertise);
    const std::string target = net::JoinHostPort("127.0.0.1", std::to_string(info.scheduler_port)).str();
    auto [cc, cerr] = grpc::NewClient(target, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(cfg))});
    if (cerr) return notRunning(cerr.Error().str());
    auto [ctx, cancel] = context::WithTimeout(context::Background(), 10 * time::Second);
    ctx = grpc::metadata::AppendToOutgoingContext(ctx, {"authorization", "Bearer " + secret});
    auto [res, lerr] = pb::NewClusterClient(cc)->List(ctx, pb::ListRequest{});
    cancel();
    cc->Close();
    if (lerr) {
        auto s = grpc::status::Convert(lerr);
        return notRunning(std::format("its scheduler on {} didn't answer: {}", target, s->Message().str()));
    }

    auto size = [](std::uint64_t b) { return cache::FormatSize(b); };
    auto server = [&](std::string_view name, const ptr<pb::ServerState>& st, bool cache) {
        if (!st) return;
        std::string line = std::format("{:<10} {:<24} {}", name, st->Address.str(), st->Ready ? "ready" : "not ready");
        if (cache && st->Ready) line += std::format(", {} used of {}", size(st->UsedSize), size(st->SizeLimit));
        fmt::Println(out, "{}", line);
    };
    server("scheduler", res->Scheduler, false);
    server("cache", res->Cache, true);
    for (const auto& w : res->Workers) {
        std::string_view state = w->Connection == pb::WorkerState_Connection::CONNECTED  ? "connected"
                                 : w->Connection == pb::WorkerState_Connection::DRAINING ? "draining"
                                                                                          : "connection lost, not yet lost";
        fmt::Println(out, "worker     {} machine {} token {} {}/{} {} CPUs, {} jobs running, {}", w->WorkerId.str(),
                     w->Machine.view().empty() ? std::string("-") : w->Machine.str(), w->TokenId.str(), w->Os.str(), w->Arch.str(), w->Cpus,
                     w->Running, state);
    }
    for (const auto& c : res->Clients) {
        fmt::Println(out, "client     {} token {} role {}, {} build{} open", c->Machine.view().empty() ? std::string("-") : c->Machine.str(),
                     c->TokenId.str(), c->Role.str(), c->Builds, c->Builds == 1 ? "" : "s");
    }
    return 0;
}

}  // namespace jolt::dist
