// jolt cluster (DIST-008): init, serve, join, join-string, tokens, revoke
// and ls, in process, with the cluster's scheduler and shared cache on
// loopback ports over TLS 1.3, real token stores, and machines that join
// with configuration directories of their own. The builds of joined
// machines are tests/acceptance/cluster_join_test.cpp's.
#include "cache/testserver.hpp"
#include "cli/cluster.hpp"
#include "cli/main.hpp"
#include "dist/cluster.hpp"
#include "dist/serve.hpp"
#include "sandbox/workspace.hpp"
#include "engine/client_config.hpp"
#include "sec/client.hpp"
#include "sec/join.hpp"
#include "sec/token.hpp"

#include "cache_grpc.pb.hpp"
#include "scheduler_grpc.pb.hpp"
#include "util/clock.hpp"

#include <gopp/bytes.hpp>
#include <gopp/context.hpp>
#include <gopp/crypto/ecdsa.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/crypto/x509.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/encoding/pem.hpp>
#include <gopp/grpc.hpp>
#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <format>
#include <map>
#include <sstream>

using namespace std::chrono_literals;
using gopp::make_chan;
using gopp::make_ptr;
using gopp::ptr;
using jolt::sec::Role;
namespace os = gopp::os;
namespace filepath = gopp::filepath;
namespace grpc = gopp::grpc;
namespace codes = gopp::grpc::codes;
namespace context = gopp::context;
namespace tls = gopp::tls;
namespace x509 = gopp::x509;
namespace pb = jolt::scheduler::v1;
namespace cli = jolt::cli;
namespace dist = jolt::dist;

namespace {

bool contains(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

std::string join(std::initializer_list<std::string_view> parts) {
    std::string out;
    for (auto p : parts) out = out.empty() ? std::string(p) : filepath::Join(out, p).str();
    return out;
}

std::string readFile(const std::string& p) {
    auto [data, err] = os::ReadFile(p);
    return err ? std::string() : std::string(gopp::asStringView(data));
}
bool exists(const std::string& p) { return !os::Stat(p).second; }
std::uint32_t perm(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    return err ? ~0u : static_cast<std::uint32_t>(fi->Mode().Perm());
}

// Lines written by fibers.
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
    bool waitFor(std::string_view part, std::chrono::milliseconds limit = 20s) {
        auto end = jolt::util::SteadyClock::now() + limit;
        while (jolt::util::SteadyClock::now() < end) {
            if (contains(all(), part)) return true;
            gopp::time::Sleep(20ms);
        }
        return contains(all(), part);
    }
};

int portOf(const std::string& addr) { return std::stoi(addr.substr(addr.rfind(':') + 1)); }

// The certificates a server presents to a TLS 1.3 handshake at addr.
std::vector<ptr<x509::Certificate>> presented(const std::string& addr) {
    std::vector<ptr<x509::Certificate>> out;
    tls::Config cfg;
    cfg.MinVersion = tls::VersionTLS13;
    cfg.NextProtos = {gopp::string("h2")};
    cfg.InsecureSkipVerify = true;
    cfg.VerifyPeerCertificate = [&out](const std::vector<gopp::slice<gopp::byte>>& raw, const std::vector<std::vector<gopp::slice<gopp::byte>>>&) {
        for (const auto& der : raw) {
            auto [c, err] = x509::ParseCertificate(der);
            if (!err) out.push_back(c);
        }
        return gopp::error();
    };
    auto [conn, err] = gopp::net::Dial("tcp", addr);
    if (err) return out;
    auto t = tls::Client(conn, cfg);
    (void)t->Handshake();
    t->Close();
    return out;
}

ptr<x509::Certificate> certOf(const std::string& pemFile) {
    auto [block, rest] = gopp::pem::Decode(readFile(pemFile));
    (void)rest;
    if (!block) return nullptr;
    auto [c, err] = x509::ParseCertificate(block->Bytes);
    return err ? nullptr : c;
}

bool hasName(const x509::Certificate& c, std::string_view name) {
    for (const auto& d : c.DNSNames) {
        if (d.view() == name) return true;
    }
    auto ip = gopp::net::ParseIP(name);
    for (const auto& i : c.IPAddresses) {
        if (ip.size() && i.Equal(ip)) return true;
    }
    return false;
}

gopp::slice<gopp::byte> bytes(std::string_view s) { return gopp::slice<gopp::byte>::of(gopp::as_bytes(s)); }

// A build opened on the scheduler at addr with token, kept open.
struct OpenedBuild {
    ptr<grpc::ClientConn> cc;
    ptr<grpc::BidiStreamingClient<pb::ClientEvent, pb::BuildEvent>> stream;
    context::CancelFunc cancel;
    codes::Code code = codes::Unknown;
    std::string message;  // of an error
    ~OpenedBuild() {
        if (cancel) cancel();
        if (cc) cc->Close();
    }
};

std::unique_ptr<OpenedBuild> openBuild(const std::string& addr, const std::string& token, const std::string& caPem) {
    auto b = std::make_unique<OpenedBuild>();
    tls::Config cfg;
    cfg.RootCAs = x509::NewCertPool();
    cfg.RootCAs->AppendCertsFromPEM(caPem);
    auto [cc, err] = grpc::NewClient(addr, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(cfg))});
    if (err) return b;
    b->cc = cc;
    auto [ctx, cancel] = context::WithTimeout(context::Background(), 30s);
    b->cancel = cancel;
    ctx = grpc::metadata::AppendToOutgoingContext(ctx, {"authorization", "Bearer " + token});
    auto [stream, serr] = pb::NewBuildsClient(cc)->Build(ctx);
    if (serr) return b;
    b->stream = stream;
    pb::ClientEvent open;
    open.Seq = 1;
    open.Open = make_ptr<pb::OpenBuild>();
    static std::atomic<int> next{0};
    open.Open->BuildId = bytes(std::format("dist008-build-{:02}", next++ % 100).substr(0, 16));
    open.Open->FingerprintFormatVersion = jolt::ident::FormatVersion;
    stream->Send(open);
    auto [e, rerr] = stream->Recv();
    b->code = rerr ? grpc::status::Convert(rerr)->Code() : (e->Opened ? codes::OK : codes::Unknown);
    if (rerr) b->message = grpc::status::Convert(rerr)->Message().str();
    return b;
}

codes::Code buildCode(const std::string& addr, const std::string& token, const std::string& caPem) { return openBuild(addr, token, caPem)->code; }

// A call of the shared cache with token, a read (Lookup) or a write
// (AddIncludeRecords): its status code.
codes::Code cacheCode(const std::string& addr, const std::string& token, const std::string& caPem, bool write = false) {
    tls::Config cfg;
    cfg.RootCAs = x509::NewCertPool();
    cfg.RootCAs->AppendCertsFromPEM(caPem);
    auto [cc, err] = grpc::NewClient(addr, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(cfg))});
    if (err) return codes::Unknown;
    auto [ctx, cancel] = context::WithTimeout(context::Background(), 30s);
    ctx = grpc::metadata::AppendToOutgoingContext(ctx, {"authorization", "Bearer " + token});
    gopp::error cerr;
    if (write) {
        jolt::cache::v1::AddIncludeRecordsRequest req;
        cerr = jolt::cache::v1::NewCacheClient(cc)->AddIncludeRecords(ctx, req).second;
    } else {
        jolt::cache::v1::LookupRequest req;
        req.BuildId = bytes(std::string(16, 'b'));
        cerr = jolt::cache::v1::NewCacheClient(cc)->Lookup(ctx, req).second;
    }
    cancel();
    cc->Close();
    return cerr ? grpc::status::Convert(cerr)->Code() : codes::OK;
}

// A worker that jolt cluster join started, running in a fiber.
struct JoinedWorker {
    std::string id;
    std::shared_ptr<LogLines> out = std::make_shared<LogLines>(), err = std::make_shared<LogLines>();
    gopp::chan<gopp::os::Signal> signals = make_chan<gopp::os::Signal>(4);
    gopp::chan<int> code = make_chan<int>(1);
    bool running = false;
    int exit = -1;
};

struct Joined {
    int code = -1;
    std::string out, err;
};

class DIST008 : public ::testing::Test {
protected:
    std::string base;
    int schedulerPort = 0, cachePort = 0;
    // jolt cluster init or serve, run in a fiber.
    std::shared_ptr<LogLines> out, log;
    gopp::chan<gopp::os::Signal> signals;
    gopp::chan<int> code;
    bool running = false;
    int exitCode = -1;
    std::vector<std::shared_ptr<JoinedWorker>> workers;

    void SetUp() override {
        JOLT_SKIP_WITHOUT_SHARED_CACHE();
        std::string home(os::Getenv("HOME").view());
        base = join({home.empty() ? std::string(os::TempDir().view()) : home, ".cache", "jolt-tests",
                     std::format("dist008-{}-{}", os::Getpid(), ::testing::UnitTest::GetInstance()->current_test_info()->name())});
        (void)os::RemoveAll(base);
        ASSERT_FALSE(os::MkdirAll(base, 0700));
        schedulerPort = portOf(jolt::testing::FreeAddr());
        cachePort = portOf(jolt::testing::FreeAddr());
    }

    void TearDown() override {
        for (auto& w : workers) stopWorker(*w);
        workers.clear();
        stop();
        if (!base.empty()) (void)os::RemoveAll(base);
    }

    std::string dir() const { return join({base, "srv", "jolt"}); }
    std::string schedulerAddr() const { return std::format("127.0.0.1:{}", schedulerPort); }
    std::string cacheAddr() const { return std::format("127.0.0.1:{}", cachePort); }

    cli::ClusterOptions options() const {
        cli::ClusterOptions o;
        o.dir = dir();
        o.goos = "linux";
        o.advertise_addr = "127.0.0.1";
        o.scheduler_port = schedulerPort;
        o.cache_port = cachePort;
        o.hostname = [] { return std::string("build1"); };
        o.addresses = [] { return std::vector<std::string>{"127.0.0.1"}; };
        // Independent of the test machine's free space (CACHE-002 rule 15).
        o.cache_settings = [](jolt::cache::ServerConfig& c) { c.min_free = 0; };
        o.scheduler_settings = [](dist::SchedulerConfig& c) { c.heartbeat_interval = 1s; };
        return o;
    }

    // Runs jolt cluster init (or serve); true once it is ready, false if
    // it exited first, with its code in exitCode.
    //
    // The fixture's ports were free when it picked them, and another
    // program, a test suite that runs beside this one, may take one before
    // the servers listen on them. A cluster that jolt cluster init was to
    // set up anew on those ports, and whose server couldn't listen for
    // that reason, is set up again on other ports, a few times at most.
    bool start(cli::ClusterOptions o, bool init = true) {
        const bool anew = init && !exists(o.dir) && o.scheduler_port == schedulerPort && o.cache_port == cachePort;
        for (int attempt = 0;; ++attempt) {
            if (startOnce(o, init)) return true;
            if (!anew || attempt == 3 || log->all().find("address already in use") == std::string::npos) return false;
            (void)os::RemoveAll(o.dir);
            o.scheduler_port = schedulerPort = portOf(jolt::testing::FreeAddr());
            o.cache_port = cachePort = portOf(jolt::testing::FreeAddr());
        }
    }

    bool startOnce(cli::ClusterOptions o, bool init) {
        out = std::make_shared<LogLines>();
        log = std::make_shared<LogLines>();
        signals = make_chan<gopp::os::Signal>(4);
        code = make_chan<int>(1);
        o.signals = signals;
        auto ready = make_chan<bool>(1);
        o.on_ready = [ready](const dist::ClusterInfo&) { ready.send(true); };
        auto outp = out, logp = log;
        auto c = code;
        gopp::go([o, outp, logp, c, init] { c.send(init ? cli::ClusterInit(o, *outp, *logp) : cli::ClusterServe(o, *logp)); });
        running = false;
        exitCode = -1;
        gopp::select(gopp::recv(ready, [&](bool) { running = true; }), gopp::recv(code, [&](int x) { exitCode = x; }));
        return running;
    }

    // Asks it to stop, as SIGTERM does; its exit code.
    int stop() {
        if (!running) return exitCode;
        running = false;
        signals.send(gopp::os::Interrupt);
        exitCode = code.recv();
        return exitCode;
    }

    // The join string init printed for role: the line after "<role>:".
    std::string printed(Role role) const {
        std::istringstream in(out->all());
        std::string line, want = std::string(jolt::sec::RoleName(role)) + ":";
        while (std::getline(in, line)) {
            if (line == want && std::getline(in, line)) return line;
        }
        return {};
    }

    std::string configDir(const std::string& machine) const { return join({base, machine, "config"}); }
    std::string workerConf(const std::string& machine) const { return join({base, machine, "etc", "worker.conf"}); }

    cli::ClusterJoinOptions joinOptions(const std::string& machine) const {
        cli::ClusterJoinOptions o;
        o.config_dir = configDir(machine);
        o.config = workerConf(machine);
        o.env_token = std::optional<std::string>{};
        o.hostname = [machine] { return machine; };
        o.sandbox_unavailable = [] { return std::optional<std::string>{}; };
        o.timeout = 10s;
        return o;
    }

    // jolt cluster join with joinString on standard input.
    Joined joinWith(const std::string& joinString, cli::ClusterJoinOptions o) {
        std::istringstream in(joinString + "\n");
        o.in = &in;
        LogLines jo, je;
        Joined r;
        r.code = cli::ClusterJoin(o, jo, je);
        r.out = jo.all();
        r.err = je.all();
        return r;
    }
    Joined joinAs(const std::string& machine, const std::string& joinString, bool force = false) {
        auto o = joinOptions(machine);
        o.force = force;
        return joinWith(joinString, o);
    }

    std::string tokenOf(const std::string& machine) const {
        std::string t = readFile(join({configDir(machine), "token"}));
        while (!t.empty() && t.back() == '\n') t.pop_back();
        return t;
    }
    std::string caOf(const std::string& machine) const { return readFile(join({configDir(machine), "ca.pem"})); }

    // jolt cluster join with a worker join string, which then runs the
    // worker: returns once it has registered, or has exited.
    // With account, worker.conf goes where that user's goes by default.
    std::shared_ptr<JoinedWorker> joinWorker(const std::string& id, const std::string& joinString,
                                             std::optional<dist::Account> account = std::nullopt) {
        auto w = std::make_shared<JoinedWorker>();
        w->id = id;
        auto o = joinOptions(id);
        if (account) {
            o.config = std::nullopt;
            o.account = account;
        }
        (void)os::MkdirAll(join({base, id, "empty"}), 0700);
        o.worker.path = join({base, id, "empty"});  // no toolchain to detect
        o.worker.env_token = std::optional<std::string>{};
        o.worker.id = id;
        o.worker.cache_dir = join({base, id, "cache"});
        o.worker.cpu_slots_dir = join({base, "cpus"});
        o.worker.device_locks_dir = join({base, "locks"});
        o.worker.kvm_device = join({base, id, "no-kvm"});
        o.worker.binfmt_dir = join({base, id, "no-binfmt"});
        o.worker.has_nix = false;
        o.worker.sandbox_unavailable = [] { return std::optional<std::string>{}; };
        o.worker.backoff = {100ms};
        o.worker.signals = w->signals;
        gopp::go([o, w, joinString] {
            std::istringstream in(joinString + "\n");
            auto oo = o;
            oo.in = &in;
            w->code.send(cli::ClusterJoin(oo, *w->out, *w->err));
        });
        auto end = jolt::util::SteadyClock::now() + 30s;
        while (jolt::util::SteadyClock::now() < end) {
            if (contains(w->err->all(), "registered with the scheduler")) {
                w->running = true;
                break;
            }
            bool exited = false;
            gopp::select(gopp::recv(w->code, [&](int c) {
                             w->exit = c;
                             exited = true;
                         }),
                         gopp::recv(gopp::time::After(20 * gopp::time::Millisecond), [](gopp::time::Time) {}));
            if (exited) break;
        }
        if (w->running) workers.push_back(w);
        return w;
    }

    void stopWorker(JoinedWorker& w) {
        if (!w.running) return;
        w.running = false;
        w.signals.send(gopp::os::Interrupt);
        w.signals.send(gopp::os::Interrupt);
        w.exit = w.code.recv();
    }

    std::string tokens() {
        LogLines o, e;
        EXPECT_EQ(cli::ClusterTokens(options(), o, e), 0) << e.all();
        return o.all();
    }
    // jolt cluster ls on machine, with its client.conf and token file.
    cli::ClusterLsOptions lsOptions(const std::string& machine) const {
        cli::ClusterLsOptions o;
        o.client_config = join({configDir(machine), "client.conf"});
        o.token = jolt::sec::TokenSource{std::nullopt, join({configDir(machine), "token"})};
        o.timeout = 10s;
        return o;
    }
    std::string ls(const std::string& machine, int* c = nullptr) {
        LogLines o, e;
        int x = cli::ClusterLs(lsOptions(machine), o, e);
        if (c) *c = x;
        return o.all() + e.all();
    }
    // The ops machine, joined with the inspect join string.
    void joinOps() {
        auto info = std::get<dist::ClusterInfo>(dist::LoadCluster(dir()));
        auto r = joinAs("ops", std::get<std::string>(dist::JoinStringOf(info, Role::inspect)));
        ASSERT_EQ(r.code, 0) << r.err;
    }
    // The id that jolt cluster tokens lists for machine.
    std::string tokenIdOf(const std::string& machine) {
        std::istringstream in(tokens());
        std::string id, role, m;
        std::string line;
        while (std::getline(in, line)) {
            std::istringstream l(line);
            l >> id >> role >> m;
            if (m == machine) return id;
        }
        return {};
    }

    // Every file of the cluster directory and its content.
    std::map<std::string, std::string> snapshot() {
        std::map<std::string, std::string> files;
        std::vector<std::string> dirs{dir()};
        while (!dirs.empty()) {
            std::string d = dirs.back();
            dirs.pop_back();
            auto [entries, err] = os::ReadDir(d);
            for (const auto& e : entries) {
                std::string p = join({d, e->Name().view()});
                if (e->IsDir()) dirs.push_back(p);
                else files[p] = readFile(p);
            }
        }
        return files;
    }
};

}  // namespace

TEST_F(DIST008, S01_InitCreatesTheClusterPrintsFourJoinStringsAndServes) {
    auto o = options();
    o.advertise_addr.reset();
    o.addresses = [] { return std::vector<std::string>{"10.0.0.5"}; };
    ASSERT_TRUE(start(o)) << log->all();

    // The directory, readable and writable only by its user (rule 1).
    EXPECT_EQ(perm(dir()), 0700u);
    dist::ClusterFiles f{dir()};
    for (const auto& p : {f.CaCert(), f.ServerCert(), f.SchedulerConf(), f.CacheConf()}) EXPECT_TRUE(exists(p)) << p;
    for (const auto& p : {f.CaKey(), f.ServerKey(), f.SchedulerTokens(), f.CacheTokens(), f.Secret(Role::developer), f.Secret(Role::ci),
                          f.Secret(Role::worker), f.Secret(Role::inspect)}) {
        EXPECT_EQ(perm(p), 0600u) << p;
    }
    // A CA, ECDSA P-256 for 10 years, and a server certificate from it for
    // 10.0.0.5 and build1, for 1 year (rule 2).
    auto ca = certOf(f.CaCert());
    auto server = certOf(f.ServerCert());
    ASSERT_TRUE(ca && server);
    EXPECT_TRUE(ca->IsCA);
    EXPECT_EQ(ca->PublicKeyAlgorithm, x509::ECDSA);
    auto caKey = gopp::dynamic_pointer_cast<gopp::ecdsa::PublicKey>(ca->PublicKey);
    ASSERT_TRUE(caKey);
    EXPECT_EQ(caKey->Curve->Params().Name.view(), "P-256");
    auto years = [](const x509::Certificate& c) { return c.NotAfter.Sub(c.NotBefore).Hours() / 24 / 365; };
    EXPECT_NEAR(years(*ca), 10, 0.02);
    EXPECT_NEAR(years(*server), 1, 0.01);
    EXPECT_TRUE(hasName(*server, "10.0.0.5"));
    EXPECT_TRUE(hasName(*server, "build1"));
    EXPECT_FALSE(server->CheckSignatureFrom(*ca));
    // The configuration files name what is in the directory.
    EXPECT_TRUE(contains(readFile(f.SchedulerConf()), "certificate = \"server.pem\"")) << readFile(f.SchedulerConf());
    EXPECT_TRUE(contains(readFile(f.CacheConf()), "storage     = \"cache\"")) << readFile(f.CacheConf());

    // A join string per role, each after its role's name, and how to join.
    std::string printedOut = out->all();
    for (Role r : {Role::developer, Role::ci, Role::worker, Role::inspect}) {
        std::string j = printed(r);
        EXPECT_TRUE(j.starts_with("jolt_join_")) << printedOut;
        auto parsed = jolt::sec::ParseJoinString(j);
        ASSERT_TRUE(std::holds_alternative<jolt::sec::JoinString>(parsed));
        EXPECT_EQ(std::get<jolt::sec::JoinString>(parsed).role, r);
        EXPECT_EQ(std::get<jolt::sec::JoinString>(parsed).scheduler_url, std::format("https://10.0.0.5:{}", schedulerPort));
    }
    EXPECT_TRUE(contains(printedOut, "jolt cluster join")) << printedOut;
    EXPECT_TRUE(contains(printedOut, "standard input")) << printedOut;
    // Ready, at the advertise address with both ports.
    EXPECT_TRUE(log->waitFor(std::format("ready at 10.0.0.5: the scheduler on port {}, the shared cache on port {}", schedulerPort, cachePort)))
        << log->all();
    EXPECT_EQ(stop(), 0) << log->all();
}

TEST_F(DIST008, S01_TheDefaultPortsAre9091And9090) {
    dist::ClusterInitOptions o;
    o.dir = dir();
    o.advertise_addr = "10.0.0.5";
    o.hostname = [] { return std::string("build1"); };
    auto r = dist::InitCluster(o);
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(r)) << std::get<dist::ClusterInitError>(r).message;
    const auto& c = std::get<dist::ClusterInitResult>(r).cluster;
    EXPECT_EQ(c.SchedulerUrl(), "https://10.0.0.5:9091");
    EXPECT_EQ(c.CacheUrl(), "https://10.0.0.5:9090");
    EXPECT_TRUE(contains(readFile(c.files.SchedulerConf()), "listen      = \":9091\""));
    EXPECT_TRUE(contains(readFile(c.files.CacheConf()), "listen      = \":9090\""));
}

TEST_F(DIST008, S02_InitRefusesADirectoryThatAlreadyHoldsACluster) {
    ASSERT_TRUE(start(options())) << log->all();
    ASSERT_EQ(stop(), 0);
    auto before = snapshot();
    ASSERT_FALSE(start(options()));
    EXPECT_NE(exitCode, 0);
    std::string err = log->all();
    EXPECT_TRUE(contains(err, dir())) << err;
    EXPECT_TRUE(contains(err, "jolt cluster serve")) << err;
    EXPECT_EQ(snapshot(), before);
}

TEST_F(DIST008, S03_InitOnAMachineWithTwoAddressesNeedsAdvertiseAddr) {
    auto o = options();
    o.advertise_addr.reset();
    o.addresses = [] { return std::vector<std::string>{"10.0.0.5", "192.168.1.20"}; };
    ASSERT_FALSE(start(o));
    EXPECT_EQ(exitCode, 2);
    std::string err = log->all();
    EXPECT_TRUE(contains(err, "10.0.0.5")) << err;
    EXPECT_TRUE(contains(err, "192.168.1.20")) << err;
    EXPECT_TRUE(contains(err, "--advertise-addr")) << err;
    EXPECT_FALSE(exists(dir()));
}

// The decision of rule 1, on this Linux machine: a macOS or Windows one
// gets exit code 2 from init and serve.
TEST_F(DIST008, S04_InitAndServeRunOnlyOnLinux) {
    for (std::string goos : {"darwin", "windows"}) {
        auto o = options();
        o.goos = goos;
        LogLines o1, e1, e2;
        EXPECT_EQ(cli::ClusterInit(o, o1, e1), 2);
        EXPECT_TRUE(contains(e1.all(), "the cluster's servers run only on Linux")) << e1.all();
        EXPECT_EQ(cli::ClusterServe(o, e2), 2);
        EXPECT_TRUE(contains(e2.all(), "the cluster's servers run only on Linux")) << e2.all();
        EXPECT_FALSE(exists(dir()));
    }
}

TEST_F(DIST008, S05_ADeveloperMachineJoins) {
    ASSERT_TRUE(start(options())) << log->all();
    std::string js = printed(Role::developer);
    auto r = joinAs("laptop", js);
    ASSERT_EQ(r.code, 0) << r.err;

    const std::string tokenFile = join({configDir("laptop"), "token"});
    const std::string caFile = join({configDir("laptop"), "ca.pem"});
    const std::string clientFile = join({configDir("laptop"), "client.conf"});
    EXPECT_EQ(perm(tokenFile), 0600u);
    EXPECT_TRUE(jolt::sec::IsToken(tokenOf("laptop")));
    EXPECT_EQ(caOf("laptop"), readFile(dist::ClusterFiles{dir()}.CaCert()));
    auto conf = jolt::engine::LoadClientConfig(clientFile);
    ASSERT_TRUE(std::holds_alternative<jolt::engine::ClientConfig>(conf)) << std::get<std::string>(conf);
    const auto& c = std::get<jolt::engine::ClientConfig>(conf);
    EXPECT_EQ(c.scheduler_url, std::optional<std::string>("https://" + schedulerAddr()));
    EXPECT_EQ(c.cache_url, std::optional<std::string>("https://" + cacheAddr()));
    EXPECT_EQ(c.ca, std::optional<std::string>(caFile));
    // The output names the files, never the token or the join string.
    for (const auto& p : {tokenFile, caFile, clientFile}) EXPECT_TRUE(contains(r.out, p)) << r.out;
    EXPECT_FALSE(contains(r.out + r.err, tokenOf("laptop")));
    EXPECT_FALSE(contains(r.out + r.err, js));
    // The token is valid on both servers.
    EXPECT_EQ(buildCode(schedulerAddr(), tokenOf("laptop"), caOf("laptop")), codes::OK);
    EXPECT_NE(cacheCode(cacheAddr(), tokenOf("laptop"), caOf("laptop")), codes::Unauthenticated);
}

TEST_F(DIST008, S05_JoinWarnsThatJOLT_TOKENTakesPrecedence) {
    ASSERT_TRUE(start(options())) << log->all();
    auto o = joinOptions("laptop");
    o.env_token = std::optional<std::string>("jolt_somethingelse");
    auto r = joinWith(printed(Role::ci), o);
    ASSERT_EQ(r.code, 0) << r.err;
    EXPECT_TRUE(contains(r.err, "JOLT_TOKEN is set and takes precedence over the token file")) << r.err;
    EXPECT_FALSE(contains(r.err, "jolt_somethingelse"));
}

TEST_F(DIST008, S06_AWorkerJoinsAndRegisters) {
    ASSERT_TRUE(start(options())) << log->all();
    auto w = joinWorker("w1", printed(Role::worker));
    ASSERT_TRUE(w->running) << w->err->all();
    std::string conf = readFile(workerConf("w1"));
    EXPECT_TRUE(contains(conf, std::format("scheduler  = \"https://{}\"", schedulerAddr()))) << conf;
    EXPECT_TRUE(contains(conf, std::format("cache      = \"https://{}\"", cacheAddr()))) << conf;
    EXPECT_TRUE(contains(conf, "ca         = \"ca.pem\"")) << conf;
    EXPECT_TRUE(contains(conf, "token_file = \"token\"")) << conf;
    std::string etc = join({base, "w1", "etc"});
    EXPECT_EQ(perm(join({etc, "token"})), 0600u);
    EXPECT_EQ(readFile(join({etc, "ca.pem"})), readFile(dist::ClusterFiles{dir()}.CaCert()));
    EXPECT_TRUE(log->waitFor("scheduler: ")) << log->all();
    EXPECT_TRUE(log->waitFor("worker w1 registered")) << log->all();
    EXPECT_TRUE(contains(w->out->all(), workerConf("w1"))) << w->out->all();
}

// A regular user's cluster is in their state directory, and the commands
// that take --dir find it there without one.
TEST_F(DIST008, S26_ARegularUserSetsUpAClusterWithoutRoot) {
    if (os::Geteuid() == 0 || dist::CanWriteDir(std::string(dist::SystemClusterDir))) {
        GTEST_SKIP() << "this user can write " << dist::SystemClusterDir << ", so it is the default";
    }
    auto [saved, was] = os::LookupEnv("XDG_STATE_HOME");
    os::Setenv("XDG_STATE_HOME", join({base, "state"}));
    auto o = options();
    o.dir = dist::DefaultClusterDir();
    EXPECT_EQ(o.dir, join({base, "state", "jolt", "cluster"}));
    LogLines none, noneErr;
    EXPECT_EQ(cli::Main({"cluster", "tokens"}, base, none, noneErr), 1);
    EXPECT_TRUE(contains(noneErr.all(), o.dir + " holds no cluster")) << noneErr.all();
    bool started = start(o);
    LogLines listed, err;
    int c = cli::Main({"cluster", "tokens"}, base, listed, err);
    if (was) os::Setenv("XDG_STATE_HOME", saved);
    else os::Unsetenv("XDG_STATE_HOME");
    ASSERT_TRUE(started) << log->all();
    EXPECT_EQ(c, 0) << err.all();
    EXPECT_EQ(perm(o.dir), 0700u);
    EXPECT_TRUE(contains(log->all(), "set up the cluster in " + o.dir)) << log->all();
}

// The worker of a user who is a developer too has a directory of its own.
TEST_F(DIST008, S28_ARegularUsersWorkerJoinsWithoutReplacingTheirDeveloperConfiguration) {
    ASSERT_TRUE(start(options())) << log->all();
    dist::Account ada;
    ada.config_home = join({base, "ada"});
    ada.can_write = [](const std::string&) { return false; };
    ada.exists = exists;
    std::string config = join({ada.config_home, "jolt"});
    auto d = joinOptions("ada");
    d.config_dir = config;
    auto r = joinWith(printed(Role::developer), d);
    ASSERT_EQ(r.code, 0) << r.err;
    std::map<std::string, std::string> before;
    for (const char* f : {"token", "ca.pem", "client.conf"}) before[f] = readFile(join({config, f}));

    auto w = joinWorker("w1", printed(Role::worker), ada);
    ASSERT_TRUE(w->running) << w->err->all();
    EXPECT_TRUE(log->waitFor("worker w1 registered")) << log->all();
    for (const char* f : {"worker.conf", "token", "ca.pem"}) EXPECT_TRUE(exists(join({config, "worker", f}))) << f;
    for (const auto& [f, data] : before) EXPECT_EQ(readFile(join({config, f})), data) << f;
}

// A worker.conf that can't be written is found before a token is made.
TEST_F(DIST008, AWorkerThatCantWriteItsConfigurationIsntEnrolled) {
    if (os::Geteuid() == 0) GTEST_SKIP() << "root can write every directory";
    ASSERT_TRUE(start(options())) << log->all();
    std::string closed = join({base, "closed"});
    ASSERT_FALSE(os::MkdirAll(closed, 0500));
    auto o = joinOptions("w1");
    o.config = join({closed, "jolt", "worker.conf"});
    auto r = joinWith(printed(Role::worker), o);
    EXPECT_EQ(r.code, 1);
    EXPECT_TRUE(contains(r.err, *o.config)) << r.err;
    EXPECT_TRUE(contains(r.err, "--config")) << r.err;
    EXPECT_FALSE(contains(tokens(), "w1")) << tokens();
}

// A directory init may not create: the error says how to choose another.
TEST_F(DIST008, InitInADirectoryItMayNotCreateNamesDir) {
    if (os::Geteuid() == 0) GTEST_SKIP() << "root can write every directory";
    std::string closed = join({base, "closed"});
    ASSERT_FALSE(os::MkdirAll(closed, 0500));
    auto o = options();
    o.dir = join({closed, "cluster"});
    EXPECT_FALSE(start(o));
    EXPECT_EQ(exitCode, 1);
    EXPECT_TRUE(contains(log->all(), o.dir)) << log->all();
    EXPECT_TRUE(contains(log->all(), "choose another directory with --dir")) << log->all();
}

TEST_F(DIST008, S07_AJoinStringGivenAsAnArgumentIsRefusedAndNotRepeated) {
    LogLines o, e;
    EXPECT_EQ(jolt::cli::Main({"cluster", "join", "jolt_join_AbC123"}, base, o, e), 2);
    std::string all = o.all() + e.all();
    EXPECT_TRUE(contains(all, "read from standard input")) << all;
    EXPECT_FALSE(contains(all, "AbC123")) << all;

    auto jo = joinOptions("laptop");
    jo.args = {"jolt_join_AbC123"};
    auto r = joinWith("", jo);
    EXPECT_EQ(r.code, 2);
    EXPECT_FALSE(contains(r.out + r.err, "AbC123"));
    EXPECT_FALSE(exists(configDir("laptop")));
}

TEST_F(DIST008, S08_AMalformedJoinStringIsRefusedBeforeAnythingIsContacted) {
    auto r = joinAs("laptop", "jolt_join_not-base64!");
    EXPECT_EQ(r.code, 2);
    EXPECT_TRUE(contains(r.err, "isn't well-formed")) << r.err;
    EXPECT_FALSE(contains(r.err, "not-base64")) << r.err;
    EXPECT_FALSE(exists(configDir("laptop")));
    EXPECT_FALSE(exists(workerConf("laptop")));
}

TEST_F(DIST008, S09_AServerWhoseCADoesntMatchTheJoinStringIsRefused) {
    // The server at the url serves the cluster of another CA.
    ASSERT_TRUE(start(options())) << log->all();
    dist::ClusterInitOptions other;
    other.dir = join({base, "other"});
    other.advertise_addr = "127.0.0.1";
    other.scheduler_port = schedulerPort;
    other.cache_port = cachePort;
    auto made = dist::InitCluster(other);
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(made));
    auto js = dist::JoinStringOf(std::get<dist::ClusterInitResult>(made).cluster, Role::developer);
    ASSERT_TRUE(std::holds_alternative<std::string>(js));
    const std::string before = readFile(dist::ClusterFiles{dir()}.SchedulerTokens());

    auto r = joinAs("laptop", std::get<std::string>(js));
    EXPECT_NE(r.code, 0);
    EXPECT_TRUE(contains(r.err, "https://" + schedulerAddr())) << r.err;
    EXPECT_TRUE(contains(r.err, "its CA doesn't match the join string")) << r.err;
    // Nothing was sent: the cluster logged no enrollment and made no token.
    gopp::time::Sleep(100ms);
    EXPECT_FALSE(contains(log->all(), "enroll")) << log->all();
    EXPECT_EQ(readFile(dist::ClusterFiles{dir()}.SchedulerTokens()), before);
    EXPECT_FALSE(exists(configDir("laptop")));
}

TEST_F(DIST008, S09_AServerCertificateForAnotherHostIsRefused) {
    // The cluster's certificate is for 127.0.0.1 and build1, the url's host
    // is localhost.
    ASSERT_TRUE(start(options())) << log->all();
    auto j = std::get<jolt::sec::JoinString>(jolt::sec::ParseJoinString(printed(Role::developer)));
    j.scheduler_url = std::format("https://localhost:{}", schedulerPort);
    auto r = joinAs("laptop", jolt::sec::EncodeJoinString(j));
    EXPECT_NE(r.code, 0);
    EXPECT_TRUE(contains(r.err, "isn't valid for localhost")) << r.err;
    EXPECT_FALSE(exists(configDir("laptop")));
}

TEST_F(DIST008, S10_ARotatedJoinStringIsRefused) {
    ASSERT_TRUE(start(options())) << log->all();
    std::string old = printed(Role::worker);
    LogLines o, e;
    ASSERT_EQ(cli::ClusterJoinString(options(), "worker", true, o, e), 0) << e.all();
    std::string fresh = o.all();
    EXPECT_TRUE(fresh.starts_with("jolt_join_"));
    EXPECT_FALSE(contains(fresh, old));

    auto r = joinAs("w2", old);
    EXPECT_NE(r.code, 0);
    EXPECT_TRUE(contains(r.err, "the join string is no longer valid")) << r.err;
    EXPECT_FALSE(exists(join({base, "w2"})));
}

TEST_F(DIST008, S11_RotationLeavesMachinesThatAlreadyJoinedWorking) {
    ASSERT_TRUE(start(options())) << log->all();
    auto w = joinWorker("w1", printed(Role::worker));
    ASSERT_TRUE(w->running) << w->err->all();
    auto laptop = joinAs("laptop", printed(Role::developer));
    ASSERT_EQ(laptop.code, 0) << laptop.err;
    ASSERT_EQ(joinAs("ops", printed(Role::inspect)).code, 0);
    for (const char* role : {"worker", "developer", "inspect"}) {
        LogLines o, e;
        ASSERT_EQ(cli::ClusterJoinString(options(), role, true, o, e), 0) << e.all();
        EXPECT_TRUE(o.all().starts_with("jolt_join_"));
    }
    // Past two heartbeats, the worker is still registered and connected,
    // and the developer's token still valid.
    gopp::time::Sleep(2500ms);
    std::string listed = ls("ops");
    EXPECT_TRUE(contains(listed, "w1")) << listed;
    EXPECT_TRUE(contains(listed, "connected")) << listed;
    EXPECT_FALSE(contains(w->err->all(), "re-registered")) << w->err->all();
    EXPECT_FALSE(contains(log->all(), "worker w1 lost")) << log->all();
    EXPECT_EQ(buildCode(schedulerAddr(), tokenOf("laptop"), caOf("laptop")), codes::OK);
}

TEST_F(DIST008, S12_JoiningDoesntReplaceAnExistingConfigurationWithoutForce) {
    ASSERT_TRUE(start(options())) << log->all();
    std::string js = printed(Role::developer);
    ASSERT_FALSE(os::MkdirAll(configDir("laptop"), 0700));
    const std::string tokenFile = join({configDir("laptop"), "token"});
    ASSERT_FALSE(os::WriteFile(tokenFile, "jolt_earlier\n", 0600));
    auto r = joinAs("laptop", js);
    EXPECT_NE(r.code, 0);
    EXPECT_TRUE(contains(r.err, tokenFile)) << r.err;
    EXPECT_TRUE(contains(r.err, "--force")) << r.err;
    EXPECT_EQ(readFile(tokenFile), "jolt_earlier\n");
    gopp::time::Sleep(100ms);
    EXPECT_FALSE(contains(log->all(), "enroll")) << log->all();  // before connecting

    // A client.conf that names a scheduler, likewise; --force replaces it,
    // keeping its other settings.
    ASSERT_FALSE(os::Remove(tokenFile));
    const std::string clientFile = join({configDir("laptop"), "client.conf"});
    ASSERT_FALSE(os::WriteFile(clientFile, "mode = \"remote\"\nscheduler { url = \"https://old.example:9091\" }\n", 0644));
    r = joinAs("laptop", js);
    EXPECT_NE(r.code, 0);
    EXPECT_TRUE(contains(r.err, clientFile)) << r.err;
    EXPECT_TRUE(contains(r.err, "--force")) << r.err;
    r = joinAs("laptop", js, true);
    ASSERT_EQ(r.code, 0) << r.err;
    auto conf = jolt::engine::LoadClientConfig(clientFile);
    ASSERT_TRUE(std::holds_alternative<jolt::engine::ClientConfig>(conf)) << std::get<std::string>(conf);
    const auto& c = std::get<jolt::engine::ClientConfig>(conf);
    EXPECT_EQ(c.scheduler_url, std::optional<std::string>("https://" + schedulerAddr()));
    EXPECT_EQ(c.mode, std::optional(jolt::engine::BuildMode::remote));

    // A worker.conf, likewise.
    ASSERT_FALSE(os::MkdirAll(join({base, "w1", "etc"}), 0700));
    ASSERT_FALSE(os::WriteFile(workerConf("w1"), "worker {}\n", 0644));
    r = joinAs("w1", printed(Role::worker));
    EXPECT_NE(r.code, 0);
    EXPECT_TRUE(contains(r.err, workerConf("w1"))) << r.err;
    EXPECT_TRUE(contains(r.err, "--force")) << r.err;
    EXPECT_EQ(readFile(workerConf("w1")), "worker {}\n");
}

// The decision of rule 15 with the sandbox check's answer as on a machine
// without user namespaces (DIST-002 rule 4).
TEST_F(DIST008, S13_AMachineThatCantRunTheSandboxIsntEnrolledAsAWorker) {
    ASSERT_TRUE(start(options())) << log->all();
    auto o = joinOptions("w3");
    o.sandbox_unavailable = [] {
        return std::optional<std::string>("user namespaces are disabled: enable them with sysctl kernel.unprivileged_userns_clone=1");
    };
    auto r = joinWith(printed(Role::worker), o);
    EXPECT_NE(r.code, 0);
    EXPECT_TRUE(contains(r.err, "user namespaces are disabled: enable them with sysctl kernel.unprivileged_userns_clone=1")) << r.err;
    EXPECT_FALSE(contains(tokens(), "w3")) << tokens();
    EXPECT_FALSE(exists(workerConf("w3")));
}

TEST_F(DIST008, S14_RevokingOneMachinesTokenCutsOffOnlyThatMachine) {
    ASSERT_TRUE(start(options())) << log->all();
    std::string js = printed(Role::developer);
    ASSERT_EQ(joinAs("laptop", js).code, 0);
    ASSERT_EQ(joinAs("desktop", js).code, 0);
    std::string id = tokenIdOf("laptop");
    ASSERT_TRUE(id.starts_with("t-")) << tokens();
    LogLines o, e;
    ASSERT_EQ(cli::ClusterRevoke(options(), id, o, e), 0) << e.all();
    EXPECT_EQ(buildCode(schedulerAddr(), tokenOf("laptop"), caOf("laptop")), codes::Unauthenticated);
    EXPECT_EQ(cacheCode(cacheAddr(), tokenOf("laptop"), caOf("laptop")), codes::Unauthenticated);
    EXPECT_EQ(buildCode(schedulerAddr(), tokenOf("desktop"), caOf("desktop")), codes::OK);
    EXPECT_NE(cacheCode(cacheAddr(), tokenOf("desktop"), caOf("desktop")), codes::Unauthenticated);
    EXPECT_FALSE(contains(tokens(), "laptop")) << tokens();
    EXPECT_TRUE(contains(tokens(), "desktop")) << tokens();
}

TEST_F(DIST008, S15_ASchedulerNotSetUpWithClusterInitOffersNoEnrollment) {
    // jolt scheduler with the certificate of the join string's CA.
    dist::ClusterInitOptions io;
    io.dir = dir();
    io.advertise_addr = "127.0.0.1";
    io.scheduler_port = schedulerPort;
    io.cache_port = cachePort;
    auto made = dist::InitCluster(io);
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(made));
    const auto& c = std::get<dist::ClusterInitResult>(made).cluster;
    dist::ServeSettings s;
    s.listen = schedulerAddr();
    s.cert = c.files.ServerCert();
    s.key = c.files.ServerKey();
    s.token_store = c.files.SchedulerTokens();
    s.version = "0.0.0-dev";
    LogLines slog;
    auto stopScheduler = make_chan<bool>();
    auto ready = make_chan<std::string>(1);
    auto exit = make_chan<int>(1);
    gopp::go([s, &slog, stopScheduler, ready, exit] {
        exit.send(dist::RunScheduler(s, slog, stopScheduler, [ready](const std::string& a) { ready.send(a); }));
    });
    ready.recv();
    auto js = dist::JoinStringOf(c, Role::developer);
    auto r = joinAs("laptop", std::get<std::string>(js));
    stopScheduler.close();
    EXPECT_EQ(exit.recv(), 0);
    EXPECT_NE(r.code, 0);
    EXPECT_TRUE(contains(r.err, "wasn't set up with jolt cluster init")) << r.err;
    EXPECT_FALSE(exists(configDir("laptop")));
}

TEST_F(DIST008, S16_ARestartedClusterKeepsItsTokensAndJoinStrings) {
    ASSERT_TRUE(start(options())) << log->all();
    std::string js = printed(Role::developer);
    ASSERT_EQ(joinAs("laptop", js).code, 0);
    EXPECT_EQ(stop(), 0) << log->all();
    EXPECT_TRUE(contains(log->all(), "stopped with exit code 0")) << log->all();

    ASSERT_TRUE(start(options(), false)) << log->all();
    EXPECT_EQ(buildCode(schedulerAddr(), tokenOf("laptop"), caOf("laptop")), codes::OK);
    EXPECT_NE(cacheCode(cacheAddr(), tokenOf("laptop"), caOf("laptop")), codes::Unauthenticated);
    LogLines o, e;
    ASSERT_EQ(cli::ClusterJoinString(options(), "developer", false, o, e), 0) << e.all();
    EXPECT_EQ(o.all(), js + "\n");
}

TEST_F(DIST008, S17_TheServerCertificateIsRenewedBeforeItExpires) {
    // Set up 336 days ago: 29 days of the server certificate are left.
    auto fake = std::make_shared<std::atomic<bool>>(true);
    auto o = options();
    o.now = [fake] {
        auto now = gopp::time::Now();
        return *fake ? now.Add(-336 * 24 * gopp::time::Hour) : now;
    };
    o.renew_check = 50ms;
    ASSERT_TRUE(start(o)) << log->all();
    ASSERT_EQ(joinAs("laptop", printed(Role::developer)).code, 0);
    ASSERT_EQ(buildCode(schedulerAddr(), tokenOf("laptop"), caOf("laptop")), codes::OK);
    auto old = certOf(dist::ClusterFiles{dir()}.ServerCert());
    ASSERT_TRUE(old);
    const std::string oldKey = readFile(dist::ClusterFiles{dir()}.ServerKey());

    *fake = false;  // now
    ASSERT_TRUE(log->waitFor("renewed the server certificate")) << log->all();
    // With a new key, written in place of the old one, owner-only; the
    // files hold a pair.
    dist::ClusterFiles files{dir()};
    EXPECT_NE(readFile(files.ServerKey()), oldKey);
    EXPECT_EQ(perm(files.ServerKey()), 0600u);
    EXPECT_FALSE(tls::LoadX509KeyPair(files.ServerCert(), files.ServerKey()).second);
    auto renewed = certOf(files.ServerCert());
    ASSERT_TRUE(renewed);
    // New connections get a certificate for 1 year from the same CA.
    auto ca = certOf(dist::ClusterFiles{dir()}.CaCert());
    for (const auto& addr : {schedulerAddr(), cacheAddr()}) {
        auto chain = presented(addr);
        ASSERT_FALSE(chain.empty()) << addr;
        const auto& leaf = *chain.front();
        EXPECT_FALSE(leaf.Equal(old)) << addr;
        // The servers present the new certificate, and the handshake
        // proved they hold its key: the new pair was loaded together.
        EXPECT_TRUE(leaf.Equal(renewed)) << addr;
        EXPECT_FALSE(gopp::bytes::Equal(leaf.RawSubjectPublicKeyInfo, old->RawSubjectPublicKeyInfo)) << addr;
        // It starts 1 hour before it was made.
        EXPECT_NEAR(gopp::time::Now().Sub(leaf.NotBefore).Minutes(), 60, 2) << addr;
        EXPECT_NEAR(leaf.NotAfter.Sub(gopp::time::Now()).Hours() / 24, 365, 1.5) << addr;
        EXPECT_FALSE(leaf.CheckSignatureFrom(*ca)) << addr;
        EXPECT_TRUE(hasName(leaf, "127.0.0.1"));
        EXPECT_TRUE(hasName(leaf, "build1"));
    }
    // A reload line of each server.
    EXPECT_TRUE(log->waitFor("reloaded the certificate")) << log->all();
    std::string all = log->all();
    bool scheduler = false, cache = false;
    std::istringstream in(all);
    for (std::string line; std::getline(in, line);) {
        if (!contains(line, "reloaded the certificate")) continue;
        scheduler = scheduler || line.starts_with("scheduler: ");
        cache = cache || line.starts_with("cache: ");
    }
    EXPECT_TRUE(scheduler && cache) << all;
    // The laptop keeps building without joining again.
    EXPECT_EQ(buildCode(schedulerAddr(), tokenOf("laptop"), caOf("laptop")), codes::OK);
    EXPECT_NE(cacheCode(cacheAddr(), tokenOf("laptop"), caOf("laptop")), codes::Unauthenticated);
}

TEST_F(DIST008, S17_ACertificateWithMoreThan30DaysLeftIsKept) {
    dist::ClusterInitOptions io;
    io.dir = dir();
    io.advertise_addr = "127.0.0.1";
    io.now = [] { return gopp::time::Now().Add(-334 * 24 * gopp::time::Hour); };  // 31 days left
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(dist::InitCluster(io)));
    dist::ClusterFiles f{dir()};
    std::string before = readFile(f.ServerCert());
    const std::string keyBefore = readFile(f.ServerKey());
    auto r = dist::RenewServerCertificate(f, gopp::time::Now());
    EXPECT_TRUE(r.error.empty()) << r.error;
    EXPECT_FALSE(r.renewed);
    EXPECT_EQ(readFile(f.ServerCert()), before);
    EXPECT_EQ(readFile(f.ServerKey()), keyBefore);
    const auto at = gopp::time::Now().Add(2 * 24 * gopp::time::Hour);  // 29 days left
    r = dist::RenewServerCertificate(f, at);
    EXPECT_TRUE(r.renewed);
    EXPECT_NE(readFile(f.ServerCert()), before);
    // A new key, and the certificate from 1 hour before the renewal to 1
    // year after it.
    EXPECT_NE(readFile(f.ServerKey()), keyBefore);
    EXPECT_FALSE(tls::LoadX509KeyPair(f.ServerCert(), f.ServerKey()).second);
    auto c = certOf(f.ServerCert());
    ASSERT_TRUE(c);
    EXPECT_EQ(c->NotBefore.Unix(), at.Add(-gopp::time::Hour).Unix());
    EXPECT_EQ(c->NotAfter.Unix(), at.AddDate(1, 0, 0).Unix());
}

TEST_F(DIST008, S18_S22_EnrollmentsAndRefusedEnrollmentsAreLoggedWithoutSecrets) {
    ASSERT_TRUE(start(options())) << log->all();
    std::string old = printed(Role::worker);
    auto w = joinWorker("w1", old);
    ASSERT_TRUE(w->running) << w->err->all();
    std::string w1Token = readFile(join({base, "w1", "etc", "token"}));
    while (!w1Token.empty() && w1Token.back() == '\n') w1Token.pop_back();
    LogLines ro, re;
    ASSERT_EQ(cli::ClusterJoinString(options(), "worker", true, ro, re), 0);
    auto r = joinAs("w2", old);
    EXPECT_NE(r.code, 0);

    std::string id = tokenIdOf("w1");
    ASSERT_FALSE(id.empty()) << tokens();
    EXPECT_TRUE(log->waitFor(std::format("enrolled token {} with role worker for the machine w1 from 127.0.0.1:", id))) << log->all();
    EXPECT_TRUE(log->waitFor("refused an enrollment from 127.0.0.1:")) << log->all();
    EXPECT_TRUE(log->waitFor("its join secret isn't one the cluster holds")) << log->all();

    // No line has a join string, a join secret or a token.
    dist::ClusterFiles f{dir()};
    std::vector<std::string> secrets{old, ro.all().substr(0, ro.all().size() - 1), w1Token, printed(Role::developer), printed(Role::ci)};
    secrets.push_back(printed(Role::inspect));
    for (Role role : {Role::developer, Role::ci, Role::worker, Role::inspect}) {
        std::string s = readFile(f.Secret(role));
        secrets.push_back(s.substr(0, s.size() - 1));
        auto [raw, err] = gopp::base64::RawURLEncoding.DecodeString(secrets.back());
        secrets.push_back(std::string(reinterpret_cast<const char*>(raw.data()), raw.size()));
    }
    std::string logs = log->all() + w->out->all() + w->err->all() + r.out + r.err + re.all();
    for (const auto& s : secrets) {
        ASSERT_GE(s.size(), 32u);
        EXPECT_FALSE(contains(logs, s)) << s;
        EXPECT_FALSE(contains(logs, s.substr(10, 20)));
    }
}

TEST_F(DIST008, S19_ServeRefusesADirectoryWithoutACluster) {
    auto o = options();
    o.dir = join({base, "srv", "empty"});
    ASSERT_FALSE(os::MkdirAll(o.dir, 0700));
    ASSERT_FALSE(start(o, false));
    EXPECT_NE(exitCode, 0);
    EXPECT_TRUE(contains(log->all(), o.dir)) << log->all();
    EXPECT_TRUE(contains(log->all(), "jolt cluster init")) << log->all();
}

TEST_F(DIST008, S20_ClusterLsListsTheSchedulerTheSharedCacheTheWorkersAndTheClients) {
    // A machine that hasn't joined has no scheduler in client.conf.
    int c = -1;
    std::string notJoined = ls("ops", &c);
    EXPECT_NE(c, 0);
    EXPECT_TRUE(contains(notJoined, "names no scheduler")) << notJoined;
    EXPECT_TRUE(contains(notJoined, "inspect join string")) << notJoined;

    // ops joins with the inspect join string; a cluster that isn't running
    // can't be reached.
    ASSERT_TRUE(start(options())) << log->all();
    auto ops = joinAs("ops", printed(Role::inspect));
    ASSERT_EQ(ops.code, 0) << ops.err;
    ASSERT_EQ(stop(), 0);
    std::string notRunning = ls("ops", &c);
    EXPECT_NE(c, 0);
    EXPECT_TRUE(contains(notRunning, "https://" + schedulerAddr())) << notRunning;
    EXPECT_TRUE(contains(notRunning, "the cluster isn't running or can't be reached")) << notRunning;

    ASSERT_TRUE(start(options(), false)) << log->all();
    auto info = std::get<dist::ClusterInfo>(dist::LoadCluster(dir()));
    auto w = joinWorker("w1", std::get<std::string>(dist::JoinStringOf(info, Role::worker)));
    ASSERT_TRUE(w->running) << w->err->all();
    auto js = dist::JoinStringOf(info, Role::developer);
    ASSERT_EQ(joinAs("laptop", std::get<std::string>(js)).code, 0);
    auto build = openBuild(schedulerAddr(), tokenOf("laptop"), caOf("laptop"));
    ASSERT_EQ(build->code, codes::OK);

    std::string listed = ls("ops", &c);
    EXPECT_EQ(c, 0) << listed;
    std::string w1 = tokenIdOf("w1"), laptop = tokenIdOf("laptop");
    std::istringstream in(listed);
    std::map<std::string, std::string> lines;
    for (std::string line; std::getline(in, line);) lines[line.substr(0, line.find(' '))] += line + "\n";
    EXPECT_TRUE(contains(lines["scheduler"], schedulerAddr() + " ")) << listed;
    EXPECT_TRUE(contains(lines["scheduler"], "ready")) << listed;
    EXPECT_TRUE(contains(lines["cache"], cacheAddr() + " ")) << listed;
    EXPECT_TRUE(contains(lines["cache"], "ready, ")) << listed;
    EXPECT_TRUE(contains(lines["cache"], " used of ")) << listed;
    EXPECT_TRUE(contains(lines["worker"], "w1 machine w1 token " + w1 + " " + (jolt::testing::OnMacOS ? "macos/" : "linux/"))) << listed;
    EXPECT_TRUE(contains(lines["worker"], "CPUs, 0 jobs running, connected")) << listed;
    EXPECT_TRUE(contains(lines["client"], "laptop token " + laptop + " role developer, 1 build open")) << listed;
    // The listing itself isn't a client.
    EXPECT_FALSE(contains(lines["client"], "ops")) << listed;
    for (const auto& s : {tokenOf("laptop"), tokenOf("ops"), std::get<std::string>(js), std::get<std::string>(dist::JoinStringOf(info, Role::inspect))}) {
        EXPECT_FALSE(s.empty());
        EXPECT_FALSE(contains(listed, s));
    }

    // JOLT_TOKEN takes precedence over the token file, as for jolt build.
    auto o = lsOptions("ops");
    o.token->env = tokenOf("laptop");
    LogLines lo, le;
    EXPECT_NE(cli::ClusterLs(o, lo, le), 0);
    EXPECT_TRUE(contains(le.all(), "the role developer may not list the cluster")) << le.all();
}

// Rule 19: a scheduler of jolt scheduler, not jolt cluster serve, has no
// listing.
TEST_F(DIST008, S20_ClusterLsOnASchedulerNotSetUpWithClusterInitSaysSo) {
    dist::ClusterInitOptions io;
    io.dir = dir();
    io.advertise_addr = "127.0.0.1";
    io.scheduler_port = schedulerPort;
    io.cache_port = cachePort;
    auto made = dist::InitCluster(io);
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(made));
    const auto& info = std::get<dist::ClusterInitResult>(made).cluster;
    auto ops = std::get<jolt::sec::TokenStore::Created>(
        jolt::sec::EnrolledTokens(info.files.SchedulerTokens(), info.files.CacheTokens()).Enroll(Role::inspect, "ops"));
    ASSERT_FALSE(os::MkdirAll(configDir("ops"), 0700));
    ASSERT_FALSE(jolt::sec::WriteTokenFile(join({configDir("ops"), "token"}), ops.token));
    ASSERT_FALSE(os::WriteFile(join({configDir("ops"), "ca.pem"}), info.ca_pem, 0644));
    ASSERT_FALSE(os::WriteFile(join({configDir("ops"), "client.conf"}),
                               std::format("ca = \"ca.pem\"\nscheduler {{ url = \"https://{}\" }}\n", schedulerAddr()), 0644));
    dist::ServeSettings s;
    s.listen = schedulerAddr();
    s.cert = info.files.ServerCert();
    s.key = info.files.ServerKey();
    s.token_store = info.files.SchedulerTokens();
    s.version = "0.0.0-dev";
    LogLines slog;
    auto stopScheduler = make_chan<bool>();
    auto ready = make_chan<std::string>(1);
    auto exit = make_chan<int>(1);
    gopp::go([s, &slog, stopScheduler, ready, exit] {
        exit.send(dist::RunScheduler(s, slog, stopScheduler, [ready](const std::string& a) { ready.send(a); }));
    });
    ready.recv();
    int c = -1;
    std::string listed = ls("ops", &c);
    stopScheduler.close();
    EXPECT_EQ(exit.recv(), 0);
    EXPECT_NE(c, 0);
    EXPECT_TRUE(contains(listed, "wasn't set up with jolt cluster init")) << listed;
    EXPECT_FALSE(contains(listed + slog.all(), ops.token));
}

TEST_F(DIST008, S21_InitWithANewAdvertiseAddressReissuesTheServerCertificateAndKeepsTheCluster) {
    dist::ClusterInitOptions io;
    io.dir = dir();
    io.advertise_addr = "10.0.0.5";
    io.scheduler_port = schedulerPort;
    io.cache_port = cachePort;
    io.hostname = [] { return std::string("build1"); };
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(dist::InitCluster(io)));
    dist::ClusterFiles f{dir()};
    // laptop joined at 10.0.0.5.
    auto laptop = std::get<jolt::sec::TokenStore::Created>(jolt::sec::EnrolledTokens(f.SchedulerTokens(), f.CacheTokens()).Enroll(Role::developer, "laptop"));
    ASSERT_FALSE(os::MkdirAll(configDir("laptop"), 0700));
    ASSERT_FALSE(jolt::sec::WriteTokenFile(join({configDir("laptop"), "token"}), laptop.token));
    const std::string caBefore = readFile(f.CaCert());
    const std::string secretBefore = readFile(f.Secret(Role::developer));
    const std::string keyBefore = readFile(f.ServerKey());

    ASSERT_TRUE(start(options())) << log->all();  // --advertise-addr 127.0.0.1
    auto server = certOf(f.ServerCert());
    auto ca = certOf(f.CaCert());
    ASSERT_TRUE(server && ca);
    EXPECT_TRUE(hasName(*server, "127.0.0.1"));
    EXPECT_TRUE(hasName(*server, "build1"));
    EXPECT_FALSE(hasName(*server, "10.0.0.5"));
    EXPECT_FALSE(server->CheckSignatureFrom(*ca));
    EXPECT_EQ(readFile(f.CaCert()), caBefore);
    EXPECT_EQ(readFile(f.Secret(Role::developer)), secretBefore);
    // A new key with the new certificate (rule 5).
    EXPECT_NE(readFile(f.ServerKey()), keyBefore);
    EXPECT_EQ(perm(f.ServerKey()), 0600u);
    for (Role r : {Role::developer, Role::ci, Role::worker, Role::inspect}) {
        auto j = std::get<jolt::sec::JoinString>(jolt::sec::ParseJoinString(printed(r)));
        EXPECT_EQ(j.scheduler_url, "https://" + schedulerAddr());
        EXPECT_EQ(j.cache_url, "https://" + cacheAddr());
    }
    EXPECT_TRUE(contains(tokens(), "laptop")) << tokens();
    // laptop's token stays valid, and it joins again with --force.
    auto r = joinAs("laptop", printed(Role::developer));
    EXPECT_NE(r.code, 0);
    r = joinAs("laptop", printed(Role::developer), true);
    ASSERT_EQ(r.code, 0) << r.err;
    EXPECT_EQ(buildCode(schedulerAddr(), tokenOf("laptop"), caOf("laptop")), codes::OK);
}

// SEC-001 rule 15, DIST-008 rule 6: the outputs and logs of a cluster's
// whole life hold no token, join string or join secret, except the join
// strings that init and join-string print.
TEST_F(DIST008, Security_NoOutputOrLogHoldsATokenJoinStringOrJoinSecret) {
    ASSERT_TRUE(start(options())) << log->all();
    std::vector<std::string> joinStrings{printed(Role::developer), printed(Role::ci), printed(Role::worker)};
    std::string outputs;
    auto keep = [&](const Joined& j) { outputs += j.out + j.err; };
    keep(joinAs("laptop", joinStrings[0]));
    keep(joinAs("runner", joinStrings[1]));
    auto w = joinWorker("w1", joinStrings[2]);
    ASSERT_TRUE(w->running);
    keep(joinAs("laptop", joinStrings[0]));          // refused: no --force
    keep(joinAs("x", "jolt_join_garbage" + joinStrings[0].substr(10)));  // malformed
    LogLines o1, e1, o2, e2, o3, e3;
    ASSERT_EQ(cli::ClusterJoinString(options(), "ci", true, o1, e1), 0);
    keep(joinAs("late", joinStrings[1]));             // rotated
    EXPECT_EQ(cli::ClusterTokens(options(), o2, e2), 0);
    EXPECT_EQ(cli::ClusterRevoke(options(), tokenIdOf("runner"), o3, e3), 0);
    keep(joinAs("ops", printed(Role::inspect)));
    outputs += e1.all() + o2.all() + e2.all() + o3.all() + e3.all() + ls("ops");
    outputs += w->out->all() + w->err->all();
    EXPECT_EQ(stop(), 0);
    outputs += log->all();

    std::vector<std::string> secrets = joinStrings;
    secrets.push_back(o1.all().substr(0, o1.all().size() - 1));
    for (const auto& m : {"laptop", "runner"}) secrets.push_back(tokenOf(m));
    std::string wt = readFile(join({base, "w1", "etc", "token"}));
    secrets.push_back(wt.substr(0, wt.size() - 1));
    for (Role role : {Role::developer, Role::ci, Role::worker}) {
        std::string s = readFile(dist::ClusterFiles{dir()}.Secret(role));
        secrets.push_back(s.substr(0, s.size() - 1));
    }
    for (const auto& s : secrets) {
        ASSERT_GE(s.size(), 40u) << s;
        EXPECT_FALSE(contains(outputs, s)) << s;
        EXPECT_FALSE(contains(outputs, s.substr(12, 24))) << s;
    }
}

// The Cluster service refuses a malformed enrollment, and lists only for an
// inspect token: no token or an unknown one is UNAUTHENTICATED, a token of
// another role PERMISSION_DENIED naming it (contracts/scheduler.proto,
// SEC-001 rule 10).
TEST_F(DIST008, Contract_TheClusterServiceRefusesMalformedEnrollmentsAndListsOnlyForAnInspectToken) {
    ASSERT_TRUE(start(options())) << log->all();
    tls::Config cfg;
    cfg.RootCAs = x509::NewCertPool();
    cfg.RootCAs->AppendCertsFromPEM(readFile(dist::ClusterFiles{dir()}.CaCert()));
    auto [cc, err] = grpc::NewClient(schedulerAddr(), {grpc::WithTransportCredentials(grpc::credentials::NewTLS(cfg))});
    ASSERT_FALSE(err);
    auto client = pb::NewClusterClient(cc);
    pb::EnrollRequest req;
    req.JoinSecret = bytes("short");
    req.Machine = "m";
    auto [r1, e1] = client->Enroll(context::Background(), req);
    EXPECT_EQ(grpc::status::Convert(e1)->Code(), codes::InvalidArgument);
    req.JoinSecret = bytes(std::string(32, 'x'));
    req.Machine = "bad\nname";
    auto [r2, e2] = client->Enroll(context::Background(), req);
    EXPECT_EQ(grpc::status::Convert(e2)->Code(), codes::InvalidArgument);
    req.Machine = "m";
    auto [r3, e3] = client->Enroll(context::Background(), req);
    EXPECT_EQ(grpc::status::Convert(e3)->Code(), codes::Unauthenticated);
    EXPECT_TRUE(log->waitFor("a malformed request")) << log->all();
    EXPECT_FALSE(contains(log->all(), "bad\nname"));

    auto list = [&](const std::string& token) {
        auto ctx = token.empty() ? context::Background()
                                 : grpc::metadata::AppendToOutgoingContext(context::Background(), {"authorization", "Bearer " + token});
        auto [res, lerr] = client->List(ctx, pb::ListRequest{});
        return std::pair{lerr ? grpc::status::Convert(lerr)->Code() : codes::OK, lerr ? grpc::status::Convert(lerr)->Message().str() : std::string()};
    };
    EXPECT_EQ(list("").first, codes::Unauthenticated);
    EXPECT_EQ(list(jolt::sec::NewToken()).first, codes::Unauthenticated);
    dist::ClusterFiles f{dir()};
    jolt::sec::EnrolledTokens stores(f.SchedulerTokens(), f.CacheTokens());
    for (Role r : {Role::developer, Role::ci, Role::worker}) {
        auto t = std::get<jolt::sec::TokenStore::Created>(stores.Enroll(r, "m"));
        auto [code, message] = list(t.token);
        EXPECT_EQ(code, codes::PermissionDenied) << jolt::sec::RoleName(r);
        EXPECT_TRUE(contains(message, std::format("the role {} may not list the cluster", jolt::sec::RoleName(r)))) << message;
        EXPECT_FALSE(contains(message, t.token));
    }
    auto inspect = std::get<jolt::sec::TokenStore::Created>(stores.Enroll(Role::inspect, "ops"));
    auto [code, message] = list(inspect.token);
    EXPECT_EQ(code, codes::OK) << message;
    EXPECT_TRUE(log->waitFor("refused as permission denied")) << log->all();
    // A revoked inspect token is refused as unauthenticated.
    ASSERT_TRUE(std::holds_alternative<jolt::sec::TokenInfo>(stores.Revoke(inspect.info.id)));
    EXPECT_EQ(list(inspect.token).first, codes::Unauthenticated);
    cc->Close();
}

// The decision of 2026-12-13 (code only): the CA certificate and the server
// certificate start 1 hour before init makes them, for clients whose clock
// is behind, and end 10 years and 1 year after it.
TEST_F(DIST008, S01_TheCertificatesStartAnHourBeforeTheyAreMade) {
    const auto now = gopp::time::Now();
    dist::ClusterInitOptions o;
    o.dir = dir();
    o.advertise_addr = "10.0.0.5";
    o.now = [now] { return now; };
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(dist::InitCluster(o)));
    dist::ClusterFiles f{dir()};
    auto ca = certOf(f.CaCert());
    auto server = certOf(f.ServerCert());
    ASSERT_TRUE(ca && server);
    EXPECT_EQ(ca->NotBefore.Unix(), now.Add(-gopp::time::Hour).Unix());
    EXPECT_EQ(ca->NotAfter.Unix(), now.AddDate(10, 0, 0).Unix());
    EXPECT_EQ(server->NotBefore.Unix(), now.Add(-gopp::time::Hour).Unix());
    EXPECT_EQ(server->NotAfter.Unix(), now.AddDate(1, 0, 0).Unix());
}

TEST_F(DIST008, S23_InitWithANewPortChangesTheClustersPortAndKeepsTheCluster) {
    ASSERT_TRUE(start(options())) << log->all();
    ASSERT_EQ(joinAs("laptop", printed(Role::developer)).code, 0);
    std::map<Role, std::string> secrets;
    for (Role r : {Role::developer, Role::ci, Role::worker, Role::inspect}) {
        secrets[r] = std::get<jolt::sec::JoinString>(jolt::sec::ParseJoinString(printed(r))).secret;
    }
    ASSERT_EQ(stop(), 0);
    dist::ClusterFiles f{dir()};
    const std::string cert = readFile(f.ServerCert()), key = readFile(f.ServerKey()), ca = readFile(f.CaCert());
    const std::string listed = tokens();
    const std::string schedulerConf = readFile(f.SchedulerConf());

    // jolt cluster init --dir ... --cache-port <new>.
    const int newCachePort = portOf(jolt::testing::FreeAddr());
    auto o = options();
    o.advertise_addr.reset();
    o.scheduler_port.reset();
    o.cache_port = newCachePort;
    ASSERT_TRUE(start(o)) << log->all();
    EXPECT_TRUE(contains(log->all(), std::format("the shared cache's port {}", newCachePort))) << log->all();
    EXPECT_TRUE(log->waitFor(std::format("the scheduler on port {}, the shared cache on port {}", schedulerPort, newCachePort))) << log->all();
    EXPECT_TRUE(contains(readFile(f.CacheConf()), std::format("listen      = \":{}\"", newCachePort))) << readFile(f.CacheConf());
    EXPECT_EQ(readFile(f.SchedulerConf()), schedulerConf);
    // The join strings name the new port, with the same join secrets.
    for (Role r : {Role::developer, Role::ci, Role::worker, Role::inspect}) {
        auto j = std::get<jolt::sec::JoinString>(jolt::sec::ParseJoinString(printed(r)));
        EXPECT_EQ(j.scheduler_url, "https://" + schedulerAddr());
        EXPECT_EQ(j.cache_url, std::format("https://127.0.0.1:{}", newCachePort));
        EXPECT_EQ(j.secret, secrets[r]);
    }
    // The certificate, the CA and the tokens are unchanged.
    EXPECT_EQ(readFile(f.ServerCert()), cert);
    EXPECT_EQ(readFile(f.ServerKey()), key);
    EXPECT_EQ(readFile(f.CaCert()), ca);
    EXPECT_EQ(tokens(), listed);
    // The shared cache listens on the new port, laptop's token valid there.
    EXPECT_FALSE(presented(std::format("127.0.0.1:{}", newCachePort)).empty());
    EXPECT_NE(cacheCode(std::format("127.0.0.1:{}", newCachePort), tokenOf("laptop"), caOf("laptop")), codes::Unauthenticated);
    EXPECT_EQ(buildCode(schedulerAddr(), tokenOf("laptop"), caOf("laptop")), codes::OK);
    EXPECT_EQ(stop(), 0);

    // The same ports again change nothing, and init refuses as before.
    auto same = options();
    same.cache_port = newCachePort;
    auto before = snapshot();
    ASSERT_FALSE(start(same));
    EXPECT_NE(exitCode, 0);
    EXPECT_TRUE(contains(log->all(), "jolt cluster serve")) << log->all();
    EXPECT_EQ(snapshot(), before);
}

// Rules 4 and 5: any combination of a new address and new ports; options
// not given keep the cluster's values.
TEST_F(DIST008, S23_ANewAddressAndANewPortTogetherAndOptionsNotGivenKeepTheClustersValues) {
    dist::ClusterInitOptions io;
    io.dir = dir();
    io.advertise_addr = "10.0.0.5";
    io.scheduler_port = 9191;
    io.hostname = [] { return std::string("build1"); };
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(dist::InitCluster(io)));
    dist::ClusterFiles f{dir()};
    const std::string key = readFile(f.ServerKey()), ca = readFile(f.CaCert()), secret = readFile(f.Secret(Role::inspect));

    dist::ClusterInitOptions again;
    again.dir = dir();
    again.advertise_addr = "10.0.0.6";
    again.cache_port = 9190;
    again.hostname = io.hostname;
    auto r = dist::InitCluster(again);
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(r)) << std::get<dist::ClusterInitError>(r).message;
    const auto& res = std::get<dist::ClusterInitResult>(r);
    EXPECT_TRUE(res.readdressed);
    EXPECT_EQ(res.changed.size(), 2u);
    EXPECT_EQ(res.cluster.SchedulerUrl(), "https://10.0.0.6:9191");  // its scheduler port kept
    EXPECT_EQ(res.cluster.CacheUrl(), "https://10.0.0.6:9190");
    EXPECT_TRUE(contains(readFile(f.SchedulerConf()), "listen      = \":9191\""));
    EXPECT_TRUE(contains(readFile(f.CacheConf()), "listen      = \":9190\""));
    auto server = certOf(f.ServerCert());
    ASSERT_TRUE(server);
    EXPECT_TRUE(hasName(*server, "10.0.0.6"));
    EXPECT_FALSE(hasName(*server, "10.0.0.5"));
    EXPECT_NE(readFile(f.ServerKey()), key);  // a new key with the new certificate
    EXPECT_FALSE(tls::LoadX509KeyPair(f.ServerCert(), f.ServerKey()).second);
    EXPECT_EQ(readFile(f.CaCert()), ca);
    EXPECT_EQ(readFile(f.Secret(Role::inspect)), secret);
    auto loaded = std::get<dist::ClusterInfo>(dist::LoadCluster(dir()));
    EXPECT_EQ(loaded.advertise, "10.0.0.6");
    EXPECT_EQ(loaded.scheduler_port, 9191);
    EXPECT_EQ(loaded.cache_port, 9190);

    // A port alone, given as the cluster has it, is no change.
    dist::ClusterInitOptions none;
    none.dir = dir();
    none.scheduler_port = 9191;
    auto refused = dist::InitCluster(none);
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitError>(refused));
    EXPECT_TRUE(contains(std::get<dist::ClusterInitError>(refused).message, "jolt cluster serve"));
}

TEST_F(DIST008, S24_AnInspectTokenListsTheClusterAndDoesNothingElse) {
    ASSERT_TRUE(start(options())) << log->all();
    auto ops = joinAs("ops", printed(Role::inspect));
    ASSERT_EQ(ops.code, 0) << ops.err;
    ASSERT_EQ(joinAs("laptop", printed(Role::developer)).code, 0);
    // ops joined as a developer machine does (rule 14).
    const std::string clientFile = join({configDir("ops"), "client.conf"});
    EXPECT_EQ(perm(join({configDir("ops"), "token"})), 0600u);
    EXPECT_EQ(caOf("ops"), readFile(dist::ClusterFiles{dir()}.CaCert()));
    auto conf = jolt::engine::LoadClientConfig(clientFile);
    ASSERT_TRUE(std::holds_alternative<jolt::engine::ClientConfig>(conf)) << std::get<std::string>(conf);
    EXPECT_EQ(std::get<jolt::engine::ClientConfig>(conf).scheduler_url, std::optional<std::string>("https://" + schedulerAddr()));
    EXPECT_TRUE(contains(ops.out, "as an inspect machine named ops")) << ops.out;
    EXPECT_TRUE(contains(tokens(), " inspect ")) << tokens();
    // ... with the same --force rules (rule 16).
    auto again = joinAs("ops", printed(Role::inspect));
    EXPECT_NE(again.code, 0);
    EXPECT_TRUE(contains(again.err, "--force")) << again.err;
    ASSERT_EQ(joinAs("ops", printed(Role::inspect), true).code, 0);

    // The scheduler refuses its build as permission denied, naming the
    // role inspect; it can't read from or write to the shared cache.
    auto build = openBuild(schedulerAddr(), tokenOf("ops"), caOf("ops"));
    EXPECT_EQ(build->code, codes::PermissionDenied);
    EXPECT_TRUE(contains(build->message, "inspect")) << build->message;
    EXPECT_EQ(cacheCode(cacheAddr(), tokenOf("ops"), caOf("ops")), codes::PermissionDenied);
    EXPECT_EQ(cacheCode(cacheAddr(), tokenOf("ops"), caOf("ops"), true), codes::PermissionDenied);
    // Nor register a worker.
    {
        tls::Config cfg;
        cfg.RootCAs = x509::NewCertPool();
        cfg.RootCAs->AppendCertsFromPEM(caOf("ops"));
        auto [cc, err] = grpc::NewClient(schedulerAddr(), {grpc::WithTransportCredentials(grpc::credentials::NewTLS(cfg))});
        ASSERT_FALSE(err);
        auto [ctx, cancel] = context::WithTimeout(context::Background(), 30s);
        ctx = grpc::metadata::AppendToOutgoingContext(ctx, {"authorization", "Bearer " + tokenOf("ops")});
        auto [stream, serr] = pb::NewWorkersClient(cc)->Work(ctx);
        ASSERT_FALSE(serr);
        pb::WorkerEvent reg;
        reg.Register = make_ptr<pb::RegisterWorker>();
        reg.Register->WorkerId = "ops";
        stream->Send(reg);
        auto [m, rerr] = stream->Recv();
        EXPECT_EQ(grpc::status::Convert(rerr)->Code(), codes::PermissionDenied);
        EXPECT_TRUE(contains(grpc::status::Convert(rerr)->Message().str(), "an inspect token may not register a worker"));
        cancel();
        cc->Close();
    }

    // ops lists the cluster; laptop, a developer, may not.
    int c = -1;
    std::string listed = ls("ops", &c);
    EXPECT_EQ(c, 0) << listed;
    EXPECT_TRUE(contains(listed, "scheduler")) << listed;
    std::string refused = ls("laptop", &c);
    EXPECT_NE(c, 0);
    EXPECT_TRUE(contains(refused, "the role developer may not list the cluster")) << refused;
    EXPECT_FALSE(contains(refused, tokenOf("laptop")));
}

TEST_F(DIST008, S25_ALinkLocalAddressDoesntCountAsTheAdvertiseAddress) {
    auto o = options();
    o.advertise_addr.reset();
    // build1's addresses: loopback, 10.0.0.5, and link-local ones.
    o.addresses = [] { return std::vector<std::string>{"127.0.0.1", "::1", "fe80::1", "10.0.0.5", "169.254.10.20", "fe80::1%eth0"}; };
    ASSERT_TRUE(start(o)) << log->all();
    auto server = certOf(dist::ClusterFiles{dir()}.ServerCert());
    ASSERT_TRUE(server);
    EXPECT_TRUE(hasName(*server, "10.0.0.5"));
    EXPECT_FALSE(hasName(*server, "fe80::1"));
    EXPECT_FALSE(hasName(*server, "169.254.10.20"));
    for (Role r : {Role::developer, Role::ci, Role::worker, Role::inspect}) {
        auto j = std::get<jolt::sec::JoinString>(jolt::sec::ParseJoinString(printed(r)));
        EXPECT_EQ(j.scheduler_url, std::format("https://10.0.0.5:{}", schedulerPort));
        EXPECT_EQ(j.cache_url, std::format("https://10.0.0.5:{}", cachePort));
    }
    EXPECT_EQ(stop(), 0);
}

TEST_F(DIST008, S25_OnlyAddressesThatAreNeitherLoopbackNorLinkLocalAreCandidates) {
    EXPECT_EQ(dist::AdvertiseCandidates({"127.0.0.1", "::1", "fe80::1", "fe80::abcd%eth0", "febf::1", "169.254.0.1", "169.254.255.254",
                                         "0.0.0.0", "::", "10.0.0.5", "10.0.0.5", "2001:db8::5", "169.255.0.1", "fec0::1"}),
              (std::vector<std::string>{"10.0.0.5", "2001:db8::5", "169.255.0.1", "fec0::1"}));
    // Two that count still need --advertise-addr.
    dist::ClusterInitOptions o;
    o.dir = dir();
    o.addresses = [] { return std::vector<std::string>{"fe80::1", "10.0.0.5", "192.168.1.20"}; };
    auto r = dist::InitCluster(o);
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitError>(r));
    EXPECT_EQ(std::get<dist::ClusterInitError>(r).code, 2);
    EXPECT_FALSE(contains(std::get<dist::ClusterInitError>(r).message, "fe80::1"));
}

// A cluster directory made before the inspect role has no inspect join
// secret: serve and init create it, and keep the other roles' secrets.
TEST_F(DIST008, AClusterMadeBeforeTheInspectRoleGetsItsInspectJoinSecret) {
    dist::ClusterInitOptions io;
    io.dir = dir();
    io.advertise_addr = "127.0.0.1";
    io.scheduler_port = schedulerPort;
    io.cache_port = cachePort;
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(dist::InitCluster(io)));
    dist::ClusterFiles f{dir()};
    ASSERT_FALSE(os::Remove(f.Secret(Role::inspect)));
    const std::string developer = readFile(f.Secret(Role::developer));

    ASSERT_TRUE(start(options(), false)) << log->all();  // serve
    EXPECT_EQ(perm(f.Secret(Role::inspect)), 0600u);
    EXPECT_EQ(readFile(f.Secret(Role::developer)), developer);
    LogLines o, e;
    ASSERT_EQ(cli::ClusterJoinString(options(), "inspect", false, o, e), 0) << e.all();
    std::string js = o.all().substr(0, o.all().size() - 1);
    EXPECT_EQ(std::get<jolt::sec::JoinString>(jolt::sec::ParseJoinString(js)).role, Role::inspect);
    ASSERT_EQ(joinAs("ops", js).code, 0);
    EXPECT_EQ(ls("ops").find("scheduler"), 0u) << ls("ops");
    EXPECT_EQ(stop(), 0);

    // init on a cluster without it, given a new port, writes it too.
    ASSERT_FALSE(os::Remove(f.Secret(Role::inspect)));
    io.cache_port = portOf(jolt::testing::FreeAddr());
    ASSERT_TRUE(std::holds_alternative<dist::ClusterInitResult>(dist::InitCluster(io)));
    EXPECT_EQ(perm(f.Secret(Role::inspect)), 0600u);
    EXPECT_EQ(readFile(f.Secret(Role::developer)), developer);
}

TEST_F(DIST008, S17_JoinStringRotateWorksForTheInspectRole) {
    ASSERT_TRUE(start(options())) << log->all();
    std::string old = printed(Role::inspect);
    LogLines o, e;
    ASSERT_EQ(cli::ClusterJoinString(options(), "inspect", true, o, e), 0) << e.all();
    std::string fresh = o.all().substr(0, o.all().size() - 1);
    EXPECT_NE(fresh, old);
    auto r = joinAs("ops", old);
    EXPECT_NE(r.code, 0);
    EXPECT_TRUE(contains(r.err, "the join string is no longer valid")) << r.err;
    ASSERT_EQ(joinAs("ops", fresh).code, 0);
}

// SEC-001, DIST-008 rule 6: no output or log of the inspect role's life
// holds its join string, join secret or token: its join, ls, the refusals
// of its build, cache calls and a developer's ls, and a rotation.
TEST_F(DIST008, Security_NoOutputOrLogHoldsAnInspectTokenOrJoinString) {
    ASSERT_TRUE(start(options())) << log->all();
    const std::string js = printed(Role::inspect);
    std::string outputs;
    auto keep = [&](const Joined& j) { outputs += j.out + j.err; };
    keep(joinAs("ops", js));
    keep(joinAs("ops", js));  // refused: no --force
    keep(joinAs("laptop", printed(Role::developer)));
    outputs += ls("ops") + ls("laptop");
    auto build = openBuild(schedulerAddr(), tokenOf("ops"), caOf("ops"));
    outputs += build->message;
    (void)cacheCode(cacheAddr(), tokenOf("ops"), caOf("ops"));
    (void)cacheCode(cacheAddr(), tokenOf("ops"), caOf("ops"), true);
    LogLines o1, e1, o2, e2;
    ASSERT_EQ(cli::ClusterJoinString(options(), "inspect", true, o1, e1), 0);
    keep(joinAs("late", js));  // rotated
    EXPECT_EQ(cli::ClusterTokens(options(), o2, e2), 0);
    outputs += e1.all() + o2.all() + e2.all();
    EXPECT_EQ(stop(), 0);
    outputs += log->all();

    std::string secret = readFile(dist::ClusterFiles{dir()}.Secret(Role::inspect));
    std::vector<std::string> secrets{js, o1.all().substr(0, o1.all().size() - 1), tokenOf("ops"), secret.substr(0, secret.size() - 1)};
    for (const auto& s : secrets) {
        ASSERT_GE(s.size(), 40u) << s;
        EXPECT_FALSE(contains(outputs, s)) << s;
        EXPECT_FALSE(contains(outputs, s.substr(12, 24))) << s;
    }
}
