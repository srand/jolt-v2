// The scheduler on the network (DIST-001, DIST-002, DIST-004, SEC-001):
// the gRPC server of contracts/scheduler.proto, run in process on a
// loopback port over TLS 1.3, with real gRPC clients posing as a build
// client and workers, and a test token store behind the Authenticate
// seam. The server's clock is simulated, so that retention and timeouts
// are tested without waiting.
#include "cache/testserver.hpp"
#include "cli/main.hpp"
#include "files/paths.hpp"
#include "cli/scheduler.hpp"
#include "dist/serve.hpp"
#include "dist/server_config.hpp"
#include "dist/server.hpp"
#include "dist/testcert.hpp"
#include "sec/testcert.hpp"
#include "sec/token.hpp"

#include "scheduler_grpc.pb.hpp"
#include "util/clock.hpp"

#include <gopp/bytes.hpp>
#include <gopp/context.hpp>
#include <gopp/grpc.hpp>
#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <format>
#include <map>
#include <mutex>
#include <set>

using namespace jolt::dist;
using namespace std::chrono_literals;
using gopp::make_ptr;
using gopp::ptr;
namespace grpc = gopp::grpc;
namespace codes = gopp::grpc::codes;
namespace context = gopp::context;
namespace tls = gopp::tls;
namespace testcert = jolt::testing::testcert;
namespace certs = jolt::testing::certs;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

bool exists(std::string_view p) { return !os::Stat(p).second; }
void writeFile(std::string_view p, std::string_view text) { os::WriteFile(p, text, 0666); }

gopp::slice<gopp::byte> bytes(std::string_view s) {
    gopp::slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}
std::string text(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }
bool contains(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

std::string buildId(char c) { return std::string(16, c); }
std::string identity(char c) { return std::string(32, c); }

// The tokens of the test token store (SEC-001).
constexpr std::string_view ciToken = "jolt_CIexampleCIexampleCIexampleCIexampleCIe";
constexpr std::string_view devToken = "jolt_DEVexampleDEVexampleDEVexampleDEVexampl";
constexpr std::string_view workerToken = "jolt_WORKERexampleWORKERexampleWORKERexampl";
constexpr std::string_view revokedToken = "jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampleE";

Authentication testTokens(std::string_view token) {
    if (token == ciToken) return {Caller{"t-ci", "ci"}, "t-ci"};
    if (token == devToken) return {Caller{"t-dev", "developer"}, "t-dev"};
    if (token == workerToken) return {Caller{"t-w", "worker"}, "t-w"};
    if (token == revokedToken) return {std::nullopt, "t-7"};
    return {};
}

tls::Config serverTLS() {
    auto [cert, err] = tls::X509KeyPair(testcert::localhostCert, testcert::localhostKey);
    EXPECT_FALSE(err) << err;
    tls::Config cfg;
    cfg.Certificates = {cert};
    return cfg;
}

tls::Config clientTLS() {
    tls::Config cfg;
    cfg.RootCAs = gopp::x509::NewCertPool();
    EXPECT_TRUE(cfg.RootCAs->AppendCertsFromPEM(testcert::localhostCert));
    return cfg;
}

using BuildStream = grpc::BidiStreamingClient<pb::ClientEvent, pb::BuildEvent>;
using WorkStream = grpc::BidiStreamingClient<pb::WorkerEvent, pb::WorkerCommand>;

// A scheduler server on a loopback port, on a simulated clock.
struct Cluster {
    Clock::time_point base = Clock::now();
    std::atomic<std::int64_t> offset{0};  // nanoseconds the clock has been advanced
    gopp::sync::Mutex logMu;
    std::vector<std::string> logs;
    std::unique_ptr<SchedulerServer> server;
    gopp::chan<gopp::error> served = gopp::make_chan<gopp::error>(1);
    std::string addr;
    ptr<grpc::ClientConn> cc;
    std::vector<context::CancelFunc> cancels;

    explicit Cluster(SchedulerConfig c = {}, bool verbose = false, Authenticate authenticate = testTokens) {
        ServerOptions o;
        o.config = c;
        o.config.jolt_version = "0.1.0";
        o.authenticate = std::move(authenticate);
        o.log = [this](const std::string& line) {
            std::lock_guard g(logMu);
            logs.push_back(line);
        };
        o.verbose = verbose;
        o.now = [this] { return base + std::chrono::nanoseconds(offset.load()); };
        o.tick = 20ms;
        server = std::make_unique<SchedulerServer>(std::move(o));
        auto [ln, err] = gopp::net::Listen("tcp", "127.0.0.1:0");
        EXPECT_FALSE(err) << err;
        addr = std::string(ln->Addr()->String().view());
        auto ch = served;
        auto* s = server.get();
        gopp::go([s, ln, ch] { ch.send(s->Serve(ln, serverTLS())); });
        cc = dial();
    }

    ~Cluster() {
        for (auto& c : cancels) c();
        cc->Close();
        server->Stop();
        EXPECT_FALSE(served.recv());
    }

    ptr<grpc::ClientConn> dial(tls::Config cfg = clientTLS()) {
        auto [c, err] = grpc::NewClient(addr, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(cfg)),
                                                grpc::WithDefaultCallOptions_MaxCallRecvMsgSize(MaxMessageSize)});
        EXPECT_FALSE(err) << err;
        return c;
    }

    // A call's context: the token, if any, and a deadline so that a test
    // that fails doesn't hang. cancel ends the call as a dropped connection.
    std::pair<ptr<context::Context>, context::CancelFunc> ctx(std::string_view token) {
        auto [c, cancel] = context::WithTimeout(context::Background(), 30s);
        cancels.push_back(cancel);
        if (!token.empty()) {
            std::string v = "Bearer " + std::string(token);
            c = grpc::metadata::AppendToOutgoingContext(c, {"authorization", v});
        }
        return {c, cancel};
    }

    void advance(Clock::duration d) {
        offset += std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
        server->Tick();
    }

    std::string log() {
        std::lock_guard g(logMu);
        std::string out;
        for (const auto& l : logs) out += l + "\n";
        return out;
    }

    // Waits, in real time, until pred holds of the core.
    bool waitFor(const std::function<bool(Scheduler&)>& pred) {
        for (int k = 0; k < 500; ++k) {
            bool ok = false;
            server->WithCore([&](Scheduler& s) { ok = pred(s); });
            if (ok) return true;
            gopp::time::Sleep(10ms);
        }
        return false;
    }
};

// A build client's call.
struct Client {
    ptr<BuildStream> s;
    context::CancelFunc cancel;
    std::uint64_t seq = 0;
    std::uint64_t lastEvent = 0;

    Client(Cluster& c, std::string_view token) {
        auto [ctx, cl] = c.ctx(token);
        cancel = cl;
        auto [stream, err] = pb::NewBuildsClient(c.cc)->Build(ctx);
        EXPECT_FALSE(err) << err;
        s = stream;
    }

    gopp::error send(pb::ClientEvent e) {
        e.Seq = ++seq;
        return s->Send(e);
    }
    gopp::error open(const std::string& build, int priority = 0) {
        pb::ClientEvent e;
        e.Open = make_ptr<pb::OpenBuild>();
        e.Open->BuildId = bytes(build);
        e.Open->Priority = priority;
        e.Open->FingerprintFormatVersion = jolt::ident::FormatVersion;
        e.Open->JoltVersion = "0.1.0";
        auto t = make_ptr<pb::ToolchainRequest>();
        t->Configuration = "linux-amd64-gcc";
        t->Platform = make_ptr<pb::Platform>();
        t->Platform->Os = "linux";
        t->Platform->Arch = "amd64";
        t->Kind = "gcc";
        e.Open->Toolchains = gopp::append(std::move(e.Open->Toolchains), t);
        return send(e);
    }
    gopp::error attach(const std::string& build, std::uint64_t last) {
        pb::ClientEvent e;
        e.Attach = make_ptr<pb::AttachBuild>();
        e.Attach->BuildId = bytes(build);
        e.Attach->LastEventSeq = last;
        return send(e);
    }
    gopp::error submit(std::vector<std::pair<std::uint64_t, std::vector<std::uint64_t>>> jobs) {
        pb::ClientEvent e;
        e.Jobs = make_ptr<pb::SubmitJobs>();
        for (const auto& [id, deps] : jobs) {
            auto j = make_ptr<pb::ClusterJob>();
            j->JobId = id;
            for (auto d : deps) j->Deps = gopp::append(std::move(j->Deps), d);
            j->InputsReady = true;
            auto d = make_ptr<pb::JobDescription>();
            d->Name = "lib/compile-" + std::to_string(id);
            d->Configuration = "linux-amd64-gcc";
            d->Platform = make_ptr<pb::Platform>();
            d->Platform->Os = "linux";
            d->Platform->Arch = "amd64";
            d->Influences = make_ptr<pb::JobInfluences>();
            d->Influences->Kind = "cxx.compile";
            d->Influences->Task = "lib";
            d->Influences->Toolchain = bytes(identity('A'));
            d->Toolchains = gopp::append(std::move(d->Toolchains), bytes(identity('A')));  // DIST-001
            d->Execution = make_ptr<pb::JobExecution>();
            d->Execution->Resources = make_ptr<pb::Resources>();
            d->Execution->Resources->Cpus = 1;
            j->Description = d;
            e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), j);
        }
        return send(e);
    }
    gopp::error finish() {
        pb::ClientEvent e;
        e.Finish = make_ptr<pb::FinishBuild>();
        return send(e);
    }
    std::pair<ptr<pb::BuildEvent>, gopp::error> recv() {
        auto r = s->Recv();
        if (r.first && r.first->Seq) lastEvent = r.first->Seq;
        return r;
    }
    // Receives events until n jobs have finished; the events, in order.
    std::vector<pb::BuildEvent> untilFinished(std::size_t n) {
        std::vector<pb::BuildEvent> out;
        std::size_t done = 0;
        while (done < n) {
            auto [e, err] = recv();
            if (err) {
                ADD_FAILURE() << err;
                break;
            }
            if (e->JobFinished) ++done;
            out.push_back(*e);
        }
        return out;
    }
};

// A worker's call.
struct Worker {
    ptr<WorkStream> s;
    context::CancelFunc cancel;

    Worker(Cluster& c, std::string_view token) {
        auto [ctx, cl] = c.ctx(token);
        cancel = cl;
        auto [stream, err] = pb::NewWorkersClient(c.cc)->Work(ctx);
        EXPECT_FALSE(err) << err;
        s = stream;
    }

    gopp::error registerAs(const std::string& id, std::uint32_t cpus = 8) {
        pb::WorkerEvent e;
        auto& r = e.Register = make_ptr<pb::RegisterWorker>();
        r->WorkerId = id;
        r->JoltVersion = "0.1.0";
        r->Platform = make_ptr<pb::Platform>();
        r->Platform->Os = "linux";
        r->Platform->Arch = "amd64";
        r->LogicalCpus = cpus;
        r->CpuLimit = cpus;
        r->TotalMemory = 32ULL << 30;
        r->FingerprintFormatVersion = jolt::ident::FormatVersion;
        auto t = make_ptr<pb::OfferedToolchain>();
        t->Kind = "gcc";
        t->Version = "13.2.0";
        t->Path = "/usr/bin/g++";
        t->Identity = bytes(identity('A'));
        r->Toolchains = gopp::append(std::move(r->Toolchains), t);
        return s->Send(e);
    }
    // Registers and receives the scheduler's answer.
    void connect(const std::string& id, std::uint32_t cpus = 8) {
        ASSERT_FALSE(registerAs(id, cpus));
        auto [c, err] = s->Recv();
        ASSERT_FALSE(err) << err;
        ASSERT_TRUE(c->Registered);
    }
    // The next n assignments.
    std::vector<pb::Assign> assigned(std::size_t n) {
        std::vector<pb::Assign> out;
        while (out.size() < n) {
            auto [c, err] = s->Recv();
            if (err) {
                ADD_FAILURE() << err;
                break;
            }
            if (c->Assign) out.push_back(*c->Assign);
        }
        return out;
    }
    gopp::error send(pb::WorkerEvent e) { return s->Send(e); }
    // Runs an assigned attempt to success: running, its command succeeded
    // and its artifact uploaded.
    void succeed(const pb::Assign& a) {
        pb::WorkerEvent running;
        running.Running = make_ptr<pb::AttemptRunning>();
        running.Running->Attempt = a.Attempt;
        ASSERT_FALSE(send(running));
        pb::WorkerEvent done;
        done.CommandSucceeded = make_ptr<pb::AttemptCommandSucceeded>();
        done.CommandSucceeded->Attempt = a.Attempt;
        ASSERT_FALSE(send(done));
        pb::WorkerEvent result;
        result.Result = make_ptr<pb::AttemptResult>();
        result.Result->Attempt = a.Attempt;
        result.Result->State = pb::JobState::SUCCEEDED;
        result.Result->Fingerprint = bytes(std::string(32, 'F'));
        ASSERT_FALSE(send(result));
    }
};

codes::Code codeOf(const gopp::error& err) { return grpc::status::Code(err); }
std::string messageOf(const gopp::error& err) { return std::string(grpc::status::Convert(err)->Message().view()); }

// The error that ends a call, after any events still on it.
template <class Stream>
gopp::error endOf(Stream& s) {
    for (;;) {
        auto [m, err] = s->Recv();
        if (err) return err;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// A build from open to finish, with a worker (DIST-001, DIST-004-S01)
// ---------------------------------------------------------------------------

TEST(ServerDIST001, AClientsJobRunsOnAWorkerAndTheClientReceivesItsResult) {
    Cluster c;
    Worker w(c, workerToken);
    w.connect("w1");

    Client cl(c, ciToken);
    ASSERT_FALSE(cl.open(buildId('b')));
    auto [opened, err] = cl.recv();
    ASSERT_FALSE(err) << err;
    ASSERT_TRUE(opened->Opened);
    ASSERT_EQ(opened->Opened->Toolchains.size(), 1u);
    EXPECT_EQ(text(opened->Opened->Toolchains[0]->Identity), identity('A'));  // the worker's (DIST-001)

    ASSERT_FALSE(cl.submit({{1, {}}, {2, {1}}}));
    auto first = w.assigned(1);
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(first[0].Attempt->JobId, 1u);
    EXPECT_EQ(text(first[0].Attempt->BuildId), buildId('b'));
    w.succeed(first[0]);
    auto second = w.assigned(1);  // its dependent, once it has succeeded
    ASSERT_EQ(second.size(), 1u);
    EXPECT_EQ(second[0].Attempt->JobId, 2u);
    w.succeed(second[0]);

    auto events = cl.untilFinished(2);
    std::vector<std::uint64_t> succeeded;
    bool sawRunning = false;
    for (const auto& e : events) {
        if (e.JobState && e.JobState->State == pb::JobState::RUNNING && e.JobState->WorkerId == "w1") sawRunning = true;
        if (e.JobFinished && e.JobFinished->State == pb::JobState::SUCCEEDED) succeeded.push_back(e.JobFinished->JobId);
    }
    EXPECT_TRUE(sawRunning);
    EXPECT_EQ(succeeded, (std::vector<std::uint64_t>{1, 2}));

    // finish ends the build and the call (contracts/scheduler.proto).
    ASSERT_FALSE(cl.finish());
    ASSERT_FALSE(cl.s->CloseSend());
    EXPECT_EQ(endOf(cl.s), gopp::io::EOF_);
    EXPECT_TRUE(c.waitFor([](Scheduler& s) { return !s.HasBuild(buildId('b')); }));
}

TEST(ServerDIST004, S01_AConnectionThatOffersOnlyTLS12IsRefused) {
    Cluster c;
    tls::Config old = clientTLS();
    old.MaxVersion = tls::VersionTLS12;
    auto [conn, err] = tls::Dial("tcp", c.addr, old);
    EXPECT_TRUE(err);
    if (conn) conn->Close();

    tls::Config current = clientTLS();
    auto [conn13, err13] = tls::Dial("tcp", c.addr, current);
    ASSERT_FALSE(err13) << err13;
    EXPECT_EQ(conn13->ConnectionState().Version, tls::VersionTLS13);
    conn13->Close();
}

// ---------------------------------------------------------------------------
// Authentication and roles (SEC-001)
// ---------------------------------------------------------------------------

TEST(ServerSEC001, ACallWithoutATokenIsUnauthenticated) {
    Cluster c;
    Client cl(c, "");
    ASSERT_FALSE(cl.open(buildId('b')));
    EXPECT_EQ(codeOf(endOf(cl.s)), codes::Unauthenticated);
    Worker w(c, "");
    ASSERT_FALSE(w.registerAs("w1"));
    EXPECT_EQ(codeOf(endOf(w.s)), codes::Unauthenticated);
    c.server->WithCore([](Scheduler& s) {
        EXPECT_FALSE(s.HasBuild(buildId('b')));
        EXPECT_FALSE(s.HasWorker("w1"));
    });
}

TEST(ServerSEC001, S02_ARevokedTokenIsRefusedAsUnauthenticatedAndTheLogNamesOnlyItsId) {
    Cluster c;
    Client cl(c, revokedToken);
    ASSERT_FALSE(cl.open(buildId('b')));
    EXPECT_EQ(codeOf(endOf(cl.s)), codes::Unauthenticated);
    Client unknown(c, "jolt_unknownunknownunknownunknownunknownunkno");
    ASSERT_FALSE(unknown.open(buildId('c')));
    EXPECT_EQ(codeOf(endOf(unknown.s)), codes::Unauthenticated);

    std::string log = c.log();
    EXPECT_TRUE(contains(log, "unauthenticated")) << log;
    EXPECT_TRUE(contains(log, "t-7")) << log;
    EXPECT_FALSE(contains(log, revokedToken)) << log;
    EXPECT_FALSE(contains(log, "jolt_unknown")) << log;
}

TEST(ServerSEC001, S06_ACiTokenMayNotRegisterAWorker) {
    Cluster c;
    Worker w(c, ciToken);
    ASSERT_FALSE(w.registerAs("w1"));
    auto err = endOf(w.s);
    EXPECT_EQ(codeOf(err), codes::PermissionDenied);
    EXPECT_TRUE(contains(messageOf(err), "ci")) << err;
    EXPECT_TRUE(contains(c.log(), "permission denied")) << c.log();
    EXPECT_TRUE(contains(c.log(), "t-ci")) << c.log();
}

TEST(ServerSEC001, S06_AWorkerTokenMayNotSubmitABuild) {
    Cluster c;
    Client cl(c, workerToken);
    ASSERT_FALSE(cl.open(buildId('b')));
    auto err = endOf(cl.s);
    EXPECT_EQ(codeOf(err), codes::PermissionDenied);
    EXPECT_TRUE(contains(messageOf(err), "worker")) << err;
}

TEST(ServerSEC001, TheSchedulersTokenStoreDecidesWhoMayCall) {
    // The scheduler checks tokens against a real token store (SEC-001), as
    // jolt token creates and revokes them.
    auto dir = filepath::Join(os::TempDir().str(), ("jolt-scheduler-tokens-" + std::to_string(os::Getpid()))).str();
    os::RemoveAll(dir);
    jolt::sec::TokenStore store(filepath::Join(dir, "tokens").str());
    auto ci = store.Create(jolt::sec::Role::ci);
    auto worker = store.Create(jolt::sec::Role::worker);
    auto dev = store.Create(jolt::sec::Role::developer);
    ASSERT_TRUE(std::holds_alternative<jolt::sec::TokenStore::Created>(ci));
    ASSERT_TRUE(std::holds_alternative<jolt::sec::TokenStore::Created>(worker));
    ASSERT_TRUE(std::holds_alternative<jolt::sec::TokenStore::Created>(dev));
    const auto& ciStored = std::get<jolt::sec::TokenStore::Created>(ci).token;
    const auto& workerStored = std::get<jolt::sec::TokenStore::Created>(worker).token;
    const auto& revoked = std::get<jolt::sec::TokenStore::Created>(dev);
    ASSERT_TRUE(std::holds_alternative<jolt::sec::TokenInfo>(store.Revoke(revoked.info.id)));

    {
        Cluster c({}, false, TokenStoreAuthentication(std::make_shared<jolt::sec::Verifier>(filepath::Join(dir, "tokens").str())));
        Worker w(c, workerStored);
        w.connect("w1");
        EXPECT_TRUE(c.waitFor([](Scheduler& s) { return s.HasWorker("w1"); }));

        Client cl(c, ciStored);
        ASSERT_FALSE(cl.open(buildId('b')));
        auto [opened, err] = cl.recv();
        ASSERT_FALSE(err) << err;
        EXPECT_TRUE(opened->Opened);

        Client rv(c, revoked.token);
        ASSERT_FALSE(rv.open(buildId('c')));
        EXPECT_EQ(codeOf(endOf(rv.s)), codes::Unauthenticated);

        Worker bad(c, ciStored);
        ASSERT_FALSE(bad.registerAs("w2"));
        EXPECT_EQ(codeOf(endOf(bad.s)), codes::PermissionDenied);

        std::string log = c.log();
        EXPECT_TRUE(contains(log, revoked.info.id)) << log;
        EXPECT_FALSE(contains(log, revoked.token)) << log;
        EXPECT_FALSE(contains(log, ciStored)) << log;
    }
    os::RemoveAll(dir);
}

TEST(ServerSEC001, S06_AWorkerTokenRegistersAWorker) {
    Cluster c;
    Worker w(c, workerToken);
    w.connect("w1");
    EXPECT_TRUE(c.waitFor([](Scheduler& s) { return s.HasWorker("w1"); }));
}

TEST(ServerDIST001, S10_ADeveloperCantRaiseThePriorityOfABuild) {
    Cluster c;
    Client cl(c, devToken);
    ASSERT_FALSE(cl.open(buildId('b'), 5));
    auto err = endOf(cl.s);
    EXPECT_EQ(codeOf(err), codes::PermissionDenied);
    EXPECT_TRUE(contains(messageOf(err), "5")) << err;
    EXPECT_TRUE(contains(messageOf(err), "at most 0")) << err;
}

// ---------------------------------------------------------------------------
// DIST-004 over the network
// ---------------------------------------------------------------------------

TEST(ServerDIST004, S07_AClientThatReconnectsWithinTheRetentionGetsWhatItMissed) {
    Cluster c;
    Worker w(c, workerToken);
    w.connect("w1");
    const std::string b = buildId('b');
    {
        Client first(c, ciToken);
        ASSERT_FALSE(first.open(b));
        ASSERT_FALSE(first.recv().second);  // opened
        ASSERT_FALSE(first.submit({{1, {}}, {2, {}}, {3, {}}}));
        auto as = w.assigned(3);
        ASSERT_EQ(as.size(), 3u);
        first.cancel();  // the client's connection drops
        for (const auto& a : as) w.succeed(a);
        ASSERT_TRUE(c.waitFor([&](Scheduler& s) {
            for (std::uint64_t j : {1, 2, 3}) {
                if (s.StateOf(b, j) != pb::JobState::SUCCEEDED) return false;
            }
            return true;
        }));
    }
    c.advance(30s);

    Client again(c, ciToken);
    ASSERT_FALSE(again.attach(b, 1));
    auto [attached, err] = again.recv();
    ASSERT_FALSE(err) << err;
    ASSERT_TRUE(attached->Attached);
    // The client's seq goes on from what the scheduler received.
    EXPECT_EQ(attached->Attached->LastClientSeq, 2u);
    again.seq = attached->Attached->LastClientSeq;
    std::set<std::uint64_t> finished;
    for (const auto& e : again.untilFinished(3)) {
        if (e.JobFinished) finished.insert(e.JobFinished->JobId);
    }
    EXPECT_EQ(finished, (std::set<std::uint64_t>{1, 2, 3}));

    // The build continues.
    ASSERT_FALSE(again.submit({{4, {1}}}));
    auto more = w.assigned(1);
    ASSERT_EQ(more.size(), 1u);
    EXPECT_EQ(more[0].Attempt->JobId, 4u);
}

TEST(ServerDIST004, S20_AClientThatDropsDuringAReplayMissesNothingWhenItAttachesAgain) {
    Cluster c;
    Worker w(c, workerToken);
    w.connect("w1");
    const std::string b = buildId('b');
    std::uint64_t last = 0;
    {
        Client first(c, ciToken);
        ASSERT_FALSE(first.open(b));
        ASSERT_FALSE(first.recv().second);
        last = first.lastEvent;
        ASSERT_FALSE(first.submit({{1, {}}, {2, {}}, {3, {}}}));
        auto as = w.assigned(3);
        first.cancel();
        for (const auto& a : as) w.succeed(a);
        ASSERT_TRUE(c.waitFor([&](Scheduler& s) { return s.StateOf(b, 3) == pb::JobState::SUCCEEDED; }));
    }
    {
        // Drops again after 3 events of the replay.
        Client second(c, ciToken);
        ASSERT_FALSE(second.attach(b, last));
        ASSERT_TRUE(second.recv().first->Attached);
        for (int k = 0; k < 3; ++k) {
            auto [e, err] = second.recv();
            ASSERT_FALSE(err) << err;
            EXPECT_EQ(e->Seq, last + 1);
            last = e->Seq;
        }
        second.cancel();
    }
    Client third(c, ciToken);
    ASSERT_FALSE(third.attach(b, last));
    ASSERT_TRUE(third.recv().first->Attached);
    std::size_t finished = 0;
    std::uint64_t expect = last + 1;
    while (finished < 3) {
        auto [e, err] = third.recv();
        ASSERT_FALSE(err) << err;
        EXPECT_EQ(e->Seq, expect++);  // each once and in order
        if (e->JobFinished) ++finished;
    }
}

TEST(ServerDIST004, S08_ABuildWhoseClientStaysAwayLongerThanTheRetentionIsStopped) {
    SchedulerConfig cfg;
    cfg.worker_timeout = 24h;  // the worker stays while the clock jumps
    Cluster c(cfg);
    Worker w(c, workerToken);
    w.connect("w1", 2);
    const std::string b = buildId('b');
    {
        Client cl(c, ciToken);
        ASSERT_FALSE(cl.open(b));
        ASSERT_FALSE(cl.recv().second);
        std::vector<std::pair<std::uint64_t, std::vector<std::uint64_t>>> jobs;
        for (std::uint64_t j = 1; j <= 12; ++j) jobs.push_back({j, {}});
        ASSERT_FALSE(cl.submit(jobs));
        auto running = w.assigned(2);
        ASSERT_EQ(running.size(), 2u);
        for (const auto& a : running) {
            pb::WorkerEvent e;
            e.Running = make_ptr<pb::AttemptRunning>();
            e.Running->Attempt = a.Attempt;
            ASSERT_FALSE(w.send(e));
        }
        ASSERT_TRUE(c.waitFor([&](Scheduler& s) {
            return s.StateOf(b, running[0].Attempt->JobId) == pb::JobState::RUNNING &&
                   s.StateOf(b, running[1].Attempt->JobId) == pb::JobState::RUNNING;
        }));
        cl.cancel();
    }
    // Once the server has seen the call end, 180 s without an attach drop it.
    bool dropped = false;
    for (int k = 0; k < 200 && !dropped; ++k) {
        c.advance(180s);
        c.server->WithCore([&](Scheduler& s) { dropped = !s.HasBuild(b); });
        if (!dropped) gopp::time::Sleep(10ms);
    }
    ASSERT_TRUE(dropped);
    EXPECT_TRUE(contains(c.log(), "dropped after its retention: 0 succeeded, 0 failed, 10 cancelled, 2 still running")) << c.log();

    Client late(c, ciToken);
    ASSERT_FALSE(late.attach(b, 0));
    EXPECT_EQ(codeOf(endOf(late.s)), codes::NotFound);
}

TEST(ServerDIST004, S12_OnlyTheTokenThatOpenedABuildMayAttachToIt) {
    Cluster c;
    const std::string b = buildId('b');
    {
        Client cl(c, ciToken);
        ASSERT_FALSE(cl.open(b));
        ASSERT_FALSE(cl.recv().second);
        cl.cancel();
    }
    Client other(c, devToken);
    ASSERT_FALSE(other.attach(b, 0));
    auto err = endOf(other.s);
    EXPECT_EQ(codeOf(err), codes::PermissionDenied);
    EXPECT_TRUE(contains(messageOf(err), "opened by another token")) << err;

    Client own(c, ciToken);
    ASSERT_FALSE(own.attach(b, 0));
    auto [e, rerr] = own.recv();
    ASSERT_FALSE(rerr) << rerr;
    EXPECT_TRUE(e->Attached);
}

TEST(ServerDIST004, S18_AJobThatDependsOnAJobNotSubmittedInTheBuildIsRefused) {
    Cluster c;
    Client cl(c, ciToken);
    ASSERT_FALSE(cl.open(buildId('b')));
    ASSERT_FALSE(cl.recv().second);
    ASSERT_FALSE(cl.submit({{7, {3}}}));
    auto err = endOf(cl.s);
    EXPECT_EQ(codeOf(err), codes::InvalidArgument);
    EXPECT_TRUE(contains(messageOf(err), "7")) << err;
    EXPECT_TRUE(contains(messageOf(err), "3")) << err;
}

TEST(ServerDIST004, S19_ABuildIdThatIsntSixteenBytesIsRefused) {
    Cluster c;
    Client cl(c, ciToken);
    ASSERT_FALSE(cl.open(std::string(8, 'x')));
    auto err = endOf(cl.s);
    EXPECT_EQ(codeOf(err), codes::InvalidArgument);
    EXPECT_TRUE(contains(messageOf(err), "a build id is 16 bytes")) << err;

    Client attach(c, ciToken);
    ASSERT_FALSE(attach.attach(std::string(8, 'x'), 0));
    EXPECT_EQ(codeOf(endOf(attach.s)), codes::NotFound);
}

TEST(ServerDIST004, S05_AnAttachAfterARestartIsNotFoundAndTheClientOpensTheBuildAgain) {
    const std::string b = buildId('b');
    {
        Cluster before;
        Client cl(before, ciToken);
        ASSERT_FALSE(cl.open(b));
        ASSERT_FALSE(cl.recv().second);
    }
    Cluster after;  // a new scheduler knows nothing of the build
    Client cl(after, ciToken);
    ASSERT_FALSE(cl.attach(b, 1));
    EXPECT_EQ(codeOf(endOf(cl.s)), codes::NotFound);
    Client again(after, ciToken);
    ASSERT_FALSE(again.open(b));
    auto [e, err] = again.recv();
    ASSERT_FALSE(err) << err;
    EXPECT_TRUE(e->Opened);
}

TEST(ServerDIST004, S06_AWorkerRegistersAgainAfterARestartAndItsLateResultIsIgnored) {
    Cluster after;
    Worker w(after, workerToken);
    w.connect("w1");
    // A result for an attempt of a build this scheduler doesn't know.
    pb::WorkerEvent result;
    result.Result = make_ptr<pb::AttemptResult>();
    result.Result->Attempt = make_ptr<pb::AttemptId>();
    result.Result->Attempt->BuildId = bytes(buildId('b'));
    result.Result->Attempt->JobId = 1;
    result.Result->Attempt->Attempt = 1;
    result.Result->State = pb::JobState::SUCCEEDED;
    ASSERT_FALSE(w.send(result));
    // The call goes on: a client's job still reaches the worker.
    Client cl(after, ciToken);
    ASSERT_FALSE(cl.open(buildId('c')));
    ASSERT_FALSE(cl.recv().second);
    ASSERT_FALSE(cl.submit({{1, {}}}));
    auto as = w.assigned(1);
    ASSERT_EQ(as.size(), 1u);
    EXPECT_EQ(text(as[0].Attempt->BuildId), buildId('c'));
}

TEST(ServerDIST004, S09_StoppingTheSchedulerEndsEveryStreamAsUnavailable) {
    Cluster c;
    Worker w(c, workerToken);
    w.connect("w1");
    Client cl(c, ciToken);
    ASSERT_FALSE(cl.open(buildId('b')));
    ASSERT_FALSE(cl.recv().second);

    c.server->Stop();
    EXPECT_EQ(codeOf(endOf(cl.s)), codes::Unavailable);
    EXPECT_EQ(codeOf(endOf(w.s)), codes::Unavailable);
}

TEST(ServerDIST004, S10_TheLogNamesTheWorkerAndTheBuildButNeverAToken) {
    Cluster c;
    Worker w(c, workerToken);
    w.connect("w1");
    Client cl(c, ciToken);
    ASSERT_FALSE(cl.open(buildId('b'), 4));
    ASSERT_FALSE(cl.recv().second);
    Client revoked(c, revokedToken);
    ASSERT_FALSE(revoked.open(buildId('c')));
    EXPECT_EQ(codeOf(endOf(revoked.s)), codes::Unauthenticated);

    std::string log = c.log();
    EXPECT_TRUE(contains(log, "worker w1 registered")) << log;
    EXPECT_TRUE(contains(log, "linux/amd64")) << log;
    EXPECT_TRUE(contains(log, "8 CPUs")) << log;
    EXPECT_TRUE(contains(log, "gcc 13.2.0")) << log;
    EXPECT_TRUE(contains(log, "build 62626262626262626262626262626262 opened by token t-ci (ci), priority 4")) << log;
    EXPECT_TRUE(contains(log, "t-7")) << log;
    for (auto t : {ciToken, devToken, workerToken, revokedToken}) EXPECT_FALSE(contains(log, t)) << log;
}

TEST(ServerDIST004, S14_WithVerboseTheLogHasALinePerJobStateChange) {
    Cluster c({}, true);
    Worker w(c, workerToken);
    w.connect("w1");
    Client cl(c, ciToken);
    ASSERT_FALSE(cl.open(buildId('b')));
    ASSERT_FALSE(cl.recv().second);
    ASSERT_FALSE(cl.submit({{1, {}}}));
    auto as = w.assigned(1);
    ASSERT_EQ(as.size(), 1u);
    w.succeed(as[0]);
    cl.untilFinished(1);
    std::string log = c.log();
    for (auto state : {"staging", "running", "succeeded"}) {
        bool found = false;
        std::size_t start = 0;
        while (start < log.size()) {
            std::size_t end = log.find('\n', start);
            std::string_view l(log.data() + start, end - start);
            if (contains(l, "lib/compile-1") && contains(l, state) && contains(l, "w1")) found = true;
            start = end + 1;
        }
        EXPECT_TRUE(found) << state << "\n" << log;
    }
}

TEST(ServerDIST004, AMessageLargerThan16MiBIsResourceExhausted) {
    Cluster c;
    Client cl(c, ciToken);
    ASSERT_FALSE(cl.open(buildId('b')));
    ASSERT_FALSE(cl.recv().second);
    pb::ClientEvent e;
    e.Jobs = make_ptr<pb::SubmitJobs>();
    auto j = make_ptr<pb::ClusterJob>();
    j->JobId = 1;
    j->Description = make_ptr<pb::JobDescription>();
    j->Description->Name = std::string(MaxMessageSize + 1, 'x');
    e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), j);
    cl.send(e);
    EXPECT_EQ(codeOf(endOf(cl.s)), codes::ResourceExhausted);
}

// ---------------------------------------------------------------------------
// Workers' connections (DIST-002)
// ---------------------------------------------------------------------------

TEST(ServerDIST002, S13_ADisconnectedWorkerGetsNoNewJobsBeforeItIsLost) {
    Cluster c;
    Worker w1(c, workerToken);
    w1.connect("w1", 1);
    const std::string b = buildId('b');
    Client cl(c, ciToken);
    ASSERT_FALSE(cl.open(b));
    ASSERT_FALSE(cl.recv().second);
    ASSERT_FALSE(cl.submit({{1, {}}}));
    auto as = w1.assigned(1);
    ASSERT_EQ(as.size(), 1u);
    w1.cancel();  // w1 loses its connection
    c.advance(20s);
    ASSERT_FALSE(cl.submit({{2, {}}}));
    gopp::time::Sleep(100ms);
    c.server->WithCore([&](Scheduler& s) {
        EXPECT_EQ(s.StateOf(b, 2), pb::JobState::READY);  // not assigned to w1
        auto a = s.AttemptOf(b, 1);
        ASSERT_TRUE(a);
        EXPECT_EQ(a->first, "w1");  // still w1's
    });

    // Lost after 60 s without a message: its job returns to ready, and goes
    // to a worker that registers.
    c.advance(41s);
    EXPECT_TRUE(c.waitFor([&](Scheduler& s) { return !s.HasWorker("w1"); }));
    Worker w2(c, workerToken);
    w2.connect("w2", 2);
    auto again = w2.assigned(2);
    ASSERT_EQ(again.size(), 2u);
}

// ---------------------------------------------------------------------------
// jolt scheduler and jolt scheduler check (DIST-004)
// ---------------------------------------------------------------------------

namespace {

struct Files {
    std::string dir = filepath::Join(os::TempDir().str(), ("jolt-sched-" + std::to_string(os::Getpid()) + "-" +
                                                                          std::to_string(jolt::util::SteadyClock::now().time_since_epoch().count()))).str();
    std::string cert, key;
    Files() {
        os::MkdirAll(dir, 0777);
        cert = filepath::Join(dir, "sched.pem").str();
        key = filepath::Join(dir, "sched.key").str();
        writeFile(cert, testcert::localhostCert);
        writeFile(key, testcert::localhostKey);
    }
    ~Files() { os::RemoveAll(dir); }
};

// A port nothing listens on.
std::string freeAddress() {
    auto [ln, err] = gopp::net::Listen("tcp", "127.0.0.1:0");
    EXPECT_FALSE(err);
    std::string a(ln->Addr()->String().view());
    ln->Close();
    return a;
}

}  // namespace

TEST(ServerDIST004, S01_TheSchedulerLogsThatItIsReadyAndStopsWithCode0) {
    Files f;
    ServeSettings s;
    s.listen = freeAddress();
    s.cert = f.cert;
    s.key = f.key;
    s.version = "0.1.0";
    s.authenticate = testTokens;
    gopp::bytes::Buffer log;
    auto stop = gopp::make_chan<bool>();
    auto ready = gopp::make_chan<std::string>(1);
    auto code = gopp::make_chan<int>(1);
    gopp::go([&, stop, ready, code] { code.send(RunScheduler(s, log, stop, [ready](const std::string& a) { ready.send(a); })); });
    EXPECT_EQ(ready.recv(), s.listen);

    // A client with the ci token can open a build.
    auto [cc, err] = grpc::NewClient(s.listen, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(clientTLS()))});
    ASSERT_FALSE(err);
    auto ctx = grpc::metadata::AppendToOutgoingContext(context::Background(), {"authorization", "Bearer " + std::string(ciToken)});
    auto [stream, serr] = pb::NewBuildsClient(cc)->Build(ctx);
    ASSERT_FALSE(serr);
    pb::ClientEvent open;
    open.Seq = 1;
    open.Open = make_ptr<pb::OpenBuild>();
    open.Open->BuildId = bytes(buildId('b'));
    open.Open->FingerprintFormatVersion = jolt::ident::FormatVersion;
    ASSERT_FALSE(stream->Send(open));
    auto [e, rerr] = stream->Recv();
    ASSERT_FALSE(rerr) << rerr;
    EXPECT_TRUE(e->Opened);

    // SIGTERM, as the command relays it: every stream ends as unavailable,
    // and it exits with code 0 (S09).
    stop.close();
    EXPECT_EQ(code.recv(), 0);
    EXPECT_EQ(codeOf(endOf(stream)), codes::Unavailable);
    cc->Close();

    std::string out(log.String().view());
    EXPECT_TRUE(contains(out, "Jolt 0.1.0 scheduler listening on " + s.listen + ": ready")) << out;
    EXPECT_TRUE(contains(out, "stopping")) << out;
    // Each line starts with the UTC time.
    EXPECT_TRUE(out.size() > 24 && out[4] == '-' && out[10] == 'T' && out[23] == 'Z') << out;
    EXPECT_FALSE(contains(out, ciToken)) << out;
}

TEST(ServerDIST004, S04_AListenAddressInUseStopsTheScheduler) {
    Files f;
    auto [ln, lerr] = gopp::net::Listen("tcp", "127.0.0.1:0");
    ASSERT_FALSE(lerr);
    ServeSettings s;
    s.listen = std::string(ln->Addr()->String().view());
    s.cert = f.cert;
    s.key = f.key;
    gopp::bytes::Buffer log;
    EXPECT_NE(RunScheduler(s, log, gopp::make_chan<bool>()), 0);
    std::string out(log.String().view());
    EXPECT_TRUE(contains(out, s.listen)) << out;
    EXPECT_TRUE(contains(out, "address already in use")) << out;
    ln->Close();
}

TEST(ServerSEC001, S05_ASchedulerWithoutACertificateOrKeyRefusesToStart) {
    Files f;
    ServeSettings s;
    s.listen = freeAddress();
    s.key = f.key;
    gopp::bytes::Buffer log;
    EXPECT_NE(RunScheduler(s, log, gopp::make_chan<bool>()), 0);
    EXPECT_TRUE(contains(log.String().view(), "certificate")) << log.String();

    s.cert = f.cert;
    s.key.clear();
    gopp::bytes::Buffer log2;
    EXPECT_NE(RunScheduler(s, log2, gopp::make_chan<bool>()), 0);
    EXPECT_TRUE(contains(log2.String().view(), "private key")) << log2.String();
}

TEST(ServerDIST004, S15_SchedulerCheckSucceedsAgainstAReadySchedulerWithoutAToken) {
    Cluster c;
    Files f;  // the certificate the scheduler presents
    std::size_t before = c.log().size();
    gopp::bytes::Buffer err;
    EXPECT_EQ(CheckScheduler(c.addr, f.cert, err), 0) << err.String();
    gopp::time::Sleep(50ms);
    EXPECT_EQ(c.log().size(), before) << c.log();  // no request from it
}

TEST(ServerDIST004, S16_SchedulerCheckFailsWhenNoSchedulerAnswers) {
    Files f;
    std::string addr = freeAddress();
    gopp::bytes::Buffer err;
    EXPECT_EQ(CheckScheduler(addr, f.cert, err), 1);
    std::string out(err.String().view());
    EXPECT_TRUE(contains(out, addr)) << out;
    EXPECT_TRUE(contains(out, "refused")) << out;
}

TEST(ServerDIST004, SchedulerCheckFailsUnlessTheSchedulerPresentsTheFilesLeafCertificate) {
    Cluster c;
    Files f;
    // A certificate the scheduler doesn't present, though the system's roots
    // or a CA would verify neither: only the leaf counts.
    writeFile(filepath::Join(f.dir, "other.pem").str(), certs::Leaf1);
    gopp::bytes::Buffer err;
    EXPECT_EQ(CheckScheduler(c.addr, filepath::Join(f.dir, "other.pem").str(), err), 1);
    std::string out(err.String().view());
    EXPECT_TRUE(contains(out, c.addr)) << out;
    EXPECT_TRUE(contains(out, "isn't the one in")) << out;
    // A file without a certificate.
    gopp::bytes::Buffer err2;
    EXPECT_EQ(CheckScheduler(c.addr, f.key, err2), 1);
    EXPECT_TRUE(contains(err2.String().view(), "no PEM certificate")) << err2.String();
}

// The status codes of calls the scheduler ends (DIST-004).
TEST(ServerDIST004, ABuildCallThatAnotherCallOfItsTokenAttachedToEndsAsFailedPrecondition) {
    Cluster c;
    const std::string b = buildId('b');
    Client first(c, ciToken);
    ASSERT_FALSE(first.open(b));
    ASSERT_FALSE(first.recv().second);
    Client second(c, ciToken);
    ASSERT_FALSE(second.attach(b, 0));
    auto [e, rerr] = second.recv();
    ASSERT_FALSE(rerr) << rerr;
    EXPECT_TRUE(e->Attached);
    EXPECT_EQ(codeOf(endOf(first.s)), codes::FailedPrecondition);
}

TEST(ServerDIST004, AWorkerCallWhoseWorkerRegisteredAgainEndsAsFailedPrecondition) {
    Cluster c;
    Worker first(c, workerToken);
    first.connect("w1");
    Worker second(c, workerToken);
    second.connect("w1");
    EXPECT_EQ(codeOf(endOf(first.s)), codes::FailedPrecondition);
}

TEST(ServerDIST004, AWorkerCallWhoseWorkerWasLostEndsAsUnavailable) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    SchedulerConfig cfg;
    cfg.worker_timeout = 60s;
    Cluster c(cfg);
    Worker w(c, workerToken);
    w.connect("w1");
    c.advance(61s);
    EXPECT_EQ(codeOf(endOf(w.s)), codes::Unavailable);
}

// ---------------------------------------------------------------------------
// scheduler.conf, jolt scheduler and jolt scheduler check (DIST-004)
// ---------------------------------------------------------------------------

namespace {

void writeText(const std::string& p, std::string_view text) {
    std::string tmp = p;
    tmp += ".tmp";
    writeFile(tmp, text);
    os::Rename(tmp, p);
}

// Lines of a log written by fibers.
struct LogLines final : gopp::io::Writer {
    gopp::sync::Mutex mu;
    std::string text;
    std::pair<gopp::isize, gopp::error> Write(std::span<const gopp::byte> p) override {
        std::lock_guard g(mu);
        text.append(reinterpret_cast<const char*>(p.data()), p.size());
        return {static_cast<gopp::isize>(p.size()), nullptr};
    }
    std::string all() {
        std::lock_guard g(mu);
        return text;
    }
    bool waitFor(std::string_view part) {
        for (int k = 0; k < 500; ++k) {
            if (contains(all(), part)) return true;
            gopp::time::Sleep(10ms);
        }
        return false;
    }
};

// jolt scheduler, run until stop() as on SIGTERM.
struct RunningScheduler {
    jolt::cli::SchedulerOptions o;
    LogLines log;
    gopp::chan<int> done = gopp::make_chan<int>(1);
    gopp::chan<std::string> ready = gopp::make_chan<std::string>(1);
    std::string addr;
    bool running = false;

    explicit RunningScheduler(jolt::cli::SchedulerOptions opts) : o(std::move(opts)) {
        o.signals = gopp::make_chan<gopp::os::Signal>(2);
        auto r = ready;
        o.on_ready = [r](const std::string& a) { r.send(a); };
        auto d = done;
        gopp::go([this, d] { d.send(jolt::cli::Scheduler(o, log)); });
        gopp::select(gopp::recv(ready, [&](std::string a) {
                         addr = std::move(a);
                         running = true;
                     }),
                     gopp::recv(done, [&](int code) { ADD_FAILURE() << "jolt scheduler exited with " << code << ":\n" << log.all(); }));
    }
    int stop() {
        if (!running) return -1;
        running = false;
        o.signals->send(gopp::os::Interrupt);
        return done.recv();
    }
    ~RunningScheduler() { stop(); }
};

std::string tokenFor(const std::string& store, jolt::sec::Role role) {
    return std::get<jolt::sec::TokenStore::Created>(jolt::sec::TokenStore(store).Create(role)).token;
}

// Opens a build with token; the status code.
codes::Code openBuild(const std::string& addr, std::string_view token, std::string_view ca) {
    tls::Config cfg;
    cfg.RootCAs = gopp::x509::NewCertPool();
    cfg.RootCAs->AppendCertsFromPEM(ca);
    auto [cc, err] = grpc::NewClient(addr, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(cfg))});
    if (err) return codes::Unknown;
    auto [ctx, cancel] = context::WithTimeout(context::Background(), 30s);
    ctx = grpc::metadata::AppendToOutgoingContext(ctx, {"authorization", "Bearer " + std::string(token)});
    auto [stream, serr] = pb::NewBuildsClient(cc)->Build(ctx);
    codes::Code code = codes::Unknown;
    if (!serr) {
        pb::ClientEvent open;
        open.Seq = 1;
        open.Open = make_ptr<pb::OpenBuild>();
        static std::atomic<char> next{'a'};
        open.Open->BuildId = bytes(buildId(next++));  // a new build each time
        open.Open->FingerprintFormatVersion = jolt::ident::FormatVersion;
        stream->Send(open);
        auto [e, rerr] = stream->Recv();
        code = rerr ? codeOf(rerr) : (e->Opened ? codes::OK : codes::Unknown);
    }
    cancel();
    cc->Close();
    return code;
}

}  // namespace

TEST(ServerDIST004, TheConfigurationFileHoldsEverySettingInDSLSyntax) {
    Files f;
    writeText(filepath::Join(f.dir, "scheduler.conf").str(), "scheduler {\n"
                                                             "  listen = \":9443\"\n"
                                                             "  certificate = \"tls/sched.pem\"\n"
                                                             "  key = \"/etc/jolt/tls/sched.key\"\n"
                                                             "  token_store = \"tokens\"\n"
                                                             "  retention = 5 min\n"
                                                             "  worker_timeout = 90 s\n"
                                                             "  no_worker_wait = 1 h\n"
                                                             "  max_returns = 0\n"
                                                             "  heartbeat = 15 s\n"
                                                             "}\n");
    auto r = LoadSchedulerConfig(filepath::Join(f.dir, "scheduler.conf").str());
    ASSERT_TRUE(std::holds_alternative<SchedulerFileConfig>(r)) << std::get<std::string>(r);
    const auto& c = std::get<SchedulerFileConfig>(r);
    EXPECT_EQ(c.listen, ":9443");
    EXPECT_EQ(*c.certificate, filepath::Join(f.dir, "tls/sched.pem").str());  // relative to the file's directory
    EXPECT_EQ(*c.key, "/etc/jolt/tls/sched.key");
    EXPECT_EQ(c.token_store, filepath::Join(f.dir, "tokens").str());
    EXPECT_EQ(c.cluster.retention, 300s);
    EXPECT_EQ(c.cluster.worker_timeout, 90s);
    EXPECT_EQ(c.cluster.no_worker_wait, 3600s);
    EXPECT_EQ(c.cluster.max_returns, 0);
    EXPECT_EQ(c.cluster.heartbeat_interval, 15s);

    // The defaults.
    writeText(filepath::Join(f.dir, "minimal.conf").str(), "scheduler {\n  certificate = \"a.pem\"\n  key = \"a.key\"\n}\n");
    auto m = LoadSchedulerConfig(filepath::Join(f.dir, "minimal.conf").str());
    ASSERT_TRUE(std::holds_alternative<SchedulerFileConfig>(m)) << std::get<std::string>(m);
    const auto& d = std::get<SchedulerFileConfig>(m);
    EXPECT_EQ(d.listen, ":9091");
    EXPECT_EQ(d.token_store, "/var/lib/jolt/scheduler/token-store");
    EXPECT_EQ(d.cluster.retention, 180s);
    EXPECT_EQ(d.cluster.worker_timeout, 60s);
    EXPECT_EQ(d.cluster.no_worker_wait, 60s);
    EXPECT_EQ(d.cluster.max_returns, 3);
    EXPECT_EQ(d.cluster.heartbeat_interval, 10s);

    // A value of the wrong type names the file and the setting's line.
    writeText(filepath::Join(f.dir, "wrong.conf").str(), "scheduler {\n  certificate = \"a.pem\"\n  retention = \"long\"\n}\n");
    auto w = LoadSchedulerConfig(filepath::Join(f.dir, "wrong.conf").str());
    ASSERT_TRUE(std::holds_alternative<std::string>(w));
    EXPECT_TRUE(contains(std::get<std::string>(w), filepath::Join(f.dir, "wrong.conf").str() + ":3:")) << std::get<std::string>(w);
    writeText(filepath::Join(f.dir, "wrong2.conf").str(), "scheduler {\n  max_returns = 2 s\n}\n");
    auto w2 = LoadSchedulerConfig(filepath::Join(f.dir, "wrong2.conf").str());
    ASSERT_TRUE(std::holds_alternative<std::string>(w2));
    EXPECT_TRUE(contains(std::get<std::string>(w2), filepath::Join(f.dir, "wrong2.conf").str() + ":2:")) << std::get<std::string>(w2);
    // A file that isn't one scheduler block.
    writeText(filepath::Join(f.dir, "cache.conf").str(), "cache {\n  listen = \":9090\"\n}\n");
    auto other = LoadSchedulerConfig(filepath::Join(f.dir, "cache.conf").str());
    ASSERT_TRUE(std::holds_alternative<std::string>(other));
    EXPECT_TRUE(contains(std::get<std::string>(other), "scheduler { ... }")) << std::get<std::string>(other);

    // Durations on the command line, as in recipes.
    EXPECT_EQ(ParseDuration("180 s"), std::optional(std::chrono::seconds(180)));
    EXPECT_EQ(ParseDuration("3min"), std::optional(std::chrono::seconds(180)));
    EXPECT_EQ(ParseDuration("1 h"), std::optional(std::chrono::seconds(3600)));
    EXPECT_FALSE(ParseDuration("180"));
    EXPECT_FALSE(ParseDuration("0 s"));
    EXPECT_FALSE(ParseDuration("2 m"));
}

#if defined(__APPLE__)
TEST(ServerDIST004, TheSchedulerRunsOnlyOnLinux) {
    jolt::cli::SchedulerOptions o;
    o.on_ready = [](const std::string&) { ADD_FAILURE() << "it listened"; };
    gopp::bytes::Buffer err;
    EXPECT_EQ(jolt::cli::Scheduler(o, err), 2);
    EXPECT_TRUE(contains(err.String().view(), "the scheduler runs only on Linux")) << err.String();
}
#endif

TEST(ServerDIST004, S02_AnUnknownSettingStopsTheScheduler) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    Files f;
    writeText(filepath::Join(f.dir, "scheduler.conf").str(),
              "scheduler {\n  listen_adress = \":9091\"\n  certificate = \"sched.pem\"\n  key = \"sched.key\"\n}\n");
    jolt::cli::SchedulerOptions o;
    o.config = filepath::Join(f.dir, "scheduler.conf").str();
    o.on_ready = [](const std::string&) { ADD_FAILURE() << "it listened"; };
    gopp::bytes::Buffer err;
    EXPECT_NE(jolt::cli::Scheduler(o, err), 0);
    std::string out(err.String().view());
    EXPECT_TRUE(contains(out, filepath::Join(f.dir, "scheduler.conf").str())) << out;
    EXPECT_TRUE(contains(out, "listen_adress")) << out;

    // A missing file names it.
    o.config = filepath::Join(f.dir, "missing.conf").str();
    gopp::bytes::Buffer err2;
    EXPECT_NE(jolt::cli::Scheduler(o, err2), 0);
    EXPECT_TRUE(contains(err2.String().view(), filepath::Join(f.dir, "missing.conf").str())) << err2.String();
}

TEST(ServerDIST004, S03_CommandLineOptionsOverrideTheFile) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    Files f;
    std::string addr = freeAddress();
    writeText(filepath::Join(f.dir, "scheduler.conf").str(), "scheduler {\n  listen = \":9091\"\n  certificate = \"sched.pem\"\n  key = \"sched.key\"\n"
                                                             "  token_store = \"tokens\"\n  worker_timeout = 60 s\n}\n");
    std::string ci = tokenFor(filepath::Join(f.dir, "tokens").str(), jolt::sec::Role::ci);
    jolt::cli::SchedulerOptions o;
    o.config = filepath::Join(f.dir, "scheduler.conf").str();
    o.listen = addr;
    o.worker_timeout = "90 s";
    RunningScheduler s(o);
    ASSERT_TRUE(s.running);
    EXPECT_EQ(s.addr, addr);
    EXPECT_TRUE(contains(s.log.all(), "listening on " + addr + ": ready")) << s.log.all();
    EXPECT_FALSE(contains(s.log.all(), ":9091")) << s.log.all();
    // It serves with the file's token store (SEC-001).
    EXPECT_EQ(openBuild(addr, ci, testcert::localhostCert), codes::OK);
    EXPECT_EQ(s.stop(), 0);
    EXPECT_FALSE(contains(s.log.all(), ci)) << s.log.all();

    // An option whose value isn't of its type stops it.
    jolt::cli::SchedulerOptions bad;
    bad.config = filepath::Join(f.dir, "scheduler.conf").str();
    bad.retention = "long";
    gopp::bytes::Buffer err;
    EXPECT_NE(jolt::cli::Scheduler(bad, err), 0);
    EXPECT_TRUE(contains(err.String().view(), "--retention")) << err.String();
}

TEST(ServerSEC001, S05_ASchedulerConfigurationWithoutACertificateStopsIt) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    Files f;
    writeText(filepath::Join(f.dir, "scheduler.conf").str(), "scheduler {\n  listen = \"127.0.0.1:0\"\n}\n");
    jolt::cli::SchedulerOptions o;
    o.config = filepath::Join(f.dir, "scheduler.conf").str();
    o.on_ready = [](const std::string&) { ADD_FAILURE() << "it listened"; };
    gopp::bytes::Buffer err;
    EXPECT_NE(jolt::cli::Scheduler(o, err), 0);
    EXPECT_TRUE(contains(err.String().view(), "certificate and key are missing")) << err.String();
    EXPECT_TRUE(contains(err.String().view(), filepath::Join(f.dir, "scheduler.conf").str())) << err.String();
}

TEST(ServerDIST004, S15_JoltSchedulerCheckUsesTheConfigurationFile) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    Files f;
    std::string addr = freeAddress();
    writeText(filepath::Join(f.dir, "scheduler.conf").str(), std::format("scheduler {{\n  listen = \"{}\"\n  certificate = \"sched.pem\"\n  key = \"sched.key\"\n"
                                                                         "  token_store = \"tokens\"\n}}\n",
                                                                         addr));
    jolt::cli::SchedulerOptions o;
    o.config = filepath::Join(f.dir, "scheduler.conf").str();
    RunningScheduler s(o);
    ASSERT_TRUE(s.running);
    std::string before = s.log.all();
    gopp::bytes::Buffer err;
    EXPECT_EQ(jolt::cli::SchedulerCheck(o.config, err), 0) << err.String();
    gopp::time::Sleep(50ms);
    EXPECT_EQ(s.log.all(), before);  // no request from it
    EXPECT_EQ(s.stop(), 0);

    // S16: with no scheduler, it fails, naming the address and the reason.
    gopp::bytes::Buffer err2;
    EXPECT_EQ(jolt::cli::SchedulerCheck(o.config, err2), 1);
    EXPECT_TRUE(contains(err2.String().view(), addr)) << err2.String();
    EXPECT_TRUE(contains(err2.String().view(), "refused")) << err2.String();
}

TEST(ServerSEC001, TheSchedulersCertificateIsReloadedWhenItsFilesChangeAndAFailedReloadKeepsTheLastGoodOne) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    Files f;
    writeText(f.cert, certs::Leaf1);
    writeText(f.key, certs::LeafKey1);
    std::string addr = freeAddress();
    writeText(filepath::Join(f.dir, "scheduler.conf").str(), std::format("scheduler {{\n  listen = \"{}\"\n  certificate = \"sched.pem\"\n  key = \"sched.key\"\n"
                                                                         "  token_store = \"tokens\"\n}}\n",
                                                                         addr));
    std::string ci = tokenFor(filepath::Join(f.dir, "tokens").str(), jolt::sec::Role::ci);
    jolt::cli::SchedulerOptions o;
    o.config = filepath::Join(f.dir, "scheduler.conf").str();
    RunningScheduler s(o);
    ASSERT_TRUE(s.running);
    EXPECT_EQ(openBuild(addr, ci, certs::Ca1), codes::OK);
    EXPECT_NE(openBuild(addr, ci, certs::Ca2), codes::OK);

    // New connections get the new certificate, without a restart.
    writeText(f.key, certs::LeafKey2);
    writeText(f.cert, certs::Leaf2);
    EXPECT_EQ(openBuild(addr, ci, certs::Ca2), codes::OK);
    EXPECT_TRUE(contains(s.log.all(), "reloaded the certificate")) << s.log.all();
    gopp::bytes::Buffer err;
    EXPECT_EQ(jolt::cli::SchedulerCheck(o.config, err), 0) << err.String();  // the file and the server agree again

    // A certificate replaced before its key doesn't load: the last good one
    // stays, and the failure is logged with why.
    writeText(f.cert, certs::Leaf1);
    EXPECT_EQ(openBuild(addr, ci, certs::Ca2), codes::OK);
    EXPECT_TRUE(contains(s.log.all(), "certificate reload failed, keeping the current certificate")) << s.log.all();
    EXPECT_TRUE(contains(s.log.all(), "private key does not match")) << s.log.all();
    EXPECT_EQ(s.stop(), 0);
}

TEST(ServerSEC001, S12_JoltTokenConfigWithSchedulerConfManagesTheSchedulersStore) {
    JOLT_SKIP_WHERE_SERVERS_REFUSE();
    Files f;
    std::string addr = freeAddress();
    writeText(filepath::Join(f.dir, "scheduler.conf").str(), std::format("scheduler {{\n  listen = \"{}\"\n  certificate = \"sched.pem\"\n  key = \"sched.key\"\n"
                                                                         "  token_store = \"sched-tokens\"\n}}\n",
                                                                         addr));
    writeText(filepath::Join(f.dir, "cache.conf").str(), std::format("cache {{\n  storage = \"{}\"\n  certificate = \"sched.pem\"\n  key = \"sched.key\"\n"
                                                                     "  token_store = \"cache-tokens\"\n}}\n",
                                                                     filepath::Join(f.dir, "storage").str()));
    LogLines out, err;
    ASSERT_EQ(jolt::cli::Main({"token", "create", "--role", "ci", "--config", filepath::Join(f.dir, "cache.conf").str()}, f.dir, out, err), 0)
        << err.all();
    std::string cacheToken = out.all().substr(0, out.all().find('\n'));
    ASSERT_TRUE(jolt::sec::IsToken(cacheToken)) << out.all();
    LogLines out2, err2;
    ASSERT_EQ(jolt::cli::Main({"token", "create", "--role", "ci", "--config", filepath::Join(f.dir, "scheduler.conf").str()}, f.dir, out2, err2), 0)
        << err2.all();
    std::string schedToken = out2.all().substr(0, out2.all().find('\n'));
    EXPECT_TRUE(exists(filepath::Join(f.dir, "sched-tokens").str()));

    jolt::cli::SchedulerOptions o;
    o.config = filepath::Join(f.dir, "scheduler.conf").str();
    RunningScheduler s(o);
    ASSERT_TRUE(s.running);
    EXPECT_EQ(openBuild(addr, schedToken, testcert::localhostCert), codes::OK);
    // The shared cache's token is refused by the scheduler.
    EXPECT_EQ(openBuild(addr, cacheToken, testcert::localhostCert), codes::Unauthenticated);

    // jolt token list and revoke on the scheduler's store.
    LogLines out3, err3;
    EXPECT_EQ(jolt::cli::Main({"token", "list", "--config", filepath::Join(f.dir, "scheduler.conf").str()}, f.dir, out3, err3), 0) << err3.all();
    EXPECT_TRUE(contains(out3.all(), "t-1")) << out3.all();
    EXPECT_FALSE(contains(out3.all(), schedToken)) << out3.all();
    LogLines out4, err4;
    EXPECT_EQ(jolt::cli::Main({"token", "revoke", "t-1", "--config", filepath::Join(f.dir, "scheduler.conf").str()}, f.dir, out4, err4), 0)
        << err4.all();
    EXPECT_EQ(openBuild(addr, schedToken, testcert::localhostCert), codes::Unauthenticated);
    EXPECT_EQ(s.stop(), 0);

    // A scheduler.conf that doesn't load makes jolt token fail, naming it.
    writeText(filepath::Join(f.dir, "bad.conf").str(), "scheduler {\n  listen_adress = \":9091\"\n}\n");
    LogLines out5, err5;
    EXPECT_NE(jolt::cli::Main({"token", "list", "--config", filepath::Join(f.dir, "bad.conf").str()}, f.dir, out5, err5), 0);
    EXPECT_TRUE(contains(err5.all(), filepath::Join(f.dir, "bad.conf").str())) << err5.all();
}
