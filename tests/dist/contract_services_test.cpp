// Contract tests of contracts/scheduler.proto's Workers.Work and
// Builds.Build (DIST-002, DIST-003, DIST-004), in process, against the code
// that speaks them:
// - the real scheduler server (dist::SchedulerServer) on a loopback port
//   over TLS 1.3, called through the generated gRPC clients, for what the
//   scheduler expects and answers;
// - the real worker (dist::RunWorker) against a test Workers service that
//   only records what it is sent and answers registrations, for what a
//   worker sends;
// - the real remote build client (dist::RemoteBuild) against the real
//   server, for what a client sends;
// - dist::BuildTree and the description's wire conversions, for the tree
//   messages (DIST-003).
// Each test names the part of the contract it checks.
#include "cache/client.hpp"
#include "files/paths.hpp"
#include "cache/testserver.hpp"
#include "dist/client.hpp"
#include "dist/push.hpp"
#include "dist/remote_store.hpp"
#include "dist/server.hpp"
#include "dist/testcert.hpp"
#include "dist/tree.hpp"
#include "dist/wire.hpp"
#include "dist/worker.hpp"
#include "engine/cpus.hpp"
#include "ident/fingerprint.hpp"
#include "ident/hash.hpp"
#include "sandbox/helper.hpp"
#include "sec/testcert.hpp"

#include "cache.pb.hpp"
#include "scheduler_grpc.pb.hpp"
#include "util/clock.hpp"

#include <gopp/context.hpp>
#include <gopp/grpc.hpp>
#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/proto.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <mutex>

using namespace jolt::dist;
using namespace std::chrono_literals;
using gopp::make_chan;
using gopp::make_ptr;
using gopp::ptr;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace grpc = gopp::grpc;
namespace codes = gopp::grpc::codes;
namespace context = gopp::context;
namespace tls = gopp::tls;
namespace testcert = jolt::testing::testcert;
namespace certs = jolt::testing::certs;
using jolt::ident::Digest;

namespace {

gopp::slice<gopp::byte> bytes(std::string_view s) {
    gopp::slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}
gopp::slice<gopp::byte> bytes(const Digest& d) { return bytes(std::string_view(reinterpret_cast<const char*>(d.data()), d.size())); }
std::string text(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }
std::string raw(const Digest& d) { return std::string(reinterpret_cast<const char*>(d.data()), d.size()); }
bool contains(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

std::string buildId(char c) { return std::string(16, c); }
std::string digest(char c) { return std::string(32, c); }

// The tokens of the test token store (SEC-001).
constexpr std::string_view ciToken = "jolt_CIexampleCIexampleCIexampleCIexampleCIe";
constexpr std::string_view otherCiToken = "jolt_CI2exampleCI2exampleCI2exampleCI2exampl";
constexpr std::string_view workerToken = "jolt_WORKERexampleWORKERexampleWORKERexampl";

Authentication testTokens(std::string_view token) {
    if (token == ciToken) return {Caller{"t-ci", "ci"}, "t-ci"};
    if (token == otherCiToken) return {Caller{"t-ci2", "ci"}, "t-ci2"};
    if (token == workerToken) return {Caller{"t-w", "worker"}, "t-w"};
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

codes::Code codeOf(const gopp::error& err) { return grpc::status::Code(err); }
std::string messageOf(const gopp::error& err) { return std::string(grpc::status::Convert(err)->Message().view()); }

// The error that ends a call, after any messages still on it.
template <class Stream>
gopp::error endOf(Stream& s) {
    for (;;) {
        auto [m, err] = s->Recv();
        if (err) return err;
    }
}

bool eventually(const std::function<bool()>& pred, std::chrono::milliseconds limit = 20s) {
    auto end = jolt::util::SteadyClock::now() + limit;
    while (jolt::util::SteadyClock::now() < end) {
        if (pred()) return true;
        gopp::time::Sleep(10ms);
    }
    return pred();
}

// The scheduler server on a loopback port, on a simulated clock unless
// realClock.
struct Cluster {
    Clock::time_point base = Clock::now();
    std::atomic<std::int64_t> offset{0};
    std::unique_ptr<SchedulerServer> server;
    gopp::chan<gopp::error> served = make_chan<gopp::error>(1);
    std::string addr;
    ptr<grpc::ClientConn> cc;
    std::vector<context::CancelFunc> cancels;

    explicit Cluster(SchedulerConfig c = {}, Scheduler::TreeSource trees = {}, const std::string& listen = "127.0.0.1:0", bool realClock = false) {
        ServerOptions o;
        o.config = c;
        o.config.jolt_version = "0.1.0";
        o.authenticate = testTokens;
        if (!realClock) o.now = [this] { return base + std::chrono::nanoseconds(offset.load()); };
        o.tick = 20ms;
        o.trees = std::move(trees);
        server = std::make_unique<SchedulerServer>(std::move(o));
        auto [ln, err] = gopp::net::Listen("tcp", listen);
        EXPECT_FALSE(err) << err;
        addr = std::string(ln->Addr()->String().view());
        auto ch = served;
        auto* s = server.get();
        gopp::go([s, ln, ch] { ch.send(s->Serve(ln, serverTLS())); });
        auto [conn, cerr] = grpc::NewClient(addr, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(clientTLS())),
                                                   grpc::WithDefaultCallOptions_MaxCallRecvMsgSize(MaxMessageSize)});
        EXPECT_FALSE(cerr) << cerr;
        cc = conn;
    }
    ~Cluster() {
        for (auto& c : cancels) c();
        cc->Close();
        server->Stop();
        EXPECT_FALSE(served.recv());
    }

    std::pair<ptr<context::Context>, context::CancelFunc> ctx(std::string_view token) {
        auto [c, cancel] = context::WithTimeout(context::Background(), 30s);
        cancels.push_back(cancel);
        std::string v = "Bearer " + std::string(token);
        return {grpc::metadata::AppendToOutgoingContext(c, {"authorization", v}), cancel};
    }
    void advance(Clock::duration d) {
        offset += std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
        server->Tick();
    }
    // Waits, in real time, until pred holds of the core.
    bool waitFor(const std::function<bool(Scheduler&)>& pred, std::chrono::milliseconds limit = 10s) {
        return eventually(
            [&] {
                bool ok = false;
                server->WithCore([&](Scheduler& s) { ok = pred(s); });
                return ok;
            },
            limit);
    }
};

// A registration as the contract describes it: every field a worker reports.
pb::WorkerEvent registration(const std::string& id, std::uint32_t logicalCpus = 8, std::uint32_t cpuLimit = 8) {
    pb::WorkerEvent e;
    auto& r = e.Register = make_ptr<pb::RegisterWorker>();
    r->WorkerId = id;
    r->JoltVersion = "0.1.0";
    r->Platform = make_ptr<pb::Platform>();
    r->Platform->Os = "linux";
    r->Platform->Arch = "amd64";
    r->LogicalCpus = logicalCpus;
    r->CpuLimit = cpuLimit;
    r->TotalMemory = 32ULL << 30;
    r->MemoryThreshold = 1ULL << 30;
    r->FingerprintFormatVersion = jolt::ident::FormatVersion;
    auto t = make_ptr<pb::OfferedToolchain>();
    t->Kind = "gcc";
    t->Version = "13.2.0";
    t->Path = "/usr/bin/gcc";
    t->Identity = bytes(digest('A'));
    r->Toolchains = gopp::append(std::move(r->Toolchains), t);
    return e;
}

ptr<pb::AttemptId> attemptId(const std::string& build, std::uint64_t job, std::uint32_t attempt) {
    auto a = make_ptr<pb::AttemptId>();
    a->BuildId = bytes(build);
    a->JobId = job;
    a->Attempt = attempt;
    return a;
}

// A worker's call to Workers.Work.
struct WorkerCall {
    ptr<WorkStream> s;
    context::CancelFunc cancel;

    explicit WorkerCall(Cluster& c, std::string_view token = workerToken) {
        auto [ctx, cl] = c.ctx(token);
        cancel = cl;
        auto [stream, err] = pb::NewWorkersClient(c.cc)->Work(ctx);
        EXPECT_FALSE(err) << err;
        s = stream;
    }
    gopp::error send(const pb::WorkerEvent& e) { return s->Send(e); }
    // Registers and returns the scheduler's answer.
    ptr<pb::WorkerRegistered> connect(const pb::WorkerEvent& reg) {
        EXPECT_FALSE(send(reg));
        auto [c, err] = s->Recv();
        EXPECT_FALSE(err) << err;
        if (!c || !c->Registered) {
            ADD_FAILURE() << "the scheduler didn't answer with registered";
            return make_ptr<pb::WorkerRegistered>();
        }
        return c->Registered;
    }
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
};

// A job of a build, runnable by any linux/amd64 worker.
ptr<pb::ClusterJob> clusterJob(std::uint64_t id, std::vector<std::uint64_t> deps = {}, const std::string& inputTree = {}, std::uint64_t memory = 0) {
    auto j = make_ptr<pb::ClusterJob>();
    j->JobId = id;
    for (auto d : deps) j->Deps = gopp::append(std::move(j->Deps), d);
    j->InputsReady = true;
    auto d = make_ptr<pb::JobDescription>();
    d->Name = "lib job out/" + std::to_string(id);
    d->TaskInstance = "lib";
    d->Configuration = "linux-amd64-gcc";
    d->Platform = make_ptr<pb::Platform>();
    d->Platform->Os = "linux";
    d->Platform->Arch = "amd64";
    d->Influences = make_ptr<pb::JobInfluences>();
    d->Influences->FormatVersion = jolt::ident::FormatVersion;
    d->Influences->Kind = "job";
    d->Influences->Task = "lib";
    d->Execution = make_ptr<pb::JobExecution>();
    d->Execution->Resources = make_ptr<pb::Resources>();
    d->Execution->Resources->Cpus = 1;
    if (memory) d->Execution->Resources->Memory = memory;
    if (!inputTree.empty()) d->Execution->InputTree = bytes(inputTree);
    j->Description = d;
    return j;
}

// A build client's call to Builds.Build.
struct ClientCall {
    ptr<BuildStream> s;
    context::CancelFunc cancel;
    std::uint64_t seq = 0;

    ClientCall(Cluster& c, std::string_view token = ciToken, std::uint64_t lastSeq = 0) : seq(lastSeq) {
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
    gopp::error open(const std::string& build, std::vector<ptr<pb::ClusterJob>> resubmit = {}) {
        pb::ClientEvent e;
        e.Open = make_ptr<pb::OpenBuild>();
        e.Open->BuildId = bytes(build);
        e.Open->FingerprintFormatVersion = jolt::ident::FormatVersion;
        e.Open->JoltVersion = "0.1.0";
        if (auto err = send(e)) return err;
        if (resubmit.empty()) return nullptr;
        return submit(std::move(resubmit));
    }
    gopp::error attach(const std::string& build, std::uint64_t lastEvent) {
        pb::ClientEvent e;
        e.Attach = make_ptr<pb::AttachBuild>();
        e.Attach->BuildId = bytes(build);
        e.Attach->LastEventSeq = lastEvent;
        return send(e);
    }
    gopp::error submit(std::vector<ptr<pb::ClusterJob>> jobs) {
        pb::ClientEvent e;
        e.Jobs = make_ptr<pb::SubmitJobs>();
        for (auto& j : jobs) e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), j);
        return send(e);
    }
    ptr<pb::BuildEvent> recv() {
        auto [e, err] = s->Recv();
        EXPECT_FALSE(err) << err;
        return e ? e : make_ptr<pb::BuildEvent>();
    }
};

// A message whose encoding is exactly size bytes, by the length of one
// string field that set writes.
template <class M>
bool sizeTo(M& m, int size, const std::function<void(std::size_t)>& set) {
    std::size_t n = 0;
    set(n);
    for (int k = 0; k < 16; ++k) {
        int now = m.Size();
        if (now == size) return true;
        n = static_cast<std::size_t>(static_cast<long long>(n) + (size - now));
        set(n);
    }
    return m.Size() == size;
}

// A log written by several fibers.
struct Log : gopp::io::Writer {
    gopp::sync::Mutex mu;
    std::string data;
    std::pair<gopp::isize, gopp::error> Write(std::span<const gopp::byte> p) override {
        std::lock_guard g(mu);
        data.append(reinterpret_cast<const char*>(p.data()), p.size());
        return {static_cast<gopp::isize>(p.size()), nullptr};
    }
    std::string str() {
        std::lock_guard g(mu);
        return data;
    }
};

// A Workers service that stands in for the scheduler, to see what a real
// worker sends: it records every WorkerEvent of every call with when it
// arrived, answers each registration with WorkerRegistered and the
// heartbeat interval interval_ms, can assign one job on the first call,
// can end the first call as UNAVAILABLE after a given event, and can pause
// before reading on after a given event.
struct RecordingScheduler final : pb::WorkersServer {
    struct Received {
        jolt::util::SteadyClock::time_point at;
        int call = 0;
        pb::WorkerEvent event;
    };
    gopp::sync::Mutex mu;
    std::vector<Received> events;
    std::vector<std::string> authorization;  // per call
    int calls = 0;
    std::uint32_t interval_ms = 300;
    ptr<pb::Assign> assign;
    std::function<bool(const pb::WorkerEvent&)> endFirstCallAfter;
    std::function<bool(const pb::WorkerEvent&)> pauseAfter;
    gopp::time::Duration pause = gopp::time::Duration(500ms);

    gopp::error Work(ptr<grpc::BidiStreamingServer<pb::WorkerEvent, pb::WorkerCommand>> stream) override {
        int call = 0;
        {
            std::lock_guard g(mu);
            call = ++calls;
            auto v = grpc::metadata::ValueFromIncomingContext(stream->Context(), "authorization");
            authorization.push_back(v.size() == 1 ? std::string(v[0].view()) : std::string());
        }
        bool registered = false;
        for (;;) {
            auto [e, err] = stream->Recv();
            if (err) return err == gopp::io::EOF_ ? nullptr : err;
            bool end = false, wait = false;
            {
                std::lock_guard g(mu);
                events.push_back({jolt::util::SteadyClock::now(), call, *e});
                end = call == 1 && endFirstCallAfter && endFirstCallAfter(*e);
                wait = pauseAfter && pauseAfter(*e);
            }
            if (wait) gopp::time::Sleep(pause);
            if (!registered && e->Register) {
                registered = true;
                pb::WorkerCommand r;
                r.Registered = make_ptr<pb::WorkerRegistered>();
                r.Registered->HeartbeatIntervalMs = interval_ms;
                if (auto serr = stream->Send(r)) return serr;
                if (call == 1 && assign) {
                    pb::WorkerCommand a;
                    a.Assign = assign;
                    if (auto serr = stream->Send(a)) return serr;
                }
            }
            if (end) return grpc::status::Error(codes::Unavailable, "the test ends the call");
        }
    }

    std::vector<Received> received() {
        std::lock_guard g(mu);
        return events;
    }
};

// The recording scheduler on a loopback port, with the certificate of
// test CA 1 that the shared cache's test server also uses (a worker has one
// ca for both).
struct RecordingServer {
    ptr<RecordingScheduler> service = make_ptr<RecordingScheduler>();
    ptr<grpc::Server> g;
    std::string addr;
    gopp::chan<gopp::error> served = make_chan<gopp::error>(1);

    RecordingServer() {
        auto [cert, err] = tls::X509KeyPair(certs::Leaf1, certs::LeafKey1);
        EXPECT_FALSE(err) << err;
        tls::Config cfg;
        cfg.Certificates = {cert};
        cfg.MinVersion = tls::VersionTLS13;
        g = grpc::NewServer({grpc::Creds(grpc::credentials::NewTLS(cfg)), grpc::MaxRecvMsgSize(MaxMessageSize)});
        pb::RegisterWorkersServer(*g, service);
        auto [ln, lerr] = gopp::net::Listen("tcp", "127.0.0.1:0");
        EXPECT_FALSE(lerr) << lerr;
        addr = std::string(ln->Addr()->String().view());
        auto server = g;
        auto ch = served;
        gopp::go([server, ln, ch] { ch.send(server->Serve(ln)); });
    }
    ~RecordingServer() {
        g->Stop();
        served.recv();
    }
};

// A real worker, run as jolt worker runs it, in the background.
struct BackgroundWorker {
    gopp::chan<bool> stops = make_chan<bool>(4);
    gopp::chan<int> code = make_chan<int>(1);
    std::shared_ptr<Log> log = std::make_shared<Log>();
    bool waited = false;

    void start(WorkerOptions o) {
        auto l = log;
        auto c = code;
        auto s = stops;
        gopp::go([o, l, c, s] { c.send(RunWorker(o, *l, s)); });
    }
    int stop(int requests = 1) {
        for (int k = 0; k < requests; ++k) stops.send(true);
        waited = true;
        return code.recv();
    }
    ~BackgroundWorker() {
        if (!waited) stop(2);
    }
};

// A directory for a test's files, under the home directory as the worker
// tests have theirs (the worker's sandbox runs jobs there).
void mkdirAll(std::string_view p) { os::MkdirAll(p, 0777); }
void writeFile(std::string_view p, std::string_view text) { os::WriteFile(p, text, 0666); }

struct TestDir {
    std::string path;
    TestDir() {
        auto [home, set] = os::LookupEnv("HOME");
        path = filepath::Join(set ? home.view() : std::string_view("."), ".cache", "jolt-tests",
                              "contract-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name())
                   .str();
        os::RemoveAll(path);
        mkdirAll(path);
    }
    ~TestDir() {
        os::RemoveAll(path);
    }
};

WorkerOptions workerOptions(const RecordingServer& sched, const std::string& cacheUrl, const std::string& dir) {
    WorkerOptions o;
    o.scheduler = "https://" + sched.addr;
    o.cache = cacheUrl;
    o.ca_pem = std::string(certs::Ca1);
    o.token = std::string(workerToken);
    o.cache_dir = filepath::Join(dir, "worker-cache").str();
    // Not the machine's: there another Jolt process's recorded limit
    // applies while it holds a CPU, and the 3 here would be recorded for
    // every other process (ENGINE-005).
    o.cpu_slots_dir = filepath::Join(dir, "cpus").str();
    o.cpus = 3;
    o.memory_threshold = 1ULL << 30;
    o.id = "contract-w";
    WorkerToolchain t;
    t.kind = "gcc";
    t.version = "13.2.0";
    t.path = "/usr/bin/gcc";
    t.identity.fill(0xab);
    o.toolchains = {t};
    o.version = "0.1.0";
    o.backoff = {100ms};
    o.sandbox_unavailable = [] { return std::optional<std::string>{}; };
    o.identify = [](const WorkerToolchain& w) { return std::variant<WorkerToolchain, std::string>(w); };
    return o;
}

bool hasDigest(const gopp::slice<gopp::slice<gopp::byte>>& list, const Digest& d) {
    for (std::size_t k = 0; k < list.size(); ++k) {
        if (text(list[k]) == raw(d)) return true;
    }
    return false;
}

}  // namespace

// ===========================================================================
// DIST-002: Workers.Work, registration and heartbeats
// ===========================================================================

// "The first WorkerEvent is register; anything else ends the call with
// INVALID_ARGUMENT."
TEST(ContractDIST002, TheFirstWorkerEventMustBeRegister) {
    Cluster c;
    {
        WorkerCall w(c);
        pb::WorkerEvent hb;
        hb.Heartbeat = make_ptr<pb::Heartbeat>();
        ASSERT_FALSE(w.send(hb));
        auto err = endOf(w.s);
        EXPECT_EQ(codeOf(err), codes::InvalidArgument) << err;
    }
    {
        WorkerCall w(c);  // a call that sends nothing at all
        ASSERT_FALSE(w.s->CloseSend());
        EXPECT_EQ(codeOf(endOf(w.s)), codes::InvalidArgument);
    }
}

// RegisterWorker.worker_id names the worker across reconnects, and
// fingerprint_format_version "must equal the scheduler's own, or
// registration is refused": a registration without them isn't accepted.
TEST(ContractDIST002, ARegistrationWithoutItsWorkerIdOrFingerprintFormatVersionIsRefused) {
    Cluster c;
    {
        WorkerCall w(c);
        auto reg = registration("");
        ASSERT_FALSE(w.send(reg));
        auto err = endOf(w.s);
        EXPECT_EQ(codeOf(err), codes::InvalidArgument) << err;
    }
    {
        WorkerCall w(c);
        auto reg = registration("w1");
        reg.Register->FingerprintFormatVersion = 0;  // unset
        ASSERT_FALSE(w.send(reg));
        auto err = endOf(w.s);
        EXPECT_EQ(codeOf(err), codes::FailedPrecondition) << err;
    }
    c.server->WithCore([](Scheduler& s) {
        EXPECT_FALSE(s.HasWorker(""));
        EXPECT_FALSE(s.HasWorker("w1"));
    });
}

// "The scheduler refuses a worker whose fingerprint format version differs
// from its own: the call ends with FAILED_PRECONDITION, the message naming
// both versions."
TEST(ContractDIST002, AnotherFingerprintFormatVersionIsFailedPreconditionNamingBothVersions) {
    SchedulerConfig cfg;
    cfg.fingerprint_format_version = jolt::ident::FormatVersion + 1;
    Cluster c(cfg);
    WorkerCall w(c);
    ASSERT_FALSE(w.send(registration("w1")));
    auto err = endOf(w.s);
    EXPECT_EQ(codeOf(err), codes::FailedPrecondition) << err;
    std::string msg = messageOf(err);
    EXPECT_TRUE(contains(msg, std::format("fingerprint format version {}", jolt::ident::FormatVersion + 1))) << msg;
    EXPECT_TRUE(contains(msg, std::format("fingerprint format version {}", jolt::ident::FormatVersion))) << msg;
    c.server->WithCore([](Scheduler& s) { EXPECT_FALSE(s.HasWorker("w1")); });
}

// WorkerRegistered.heartbeat_interval_ms: "the scheduler's heartbeat
// interval, 10 s by default".
TEST(ContractDIST002, RegisteredCarriesTheSchedulersHeartbeatInterval) {
    {
        Cluster c;
        WorkerCall w(c);
        auto r = w.connect(registration("w1"));
        EXPECT_EQ(r->HeartbeatIntervalMs, 10000u);
        EXPECT_EQ(r->Current.size(), 0u);
    }
    {
        SchedulerConfig cfg;
        cfg.heartbeat_interval = 7s;
        Cluster c(cfg);
        WorkerCall w(c);
        EXPECT_EQ(w.connect(registration("w1"))->HeartbeatIntervalMs, 7000u);
    }
}

// Heartbeat "keeps the worker alive for the 60 s rule": "The scheduler
// treats a worker as lost after 60 s without a message on its stream", and
// such a call ends as UNAVAILABLE (DIST-004).
TEST(ContractDIST002, HeartbeatsKeepAWorkerAliveAndSixtySecondsOfSilenceLoseIt) {
    Cluster c;
    WorkerCall w(c);
    w.connect(registration("w1"));
    c.advance(50s);
    pb::WorkerEvent hb;
    hb.Heartbeat = make_ptr<pb::Heartbeat>();
    hb.Heartbeat->FreeCpus = 8;
    hb.Heartbeat->FreeMemory = 16ULL << 30;
    ASSERT_FALSE(w.send(hb));
    gopp::time::Sleep(200ms);  // received at 50 s
    c.advance(50s);            // 100 s since registering, 50 s since the heartbeat
    gopp::time::Sleep(100ms);
    c.server->WithCore([](Scheduler& s) { EXPECT_TRUE(s.HasWorker("w1")); });
    c.advance(11s);  // 61 s without a message
    EXPECT_TRUE(c.waitFor([](Scheduler& s) { return !s.HasWorker("w1"); }));
    EXPECT_EQ(codeOf(endOf(w.s)), codes::Unavailable);
}

// RegisterWorker.in_flight on a reconnect: "The scheduler answers which of
// them are still current (WorkerRegistered.current)."
TEST(ContractDIST002, AReconnectsInFlightAttemptsAreAnsweredWithThoseStillCurrent) {
    Cluster c;
    WorkerCall w(c);
    w.connect(registration("w1"));
    const std::string b = buildId('b');
    ClientCall cl(c);
    ASSERT_FALSE(cl.open(b));
    ASSERT_TRUE(cl.recv()->Opened);
    ASSERT_FALSE(cl.submit({clusterJob(1)}));
    auto as = w.assigned(1);
    ASSERT_EQ(as.size(), 1u);
    const pb::AttemptId& a = *as[0].Attempt;
    EXPECT_EQ(text(a.BuildId), b);
    EXPECT_EQ(a.JobId, 1u);
    EXPECT_EQ(a.Attempt, 1u);  // "from 1"

    // The worker loses its stream and registers again with the same id,
    // listing its attempt, one of a job it was never assigned, and an
    // attempt number that isn't current.
    WorkerCall again(c);
    auto reg = registration("w1");
    reg.Register->InFlight = gopp::append(std::move(reg.Register->InFlight), as[0].Attempt);
    reg.Register->InFlight = gopp::append(std::move(reg.Register->InFlight), attemptId(b, 99, 1));
    reg.Register->InFlight = gopp::append(std::move(reg.Register->InFlight), attemptId(b, 1, 2));
    auto r = again.connect(reg);
    ASSERT_EQ(r->Current.size(), 1u);
    EXPECT_EQ(text(r->Current[0]->BuildId), b);
    EXPECT_EQ(r->Current[0]->JobId, 1u);
    EXPECT_EQ(r->Current[0]->Attempt, 1u);
    c.server->WithCore([&](Scheduler& s) {
        EXPECT_EQ(s.StateOf(b, 1), pb::JobState::STAGING);
        auto at = s.AttemptOf(b, 1);
        ASSERT_TRUE(at);
        EXPECT_EQ(at->first, "w1");
    });
}

// "free_cpus and free_memory are informational only: the scheduler accounts
// each worker's CPUs and memory itself, from RegisterWorker's cpu_limit (or
// logical_cpus if it is 0) and total_memory minus memory_threshold, minus
// what the jobs it has assigned to the worker declare."
TEST(ContractDIST002, TheSchedulerAccountsCpusAndMemoryFromTheRegistrationNotFromHeartbeats) {
    Cluster c;
    WorkerCall w1(c);
    w1.connect(registration("w1", 8, 2));  // cpu_limit 2 of 8 logical CPUs
    pb::WorkerEvent hb;
    hb.Heartbeat = make_ptr<pb::Heartbeat>();
    hb.Heartbeat->FreeCpus = 0;  // says it is full; it isn't, by the scheduler's accounts
    hb.Heartbeat->FreeMemory = 64ULL << 30;
    ASSERT_FALSE(w1.send(hb));
    gopp::time::Sleep(100ms);

    const std::string b = buildId('b');
    ClientCall cl(c);
    ASSERT_FALSE(cl.open(b));
    ASSERT_TRUE(cl.recv()->Opened);
    // 31 GiB is total_memory 32 GiB minus memory_threshold 1 GiB: job 4 asks
    // for more, though the heartbeat says 64 GiB are free.
    ASSERT_FALSE(cl.submit({clusterJob(1), clusterJob(2), clusterJob(3), clusterJob(4, {}, {}, (31ULL << 30) + 1)}));
    auto as = w1.assigned(2);
    ASSERT_EQ(as.size(), 2u);
    gopp::time::Sleep(200ms);
    std::uint64_t waiting = 0;
    c.server->WithCore([&](Scheduler& s) {
        for (std::uint64_t j = 1; j <= 3; ++j) {
            if (s.StateOf(b, j) == pb::JobState::READY) waiting = j;
        }
        EXPECT_EQ(s.StateOf(b, 4), pb::JobState::READY);  // more memory than w1 has
    });
    ASSERT_NE(waiting, 0u) << "only 2 of the 3 one-CPU jobs fit w1's cpu_limit";

    // cpu_limit 0: logical_cpus counts. A worker of 1 logical CPU takes the
    // job left.
    WorkerCall w2(c);
    auto reg = registration("w2", 1, 0);
    reg.Register->MemoryThreshold = 0;
    reg.Register->TotalMemory = 1ULL << 30;
    w2.connect(reg);
    auto more = w2.assigned(1);
    ASSERT_EQ(more.size(), 1u);
    EXPECT_EQ(more[0].Attempt->JobId, waiting);
}

// What the real worker sends (DIST-002): register first, with every field
// RegisterWorker describes, the token as "authorization: Bearer <token>",
// heartbeats at least every WorkerRegistered.heartbeat_interval_ms, and on a
// stop Draining and then Deregister.
TEST(ContractDIST002, TheWorkerRegistersWithEveryFieldAndHeartbeatsWithinTheInterval) {
    TestDir dir;
    RecordingServer sched;
    sched.service->interval_ms = 300;
    BackgroundWorker w;
    w.start(workerOptions(sched, "https://127.0.0.1:1", dir.path));
    auto heartbeats = [&] {
        std::vector<RecordingScheduler::Received> out;
        for (auto& r : sched.service->received()) {
            if (r.call == 1 && r.event.Heartbeat) out.push_back(r);
        }
        return out;
    };
    ASSERT_TRUE(eventually([&] { return heartbeats().size() >= 4; })) << w.log->str();

    auto events = sched.service->received();
    ASSERT_FALSE(events.empty());
    ASSERT_TRUE(events[0].event.Register) << "the first WorkerEvent of a call is register";
    EXPECT_EQ(events[0].call, 1);
    const pb::RegisterWorker& r = *events[0].event.Register;
    EXPECT_EQ(std::string(r.WorkerId.view()), "contract-w");
    ASSERT_TRUE(r.Platform);
#if defined(_WIN32)
    EXPECT_EQ(std::string(r.Platform->Os.view()), "windows");  // linux, macos or windows
#elif defined(__APPLE__)
    EXPECT_EQ(std::string(r.Platform->Os.view()), "macos");
#else
    EXPECT_EQ(std::string(r.Platform->Os.view()), "linux");
#endif
    std::string arch(r.Platform->Arch.view());
    EXPECT_TRUE(arch == "amd64" || arch == "arm64") << arch;
    EXPECT_EQ(r.LogicalCpus, static_cast<std::uint32_t>(jolt::engine::LogicalCpus()));
    EXPECT_GT(r.TotalMemory, 0u);
    EXPECT_EQ(r.CpuLimit, 3u);
    EXPECT_EQ(r.MemoryThreshold, 1ULL << 30);  // in bytes
    EXPECT_EQ(r.FingerprintFormatVersion, static_cast<std::uint32_t>(jolt::ident::FormatVersion));
    EXPECT_EQ(std::string(r.JoltVersion.view()), "0.1.0");
    ASSERT_EQ(r.Toolchains.size(), 1u);
    EXPECT_EQ(std::string(r.Toolchains[0]->Kind.view()), "gcc");
    EXPECT_EQ(std::string(r.Toolchains[0]->Version.view()), "13.2.0");
    EXPECT_EQ(std::string(r.Toolchains[0]->Path.view()), "/usr/bin/gcc");
    EXPECT_EQ(text(r.Toolchains[0]->Identity), std::string(32, '\xab'));
    EXPECT_EQ(r.InFlight.size(), 0u);
    for (std::size_t k = 0; k < r.Held.size(); ++k) EXPECT_EQ(r.Held[k].size(), 32u);
    EXPECT_FALSE(r.HasNix);
    EXPECT_EQ(r.StorePaths.size(), 0u);
    {
        std::lock_guard g(sched.service->mu);
        ASSERT_FALSE(sched.service->authorization.empty());
        EXPECT_EQ(sched.service->authorization[0], "Bearer " + std::string(workerToken));
    }

    // At least every heartbeat interval (300 ms here; the worker's default
    // is 10 s), with some slack for the machine.
    auto beats = heartbeats();
    auto prev = events[0].at;
    for (const auto& b : beats) {
        auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(b.at - prev);
        EXPECT_LE(gap.count(), 450) << "a heartbeat " << gap.count() << " ms after the last message";
        EXPECT_LE(b.event.Heartbeat->FreeCpus, 3u);
        for (std::size_t k = 0; k < b.event.Heartbeat->Added.size(); ++k) EXPECT_EQ(b.event.Heartbeat->Added[k].size(), 32u);
        prev = b.at;
    }

    // Asked to stop: Draining, then Deregister once nothing runs, and it
    // exits with code 0, once the scheduler has Deregister.
    EXPECT_EQ(w.stop(), 0) << w.log->str();
    events = sched.service->received();
    std::ptrdiff_t draining = -1, deregister = -1;
    for (std::size_t k = 0; k < events.size(); ++k) {
        if (events[k].event.Draining && draining < 0) draining = static_cast<std::ptrdiff_t>(k);
        if (events[k].event.Deregister) deregister = static_cast<std::ptrdiff_t>(k);
    }
    ASSERT_GE(draining, 0) << w.log->str();
    ASSERT_GE(deregister, 0) << w.log->str();
    EXPECT_LT(draining, deregister);
    EXPECT_EQ(deregister, static_cast<std::ptrdiff_t>(events.size()) - 1) << "Deregister is the worker's last message\n" << w.log->str();
}

// Deregister is the stopping worker's last message, and it isn't lost:
// the worker exits only once the scheduler has ended the call, which it
// does after taking Deregister in. Here the scheduler is slow to read on
// after Draining; a worker that cancels its call as soon as Deregister is
// handed to the connection exits before the scheduler has it, and the
// reset stream can drop it altogether (DIST-002).
TEST(ContractDIST002, AStoppingWorkerExitsOnlyOnceTheSchedulerHasItsDeregister) {
    TestDir dir;
    RecordingServer sched;
    sched.service->pauseAfter = [](const pb::WorkerEvent& e) { return static_cast<bool>(e.Draining); };
    BackgroundWorker w;
    w.start(workerOptions(sched, "https://127.0.0.1:1", dir.path));
    ASSERT_TRUE(eventually([&] { return contains(w.log->str(), "worker contract-w registered"); })) << w.log->str();
    EXPECT_EQ(w.stop(), 0) << w.log->str();
    auto events = sched.service->received();
    ASSERT_FALSE(events.empty());
    EXPECT_TRUE(events.back().event.Deregister) << "the scheduler hasn't got Deregister when the worker exits\n" << w.log->str();
    EXPECT_TRUE(contains(w.log->str(), "worker contract-w deregistered\n")) << w.log->str();
}

// ===========================================================================
// DIST-003: trees and the report of what workers hold
// ===========================================================================

// RegisterWorker.held and Heartbeat.added/removed as the scheduler consumes
// them: "Everything its local cache holds, as digests of trees and
// artifacts (DIST-003); later changes come in heartbeats", for placement.
TEST(ContractDIST003, HeldInRegistrationsAndHeartbeatsIsWhatPlacementCounts) {
    // A 1 GiB input tree: a worker that doesn't hold it fetches it.
    std::vector<FileInput> files = {{"src/big.bin", jolt::ident::HashBytes("big"), 1ULL << 30, false}};
    auto built = BuildTree(files, "/nonexistent");
    ASSERT_TRUE(std::holds_alternative<MerkleTree>(built));
    auto tree = std::make_shared<const MerkleTree>(std::get<MerkleTree>(std::move(built)));
    const Digest root = tree->root;
    Cluster c({}, [tree](const Digest& d) -> std::shared_ptr<const MerkleTree> { return d == tree->root ? tree : nullptr; });

    WorkerCall w1(c);
    w1.connect(registration("w1"));
    WorkerCall w2(c);
    auto reg = registration("w2");
    reg.Register->Held = gopp::append(std::move(reg.Register->Held), bytes(root));
    w2.connect(reg);

    const std::string b = buildId('b');
    ClientCall cl(c);
    ASSERT_FALSE(cl.open(b));
    ASSERT_TRUE(cl.recv()->Opened);
    ASSERT_FALSE(cl.submit({clusterJob(1, {}, raw(root))}));
    ASSERT_TRUE(c.waitFor([&](Scheduler& s) { return s.AttemptOf(b, 1).has_value(); }));
    c.server->WithCore([&](Scheduler& s) { EXPECT_EQ(s.AttemptOf(b, 1)->first, "w2"); });

    // Heartbeats move the tree from w2 to w1.
    pb::WorkerEvent gone;
    gone.Heartbeat = make_ptr<pb::Heartbeat>();
    gone.Heartbeat->Removed = gopp::append(std::move(gone.Heartbeat->Removed), bytes(root));
    ASSERT_FALSE(w2.send(gone));
    pb::WorkerEvent got;
    got.Heartbeat = make_ptr<pb::Heartbeat>();
    got.Heartbeat->Added = gopp::append(std::move(got.Heartbeat->Added), bytes(root));
    ASSERT_FALSE(w1.send(got));
    gopp::time::Sleep(200ms);
    ASSERT_FALSE(cl.submit({clusterJob(2, {}, raw(root))}));
    ASSERT_TRUE(c.waitFor([&](Scheduler& s) { return s.AttemptOf(b, 2).has_value(); }));
    c.server->WithCore([&](Scheduler& s) { EXPECT_EQ(s.AttemptOf(b, 2)->first, "w1"); });
}

// What the real worker reports: a tree it staged comes in a heartbeat at
// once ("whenever what it holds has changed"), as its 32-byte digest, and
// in RegisterWorker.held when it registers again.
TEST(ContractDIST003, TheWorkerReportsATreeItStagedInAHeartbeatAndInItsNextRegistration) {
    TestDir dir;
    JOLT_SKIP_WITHOUT_SHARED_CACHE();
    jolt::testing::TestCacheServer cache(filepath::Join(dir.path, "cache").str());
    cache.Start();
    // The job's input tree, pushed to the workspace object store as a client
    // does.
    std::string ws = filepath::Join(dir.path, "ws").str();
    mkdirAll(filepath::Join(ws, "src").str());
    writeFile(filepath::Join(ws, "src", "a.c").str(), "int a;\n");
    writeFile(filepath::Join(ws, "src", "b.h").str(), "int b;\n");
    std::vector<FileInput> files = {{"src/a.c", jolt::ident::HashBytes("int a;\n"), 7, false},
                                    {"src/b.h", jolt::ident::HashBytes("int b;\n"), 7, false}};
    auto built = BuildTree(files, ws);
    ASSERT_TRUE(std::holds_alternative<MerkleTree>(built));
    MerkleTree tree = std::get<MerkleTree>(std::move(built));
    auto dialed = jolt::cache::Client::Dial({cache.Url(), std::string(certs::Ca1), cache.Token(jolt::sec::Role::ci)});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::Client>>(dialed));
    RemoteStore store(*std::get<std::unique_ptr<jolt::cache::Client>>(dialed), jolt::cache::NewBuildId());
    auto pushed = Push({&tree}, store);
    ASSERT_FALSE(pushed.error) << *pushed.error;
    const Digest root = tree.root;

    RecordingServer sched;
    sched.service->interval_ms = 600000;  // so that only a change sends a heartbeat
    auto a = make_ptr<pb::Assign>();
    a->Attempt = attemptId(buildId('b'), 1, 1);
    a->Description = clusterJob(1, {}, raw(root))->Description;
    a->Description->Fingerprint = bytes(digest('F'));
    sched.service->assign = a;
    sched.service->endFirstCallAfter = [root](const pb::WorkerEvent& e) { return e.Heartbeat && hasDigest(e.Heartbeat->Added, root); };

    WorkerOptions o = workerOptions(sched, cache.Url(), dir.path);
    o.token = cache.Token(jolt::sec::Role::worker);
    BackgroundWorker w;
    w.start(o);
    auto registeredAgain = [&] {
        for (auto& r : sched.service->received()) {
            if (r.call == 2 && r.event.Register) return true;
        }
        return false;
    };
    ASSERT_TRUE(eventually(registeredAgain, 30s)) << w.log->str();

    bool inHeartbeat = false;
    for (auto& r : sched.service->received()) {
        if (r.call == 1 && r.event.Heartbeat) {
            const auto& h = *r.event.Heartbeat;
            for (std::size_t k = 0; k < h.Added.size(); ++k) EXPECT_EQ(h.Added[k].size(), 32u);
            EXPECT_FALSE(hasDigest(h.Removed, root));
            inHeartbeat = inHeartbeat || hasDigest(h.Added, root);
        }
        if (r.call == 2 && r.event.Register) {
            const auto& reg = *r.event.Register;
            for (std::size_t k = 0; k < reg.Held.size(); ++k) EXPECT_EQ(reg.Held[k].size(), 32u);
            EXPECT_TRUE(hasDigest(reg.Held, root)) << "RegisterWorker.held lists the tree it holds";
            EXPECT_EQ(std::string(reg.WorkerId.view()), "contract-w");  // the same worker_id
        }
    }
    EXPECT_TRUE(inHeartbeat) << "a heartbeat added the tree's root";
    w.stop(2);
}

// The tree messages of a job description (JobExecution.input_tree and
// DependencyArtifact.tree, "a digest is the 32 bytes of a BLAKE3 hash") as
// the client produces them and a worker consumes them.
TEST(ContractDIST003, ATreeDigestOfAJobDescriptionIsThirtyTwoBytesThroughTheWire) {
    Execution e;
    e.input_tree.fill(0x11);
    DependencyArtifact dep;
    dep.producer.fill(0x22);
    dep.tree.fill(0x33);
    dep.staged_at = "linux-amd64-gcc/net/headers";
    dep.job_id = 4;
    e.dependencies = {dep};
    pb::JobExecution w = ToWire(e);
    EXPECT_EQ(w.InputTree.size(), 32u);
    ASSERT_EQ(w.Dependencies.size(), 1u);
    EXPECT_EQ(w.Dependencies[0]->Tree.size(), 32u);
    auto [wire, err] = gopp::proto::Marshal(w);
    ASSERT_TRUE(err == nullptr);
    pb::JobExecution back;
    ASSERT_TRUE(gopp::proto::Unmarshal(std::span<const gopp::byte>(wire.data(), wire.size()), back) == nullptr);
    auto parsed = FromWire(back);
    ASSERT_TRUE(std::holds_alternative<Execution>(parsed)) << std::get<std::string>(parsed);
    const Execution& got = std::get<Execution>(parsed);
    EXPECT_EQ(got.input_tree, e.input_tree);
    ASSERT_EQ(got.dependencies.size(), 1u);
    EXPECT_EQ(got.dependencies[0], dep);

    // A tree digest of another length is refused, naming the field.
    back.InputTree = bytes(std::string(31, 'x'));
    auto bad = FromWire(back);
    ASSERT_TRUE(std::holds_alternative<std::string>(bad));
    EXPECT_TRUE(contains(std::get<std::string>(bad), "input_tree")) << std::get<std::string>(bad);
    back.InputTree = bytes(e.input_tree);
    back.Dependencies[0]->Tree = bytes(std::string(33, 'x'));
    auto badDep = FromWire(back);
    ASSERT_TRUE(std::holds_alternative<std::string>(badDep));
    EXPECT_TRUE(contains(std::get<std::string>(badDep), "dependency linux-amd64-gcc/net/headers")) << std::get<std::string>(badDep);
}

// A tree object is "encoded deterministically" as cache.proto's TreeObject
// and "stored in the ObjectStore under the BLAKE3 digest of exactly these
// bytes"; scheduler.proto: "Digest and the tree format ... both use the same
// encoding (DIST-003)".
TEST(ContractDIST003, ATreeObjectIsTheContractsTreeObjectEncoding) {
    std::vector<FileInput> files = {{"bin/tool", jolt::ident::HashBytes("tool"), 4, true}, {"src/a.c", jolt::ident::HashBytes("a"), 1, false}};
    auto built = BuildTree(files, "/nonexistent");
    ASSERT_TRUE(std::holds_alternative<MerkleTree>(built));
    const MerkleTree& tree = std::get<MerkleTree>(built);
    const std::string& object = tree.trees.at(tree.root);
    EXPECT_EQ(jolt::ident::HashBytes(object), tree.root);
    jolt::cache::v1::TreeObject t;
    auto err = gopp::proto::Unmarshal(std::span<const gopp::byte>(reinterpret_cast<const gopp::byte*>(object.data()), object.size()), t);
    ASSERT_TRUE(err == nullptr) << "the root tree object isn't a TreeObject";
    ASSERT_EQ(t.Entries.size(), 2u);
    EXPECT_EQ(std::string(t.Entries[0]->Name.view()), "bin");
    EXPECT_EQ(t.Entries[0]->Kind, jolt::cache::v1::TreeEntry_Kind::KIND_DIRECTORY);
    EXPECT_EQ(t.Entries[0]->Size_, 4u);
    EXPECT_EQ(t.Entries[0]->Objects, 2u);
    EXPECT_EQ(std::string(t.Entries[1]->Name.view()), "src");
    // Deterministic: the same entries encode to the same bytes.
    auto [again, merr] = gopp::proto::Marshal(t);
    ASSERT_TRUE(merr == nullptr);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(again.data()), again.size()), object);
}

// ===========================================================================
// DIST-004: attach, resubmit and the 16 MiB message limit
// ===========================================================================

// "The first ClientEvent is either open or attach; anything else ends the
// call with INVALID_ARGUMENT."
TEST(ContractDIST004, TheFirstClientEventMustOpenOrAttach) {
    Cluster c;
    ClientCall cl(c);
    ASSERT_FALSE(cl.submit({clusterJob(1)}));
    auto err = endOf(cl.s);
    EXPECT_EQ(codeOf(err), codes::InvalidArgument) << err;
}

// attach: BuildAttached has seq 0 and last_client_seq, "and then replays
// every BuildEvent after last_event_seq", across a drop during a replay;
// ClientEvent.seq lets the scheduler drop what it already received.
TEST(ContractDIST004, AttachedHasSeqZeroAndTheReplayFollowsLastEventSeq) {
    Cluster c;
    WorkerCall w(c);
    w.connect(registration("w1"));
    const std::string b = buildId('b');
    auto cl = std::make_unique<ClientCall>(c);
    ASSERT_FALSE(cl->open(b));  // seq 1
    auto opened = cl->recv();
    ASSERT_TRUE(opened->Opened);
    EXPECT_EQ(opened->Seq, 1u);  // "from 1"
    ASSERT_FALSE(cl->submit({clusterJob(1), clusterJob(2)}));  // seq 2
    auto as = w.assigned(2);
    ASSERT_EQ(as.size(), 2u);
    std::uint64_t last = 1;
    while (last < 3) {  // the two jobs staging, events 2 and 3
        auto e = cl->recv();
        ASSERT_EQ(e->Seq, last + 1);
        last = e->Seq;
    }
    cl->cancel();  // the client's connection drops
    cl.reset();
    // While it is away, both jobs run: events 4 and 5.
    for (const auto& a : as) {
        pb::WorkerEvent running;
        running.Running = make_ptr<pb::AttemptRunning>();
        running.Running->Attempt = a.Attempt;
        ASSERT_FALSE(w.send(running));
    }
    gopp::time::Sleep(200ms);

    ClientCall second(c, ciToken, 2);
    ASSERT_FALSE(second.attach(b, 2));  // seq 3
    auto attached = second.recv();
    ASSERT_TRUE(attached->Attached);
    EXPECT_EQ(attached->Seq, 0u);
    EXPECT_EQ(attached->Attached->LastClientSeq, 3u);  // everything it sent arrived
    for (std::uint64_t want = 3; want <= 5; ++want) {
        auto e = second.recv();
        EXPECT_EQ(e->Seq, want);
    }
    // The client sends again what it isn't sure arrived: the scheduler drops
    // a message whose seq it already received (job 2 isn't submitted twice),
    // and takes the next.
    pb::ClientEvent dup;
    dup.Seq = 2;
    dup.Jobs = make_ptr<pb::SubmitJobs>();
    dup.Jobs->Jobs = gopp::append(std::move(dup.Jobs->Jobs), clusterJob(2));
    ASSERT_FALSE(second.s->Send(dup));
    ASSERT_FALSE(second.submit({clusterJob(3)}));  // seq 4
    ASSERT_TRUE(c.waitFor([&](Scheduler& s) { return s.StateOf(b, 3).has_value(); }));
    second.cancel();

    // Dropped during the replay after event 4: attached again, then 5.
    ClientCall third(c, ciToken, 4);
    ASSERT_FALSE(third.attach(b, 4));
    auto again = third.recv();
    ASSERT_TRUE(again->Attached);
    EXPECT_EQ(again->Seq, 0u);
    EXPECT_EQ(third.recv()->Seq, 5u);
}

// "Only the token that opened a build may attach to it; any other token
// ends the call with PERMISSION_DENIED, the message saying the build was
// opened by another token."
TEST(ContractDIST004, OnlyTheTokenThatOpenedABuildMayAttach) {
    Cluster c;
    const std::string b = buildId('b');
    ClientCall cl(c);
    ASSERT_FALSE(cl.open(b));
    ASSERT_TRUE(cl.recv()->Opened);
    ClientCall other(c, otherCiToken);
    ASSERT_FALSE(other.attach(b, 0));
    auto err = endOf(other.s);
    EXPECT_EQ(codeOf(err), codes::PermissionDenied) << err;
    EXPECT_TRUE(contains(messageOf(err), "opened by another token")) << err;
}

// attach to a build the scheduler doesn't know: NOT_FOUND, and "the client
// then resubmits: a new call with open, the same build id, and every job
// that isn't final, with the job ids it had". An open of a build it keeps
// is ALREADY_EXISTS; a job id submitted twice, or a dep not submitted,
// INVALID_ARGUMENT.
TEST(ContractDIST004, AnUnknownBuildIsNotFoundAndIsResubmittedWithItsBuildIdAndJobIds) {
    Cluster c;  // a scheduler that restarted: it knows no build
    const std::string b = buildId('b');
    {
        ClientCall cl(c);
        ASSERT_FALSE(cl.attach(b, 7));
        auto err = endOf(cl.s);
        EXPECT_EQ(codeOf(err), codes::NotFound) << err;
    }
    // Jobs 1 and 2 had succeeded; 5 and 7 are resubmitted, without deps on
    // them.
    ClientCall again(c);
    ASSERT_FALSE(again.open(b, {clusterJob(5), clusterJob(7, {5})}));
    ASSERT_TRUE(again.recv()->Opened);
    ASSERT_TRUE(c.waitFor([&](Scheduler& s) { return s.StateOf(b, 5) && s.StateOf(b, 7); }));
    {
        ClientCall dup(c);
        ASSERT_FALSE(dup.open(b));
        EXPECT_EQ(codeOf(endOf(dup.s)), codes::AlreadyExists);
    }
    ASSERT_FALSE(again.submit({clusterJob(5)}));
    EXPECT_EQ(codeOf(endOf(again.s)), codes::InvalidArgument);

    const std::string d = buildId('d');
    ClientCall deps(c);
    ASSERT_FALSE(deps.open(d, {clusterJob(8, {1})}));  // 1 isn't submitted in this build
    ASSERT_TRUE(deps.recv()->Opened);
    EXPECT_EQ(codeOf(endOf(deps.s)), codes::InvalidArgument);
}

// "No message is larger than 16 MiB": one of exactly 16 MiB passes, one
// byte more is refused as RESOURCE_EXHAUSTED (DIST-004). Builds.Build.
TEST(ContractDIST004, AClientEventOfSixteenMiBPassesAndOneByteMoreIsResourceExhausted) {
    Cluster c;
    const std::string b = buildId('b');
    ClientCall cl(c);
    ASSERT_FALSE(cl.open(b));
    ASSERT_TRUE(cl.recv()->Opened);
    pb::ClientEvent big;
    big.Seq = ++cl.seq;
    big.Jobs = make_ptr<pb::SubmitJobs>();
    auto j = clusterJob(1);
    big.Jobs->Jobs = gopp::append(std::move(big.Jobs->Jobs), j);
    ASSERT_TRUE(sizeTo(big, MaxMessageSize, [&](std::size_t n) { j->Description->Name = std::string(n, 'x'); }));
    ASSERT_FALSE(cl.s->Send(big));
    ASSERT_FALSE(cl.submit({clusterJob(2)}));  // the call goes on
    EXPECT_TRUE(c.waitFor([&](Scheduler& s) { return s.StateOf(b, 1) && s.StateOf(b, 2); }));

    const std::string o = buildId('o');
    ClientCall over(c);
    ASSERT_FALSE(over.open(o));
    ASSERT_TRUE(over.recv()->Opened);
    pb::ClientEvent bigger;
    bigger.Seq = ++over.seq;
    bigger.Jobs = make_ptr<pb::SubmitJobs>();
    auto k = clusterJob(1);
    bigger.Jobs->Jobs = gopp::append(std::move(bigger.Jobs->Jobs), k);
    ASSERT_TRUE(sizeTo(bigger, MaxMessageSize + 1, [&](std::size_t n) { k->Description->Name = std::string(n, 'x'); }));
    over.s->Send(bigger);
    auto err = endOf(over.s);
    EXPECT_EQ(codeOf(err), codes::ResourceExhausted) << err;
    c.server->WithCore([&](Scheduler& s) { EXPECT_FALSE(s.StateOf(o, 1)); });
}

// The same limit on Workers.Work.
TEST(ContractDIST004, AWorkerEventOfSixteenMiBPassesAndOneByteMoreIsResourceExhausted) {
    Cluster c;
    WorkerCall w(c);
    w.connect(registration("w1"));
    pb::WorkerEvent out;
    out.Output = make_ptr<pb::AttemptOutput>();
    out.Output->Attempt = attemptId(buildId('z'), 1, 1);  // of a build it doesn't know: ignored
    ASSERT_TRUE(sizeTo(out, MaxMessageSize, [&](std::size_t n) { out.Output->Data = bytes(std::string(n, 'o')); }));
    ASSERT_FALSE(w.send(out));
    // The call goes on: a job still reaches the worker.
    const std::string b = buildId('b');
    ClientCall cl(c);
    ASSERT_FALSE(cl.open(b));
    ASSERT_TRUE(cl.recv()->Opened);
    ASSERT_FALSE(cl.submit({clusterJob(1)}));
    EXPECT_EQ(w.assigned(1).size(), 1u);

    WorkerCall w2(c);
    w2.connect(registration("w2"));
    pb::WorkerEvent more;
    more.Output = make_ptr<pb::AttemptOutput>();
    more.Output->Attempt = attemptId(buildId('z'), 1, 1);
    ASSERT_TRUE(sizeTo(more, MaxMessageSize + 1, [&](std::size_t n) { more.Output->Data = bytes(std::string(n, 'o')); }));
    w2.send(more);
    auto err = endOf(w2.s);
    EXPECT_EQ(codeOf(err), codes::ResourceExhausted) << err;
}

namespace {

// The real client (dist::RemoteBuild) submits jobs of names of nameSize
// bytes to a scheduler, which then restarts on the same address: the client
// attaches, is told NOT_FOUND, and resubmits (DIST-004). Whether every job
// reached the restarted scheduler; debug gets the client's debug lines.
bool resubmitReachesARestartedScheduler(int jobs, std::size_t nameSize, std::string& debug) {
    auto first = std::make_unique<Cluster>(SchedulerConfig{}, Scheduler::TreeSource{}, "127.0.0.1:0", true);
    const std::string addr = first->addr;
    auto lines = std::make_shared<std::pair<gopp::sync::Mutex, std::string>>();

    RemoteOptions o;
    o.url = "https://" + addr;
    o.ca_pem = testcert::localhostCert;
    o.token = std::string(ciToken);
    o.build_id = jolt::cache::NewBuildId();
    o.fingerprint_format_version = jolt::ident::FormatVersion;
    o.jolt_version = "0.1.0";
    o.backoff = {50ms, 100ms, 200ms, 400ms, 800ms, 800ms, 800ms, 800ms};
    o.answer_timeout = 2s;
    o.debug = [lines](const std::string& l) {
        std::lock_guard g(lines->first);
        lines->second += l + "\n";
    };
    const std::string b(reinterpret_cast<const char*>(o.build_id.data()), o.build_id.size());
    std::unique_ptr<Cluster> second;
    bool reached = false;
    {
        auto opened = RemoteBuild::Open(o);
        if (!std::holds_alternative<std::unique_ptr<RemoteBuild>>(opened)) {
            debug = std::get<std::string>(opened);
            return false;
        }
        auto rb = std::move(std::get<std::unique_ptr<RemoteBuild>>(opened));
        std::vector<std::uint64_t> ids;
        for (int k = 0; k < jobs; ++k) {
            auto d = clusterJob(0)->Description;
            d->Name = std::string(nameSize, static_cast<char>('a' + k % 26));
            ids.push_back(rb->Submit(d, true));
        }
        auto all = [&](Scheduler& s) {
            for (auto id : ids) {
                if (!s.StateOf(b, id)) return false;
            }
            return true;
        };
        EXPECT_TRUE(first->waitFor(all)) << "the jobs didn't reach the first scheduler";
        first.reset();  // the scheduler stops; it comes back on the same address
        second = std::make_unique<Cluster>(SchedulerConfig{}, Scheduler::TreeSource{}, addr, true);
        reached = second->waitFor(all, 15s);
    }
    std::lock_guard g(lines->first);
    debug = lines->second;
    return reached;
}

}  // namespace

// attach after a restart is NOT_FOUND, and the real client resubmits the
// build: open with the same build id, and its jobs with their job ids.
TEST(ContractDIST004, TheClientResubmitsABuildToARestartedScheduler) {
    std::string debug;
    EXPECT_TRUE(resubmitReachesARestartedScheduler(256, 1 << 10, debug)) << debug;
}

// The client's connections to a scheduler that restarted end on their own
// fibers, which may still run when the program exits and free the
// connection then: the exit doesn't tear OpenSSL down under them (a crash
// in SSL_free at the exit of the test program, after the test above). The
// helper returns while 16 fibers open and free TLS connections; without
// the fix about one run in five crashed, so ten runs catch it nine times
// in ten.
TEST(ContractDIST004, AConnectionFreedAtExitFindsOpenSslStillThere) {
    for (int k = 0; k < 10; ++k) {
        auto argv = jolt::testing::Helper({"tls-exit", "16"});
        std::vector<gopp::string> args(argv.begin() + 1, argv.end());
        auto cmd = gopp::os::exec::Command(argv[0], std::span<const gopp::string>(args));
        auto [out, err] = cmd->CombinedOutput();
        ASSERT_FALSE(err) << "run " << k << ": " << err.Error().str() << "\n" << std::string_view(reinterpret_cast<const char*>(out.data()), out.size());
    }
}

// "No message is larger than 16 MiB; senders batch below it": a build
// whose jobs together are larger than 16 MiB, 256 jobs of 70 KiB, is
// resubmitted in messages of at most 16 MiB.
TEST(ContractDIST004, TheClientResubmitsInMessagesOfAtMostSixteenMiB) {
    std::string debug;
    EXPECT_TRUE(resubmitReachesARestartedScheduler(256, 70 << 10, debug)) << debug;
}

// Builds.Build, open: "A build id the scheduler already keeps ends the call
// with ALREADY_EXISTS; the client attaches to it instead." The scheduler
// keeps the build from an open whose answer the client never got (a first
// open that timed out, here a call of the same token that reads no answer):
// the client's open is told ALREADY_EXISTS and attaches, without failing,
// and the build goes on.
TEST(ContractDIST004, AnOpenRetriedAfterItsAnswerWasLostAttachesToTheBuild) {
    Cluster c;
    RemoteOptions o;
    o.url = "https://" + c.addr;
    o.ca_pem = testcert::localhostCert;
    o.token = std::string(ciToken);
    o.build_id = jolt::cache::NewBuildId();
    o.fingerprint_format_version = jolt::ident::FormatVersion;
    o.jolt_version = "0.1.0";
    o.answer_timeout = 2s;
    auto lines = std::make_shared<std::pair<gopp::sync::Mutex, std::string>>();
    o.debug = [lines](const std::string& l) {
        std::lock_guard g(lines->first);
        lines->second += l + "\n";
    };
    const std::string b(reinterpret_cast<const char*>(o.build_id.data()), o.build_id.size());
    ClientCall first(c);
    ASSERT_FALSE(first.open(b));
    ASSERT_TRUE(c.waitFor([&](Scheduler& s) { return s.HasBuild(b); }));
    auto opened = RemoteBuild::Open(o);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RemoteBuild>>(opened)) << std::get<std::string>(opened);
    auto rb = std::move(std::get<std::unique_ptr<RemoteBuild>>(opened));
    {
        std::lock_guard g(lines->first);
        EXPECT_TRUE(contains(lines->second, "already has the build open: attaching to it")) << lines->second;
    }
    auto id = rb->Submit(clusterJob(0)->Description, true);
    EXPECT_TRUE(c.waitFor([&](Scheduler& s) { return s.StateOf(b, id).has_value(); }));
    // The call of the lost answer is no longer the build's.
    auto err = endOf(first.s);
    EXPECT_EQ(codeOf(err), codes::FailedPrecondition) << err;
}

// A job whose description alone is larger than 16 MiB can't be sent below
// the limit: neither requirement nor contract says more, so the client fails
// that job, naming the limit, without sending it, and the build goes on.
TEST(ContractDIST004, AJobLargerThanTheLimitFailsWithoutBeingSent) {
    Cluster c;
    RemoteOptions o;
    o.url = "https://" + c.addr;
    o.ca_pem = testcert::localhostCert;
    o.token = std::string(ciToken);
    o.build_id = jolt::cache::NewBuildId();
    o.fingerprint_format_version = jolt::ident::FormatVersion;
    o.jolt_version = "0.1.0";
    o.answer_timeout = 2s;
    const std::string b(reinterpret_cast<const char*>(o.build_id.data()), o.build_id.size());
    auto opened = RemoteBuild::Open(o);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RemoteBuild>>(opened)) << std::get<std::string>(opened);
    auto rb = std::move(std::get<std::unique_ptr<RemoteBuild>>(opened));
    auto big = clusterJob(0)->Description;
    big->Name = std::string(MaxMessageSize + 1, 'b');
    auto id = rb->Submit(big, true);
    RemoteResult r = rb->Wait(id);
    EXPECT_EQ(r.state, pb::JobState::FAILED);
    EXPECT_TRUE(contains(r.error, "over the scheduler's message limit")) << r.error.substr(r.error.size() - 200);
    // The build goes on: a job of normal size reaches the scheduler.
    auto small = clusterJob(0)->Description;
    small->Name = "small";
    auto next = rb->Submit(small, true);
    EXPECT_TRUE(c.waitFor([&](Scheduler& s) { return s.StateOf(b, next).has_value(); }));
    EXPECT_TRUE(c.waitFor([&](Scheduler& s) { return !s.StateOf(b, id).has_value(); }));
}

// ENGINE-006 rules 16 and 29: the client calls the job's output callback
// with each JobOutput of the job's current attempt, in order, with its
// stream and its workspace directory; what a retried attempt wrote before
// it was returned isn't in the result.
TEST(ContractENGINE006, ARetriedAttemptsOutputIsntInTheFinalOutput) {
    Cluster c;
    WorkerCall w(c);
    w.connect(registration("w1"));
    RemoteOptions o;
    o.url = "https://" + c.addr;
    o.ca_pem = testcert::localhostCert;
    o.token = std::string(ciToken);
    o.build_id = jolt::cache::NewBuildId();
    o.fingerprint_format_version = jolt::ident::FormatVersion;
    o.jolt_version = "0.1.0";
    o.answer_timeout = 2s;
    auto opened = RemoteBuild::Open(o);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RemoteBuild>>(opened)) << std::get<std::string>(opened);
    auto rb = std::move(std::get<std::unique_ptr<RemoteBuild>>(opened));

    struct Got {
        std::string data;
        bool err;
        std::string dir;
        bool operator==(const Got&) const = default;
    };
    gopp::sync::Mutex mu;
    std::vector<Got> got;
    auto id = rb->Submit(clusterJob(0)->Description, true, {}, false, [&](std::string_view data, bool err, const std::string& dir) {
        std::lock_guard g(mu);
        got.push_back({std::string(data), err, dir});
    });
    auto count = [&] {
        std::lock_guard g(mu);
        return got.size();
    };
    auto running = [&](const pb::Assign& a, const std::string& dir) {
        pb::WorkerEvent e;
        e.Running = make_ptr<pb::AttemptRunning>();
        e.Running->Attempt = a.Attempt;
        e.Running->Command = make_ptr<pb::CommandDetail>();
        e.Running->Command->WorkspaceDir = dir;
        EXPECT_FALSE(w.send(e));
    };
    auto output = [&](const pb::Assign& a, const std::string& data, bool err) {
        pb::WorkerEvent e;
        e.Output = make_ptr<pb::AttemptOutput>();
        e.Output->Attempt = a.Attempt;
        e.Output->Data = bytes(data);
        e.Output->Stderr = err;
        EXPECT_FALSE(w.send(e));
    };
    auto first = w.assigned(1);
    ASSERT_EQ(first.size(), 1u);
    running(first[0], "/w/one");
    output(first[0], "lost\n", false);
    ASSERT_TRUE(eventually([&] { return count() == 1; }));
    pb::WorkerEvent back;
    back.Returned = make_ptr<pb::AttemptReturned>();
    back.Returned->Attempt = first[0].Attempt;
    back.Returned->Cause = "the worker lost it";
    ASSERT_FALSE(w.send(back));
    auto second = w.assigned(1);
    ASSERT_EQ(second.size(), 1u);
    EXPECT_NE(second[0].Attempt->Attempt, first[0].Attempt->Attempt);
    running(second[0], "/w/two");
    output(second[0], "kept\n", false);
    output(second[0], "warn\n", true);
    ASSERT_TRUE(eventually([&] { return count() == 3; }));
    pb::WorkerEvent r;
    r.Result = make_ptr<pb::AttemptResult>();
    r.Result->Attempt = second[0].Attempt;
    r.Result->State = pb::JobState::FAILED;
    r.Result->Error = "x failed";
    ASSERT_FALSE(w.send(r));
    RemoteResult res = rb->Wait(id);
    EXPECT_EQ(res.state, pb::JobState::FAILED);
    EXPECT_EQ(res.output, (std::vector<jolt::sandbox::OutputPart>{{"kept\n", false}, {"warn\n", true}}));
    std::lock_guard g(mu);
    EXPECT_EQ(got, (std::vector<Got>{{"lost\n", false, "/w/one"}, {"kept\n", false, "/w/two"}, {"warn\n", true, "/w/two"}}));
}

// ---------------------------------------------------------------------------
// DIST-005 rule 23: derivations and input sources over the message limit
// travel in batches after the open, and from the scheduler to a worker in
// batches before the Assign.
// ---------------------------------------------------------------------------

namespace {

// A Nix environment whose derivations total mib MiB, in derivations of
// 4 MiB, with an input source; the local store path abc123-joltpkgs-host-tools
// is built from the first.
jolt::ident::NixEnvironment bigEnvironment(int mib) {
    jolt::ident::NixEnvironment e;
    e.closure = {{"abc123-joltpkgs-host-tools", 100, true, "00-joltpkgs-host-tools.drv"}, {"cccc-zlib", 70}};
    for (int k = 0; k < mib / 4; ++k) e.derivations.push_back({std::format("{:02}-joltpkgs-host-tools.drv", k), std::string(4u << 20, 'd')});
    jolt::ident::Digest o{};
    o.fill(7);
    e.sources = {{"7f2kq-tools", o, "sha256:x", 8, {}}};
    e.os = "linux";
    e.arch = "amd64";
    e.identity = jolt::ident::NixEnvironmentIdentity(e);
    return e;
}

// A job that needs the environment.
ptr<pb::ClusterJob> nixJob(std::uint64_t id, const jolt::ident::Digest& env) {
    auto j = clusterJob(id);
    j->Description->NixEnvironment = bytes(env);
    return j;
}

// The open of a build with an environment, as a raw ClientEvent.
pb::ClientEvent openWith(const std::string& build, const pb::NixEnvironment& env) {
    pb::ClientEvent e;
    e.Open = make_ptr<pb::OpenBuild>();
    e.Open->BuildId = bytes(build);
    e.Open->FingerprintFormatVersion = jolt::ident::FormatVersion;
    e.Open->JoltVersion = "0.1.0";
    e.Open->NixEnvironment = make_ptr<pb::NixEnvironment>(env);
    return e;
}

pb::ClientEvent batchEvent(const pb::NixDerivations& b) {
    pb::ClientEvent e;
    e.NixDerivations = make_ptr<pb::NixDerivations>(b);
    return e;
}

std::vector<pb::NixDerivations> batchesOf(const pb::NixEnvironment& env) {
    auto split = SplitNixDerivations(env, NixBatchLimit);
    EXPECT_TRUE((std::holds_alternative<std::vector<pb::NixDerivations>>(split)));
    if (auto* b = std::get_if<std::vector<pb::NixDerivations>>(&split)) return *b;
    return {};
}

}  // namespace

TEST(ContractDIST005, S23_ABatchBeforeTheOpenOrAfterTheFirstSubmitJobsEndsTheCallWithInvalidArgument) {
    Cluster c;
    auto env = ToWire(bigEnvironment(8));
    auto small = ToWire(bigEnvironment(4));
    // Before any OpenBuild.
    {
        ClientCall cl(c);
        ASSERT_FALSE(cl.send(batchEvent(batchesOf(small).front())));
        auto err = endOf(cl.s);
        EXPECT_EQ(codeOf(err), codes::InvalidArgument) << err;
        EXPECT_TRUE(contains(messageOf(err), "before any OpenBuild")) << messageOf(err);
    }
    // After the first SubmitJobs.
    {
        ClientCall cl(c);
        const std::string b = buildId('a');
        ASSERT_FALSE(cl.send(openWith(b, *WithoutNixDerivations(env))));
        ASSERT_TRUE(cl.recv()->Opened);
        ASSERT_FALSE(cl.submit({nixJob(1, bigEnvironment(8).identity)}));
        ASSERT_FALSE(cl.send(batchEvent(batchesOf(small).front())));
        auto err = endOf(cl.s);
        EXPECT_EQ(codeOf(err), codes::InvalidArgument) << err;
        EXPECT_TRUE(contains(messageOf(err), "after the build's first SubmitJobs")) << messageOf(err);
    }
    // After the open and before the first SubmitJobs: the scheduler adds
    // them to the build's environment, which has them all once the job
    // arrives.
    {
        ClientCall cl(c);
        const std::string b = buildId('b');
        ASSERT_FALSE(cl.send(openWith(b, *WithoutNixDerivations(env))));
        ASSERT_TRUE(cl.recv()->Opened);
        auto batches = batchesOf(env);
        ASSERT_GE(batches.size(), 1u);
        for (const auto& x : batches) ASSERT_FALSE(cl.send(batchEvent(x)));
        ASSERT_FALSE(cl.submit({nixJob(1, bigEnvironment(8).identity)}));
        EXPECT_TRUE(c.waitFor([&](Scheduler& s) { return s.StateOf(b, 1).has_value(); }));
        c.server->WithCore([&](Scheduler& s) {
            auto held = s.NixEnvironmentOf(b);
            ASSERT_TRUE(held);
            EXPECT_EQ(held->Derivations.size(), 2u);
            EXPECT_EQ(held->Sources.size(), 1u);
        });
    }
}

TEST(ContractDIST005, S23_TheSchedulerSendsAWorkerTheDerivationsInBatchesBeforeTheAssign) {
    Cluster c;
    WorkerCall w(c);
    auto reg = registration("w1");
    reg.Register->HasNix = true;
    w.connect(reg);
    const auto ident = bigEnvironment(40);
    auto env = ToWire(ident);
    ClientCall cl(c);
    const std::string b = buildId('n');
    ASSERT_FALSE(cl.send(openWith(b, *WithoutNixDerivations(env))));
    ASSERT_TRUE(cl.recv()->Opened);
    for (const auto& x : batchesOf(env)) ASSERT_FALSE(cl.send(batchEvent(x)));
    ASSERT_FALSE(cl.submit({nixJob(1, ident.identity), nixJob(2, ident.identity)}));
    // Batches, each below the limit, then the Assign without them.
    pb::NixEnvironment joined;
    int batches = 0;
    std::vector<pb::Assign> assigns;
    while (assigns.size() < 2) {
        auto [cmd, err] = w.s->Recv();
        ASSERT_FALSE(err) << err;
        EXPECT_LT(static_cast<std::size_t>(gopp::proto::Size(*cmd)), MaxMessageBytes);
        if (cmd->NixDerivations) {
            EXPECT_TRUE(assigns.empty()) << "a batch after the Assign";
            EXPECT_EQ(text(cmd->NixDerivations->Environment), raw(ident.identity));
            AddNixDerivations(joined, *cmd->NixDerivations->Batch);
            ++batches;
        }
        if (cmd->Assign) assigns.push_back(*cmd->Assign);
    }
    EXPECT_GE(batches, 3);
    ASSERT_EQ(joined.Derivations.size(), 10u);
    for (std::size_t k = 0; k < 10; ++k) EXPECT_EQ(std::string(joined.Derivations[k]->Name), ident.derivations[k].name);
    EXPECT_EQ(joined.Sources.size(), 1u);
    ASSERT_TRUE(assigns[0].NixEnvironment);
    EXPECT_EQ(assigns[0].NixEnvironment->Derivations.size(), 0u);
    EXPECT_EQ(assigns[0].NixEnvironment->Sources.size(), 0u);
    EXPECT_EQ(assigns[0].NixEnvironment->Closure.size(), 2u);
    // The worker's second job of the environment carries only its identity.
    EXPECT_FALSE(assigns[1].NixEnvironment);

}

TEST(ContractDIST005, S23_AnEnvironmentThatFitsGoesWithTheAssignWithoutBatches) {
    Cluster c;
    WorkerCall w(c);
    auto reg = registration("w1");
    reg.Register->HasNix = true;
    w.connect(reg);
    const auto ident = bigEnvironment(4);
    ClientCall cl(c);
    const std::string b = buildId('s');
    ASSERT_FALSE(cl.send(openWith(b, ToWire(ident))));
    ASSERT_TRUE(cl.recv()->Opened);
    ASSERT_FALSE(cl.submit({nixJob(1, ident.identity)}));
    for (;;) {
        auto [cmd, err] = w.s->Recv();
        ASSERT_FALSE(err) << err;
        EXPECT_FALSE(cmd->NixDerivations) << "a batch for an environment that fits";
        if (!cmd->Assign) continue;
        ASSERT_TRUE(cmd->Assign->NixEnvironment);
        EXPECT_EQ(cmd->Assign->NixEnvironment->Derivations.size(), 1u);
        EXPECT_EQ(cmd->Assign->NixEnvironment->Sources.size(), 1u);
        break;
    }
}

namespace {

// The real client (dist::RemoteBuild) opens a build with an environment of
// mib MiB of derivations against a scheduler, which then restarts on the
// same address. Whether each scheduler held them all once the job arrived;
// debug gets the client's debug lines.
bool derivationsReachEachScheduler(int mib, std::string& debug) {
    auto first = std::make_unique<Cluster>(SchedulerConfig{}, Scheduler::TreeSource{}, "127.0.0.1:0", true);
    const std::string addr = first->addr;
    auto lines = std::make_shared<std::pair<gopp::sync::Mutex, std::string>>();
    const auto env = bigEnvironment(mib);
    RemoteOptions o;
    o.url = "https://" + addr;
    o.ca_pem = testcert::localhostCert;
    o.token = std::string(ciToken);
    o.build_id = jolt::cache::NewBuildId();
    o.fingerprint_format_version = jolt::ident::FormatVersion;
    o.jolt_version = "0.1.0";
    o.nix_environment = std::make_shared<const jolt::ident::NixEnvironment>(env);
    o.backoff = {50ms, 100ms, 200ms, 400ms, 800ms, 800ms, 800ms, 800ms};
    o.answer_timeout = 5s;
    o.debug = [lines](const std::string& l) {
        std::lock_guard g(lines->first);
        lines->second += l + "\n";
    };
    const std::string b(reinterpret_cast<const char*>(o.build_id.data()), o.build_id.size());
    // Every derivation and source once the job is there: the job comes
    // after them.
    auto complete = [&](Scheduler& s) {
        if (!s.StateOf(b, 1)) return false;
        auto held = s.NixEnvironmentOf(b);
        EXPECT_TRUE(held);
        if (!held) return false;
        EXPECT_EQ(held->Derivations.size(), env.derivations.size());
        EXPECT_EQ(held->Sources.size(), env.sources.size());
        return held->Derivations.size() == env.derivations.size() && held->Sources.size() == env.sources.size();
    };
    bool reached = false;
    {
        auto opened = RemoteBuild::Open(o);
        if (!std::holds_alternative<std::unique_ptr<RemoteBuild>>(opened)) {
            debug = std::get<std::string>(opened);
            return false;
        }
        auto rb = std::move(std::get<std::unique_ptr<RemoteBuild>>(opened));
        auto job = nixJob(0, env.identity)->Description;
        auto id = rb->Submit(job, true);
        EXPECT_EQ(id, 1u);
        reached = first->waitFor(complete, 20s);
        first.reset();  // the scheduler stops; it comes back on the same address
        auto second = std::make_unique<Cluster>(SchedulerConfig{}, Scheduler::TreeSource{}, addr, true);
        reached = second->waitFor(complete, 20s) && reached;
    }
    std::lock_guard g(lines->first);
    debug = lines->second;
    return reached;
}

}  // namespace

// The client sends 40 MiB of derivations after the OpenBuild, in
// ClientEvent.nix_derivations batches below 16 MiB (a larger message would
// end the call with RESOURCE_EXHAUSTED), all before its first SubmitJobs
// (a batch after it would end the call with INVALID_ARGUMENT), and again
// after the OpenBuild of a resubmit.
TEST(ContractDIST005, S23_TheClientSendsDerivationsOverTheLimitInBatchesAfterTheOpenAndAgainAfterAResubmit) {
    std::string debug;
    EXPECT_TRUE(derivationsReachEachScheduler(40, debug)) << debug;
    EXPECT_TRUE(contains(debug, "the build's Nix environment doesn't fit in the open: its 10 derivations and 1 input sources follow it in 4 batches"))
        << debug;
    EXPECT_TRUE(contains(debug, "resubmitting")) << debug;
}

// Derivations that fit go in the open, without batches.
TEST(ContractDIST005, S23_DerivationsThatFitGoInTheOpen) {
    std::string debug;
    EXPECT_TRUE(derivationsReachEachScheduler(4, debug)) << debug;
    EXPECT_FALSE(contains(debug, "doesn't fit in the open")) << debug;
}
