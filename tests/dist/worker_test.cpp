// jolt worker (DIST-002, DIST-003, DIST-001, ADR-0006): a real scheduler
// (dist::RunScheduler, what jolt scheduler runs) and a real shared cache
// (jolt cache serve's server) in process, a real worker started through
// cli::Worker from its worker.conf, and a test client posing as a build
// client over Builds.Build of contracts/scheduler.proto, which pushes its
// jobs' inputs to the workspace object store and describes its jobs with
// the local executor, as jolt build --remote does.
#include "cache/client.hpp"
#include "files/paths.hpp"
#include "cache/testserver.hpp"
#include "cli/worker.hpp"
#include "dist/fake_nix_store.hpp"
#include "dist/keep_identities.hpp"
#include "dist/push.hpp"
#include "dist/remote_store.hpp"
#include "dist/serve.hpp"
#include "dist/tree.hpp"
#include "dist/wire.hpp"
#include "dist/worker.hpp"
#include "dist/worker_config.hpp"
#include "dist/worker_job.hpp"
#include "dist/worker_toolchains.hpp"
#include "engine/execute.hpp"
#include "ident/rust.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"
#include "sec/client.hpp"
#include "sec/testcert.hpp"
#include "sec/token.hpp"

#include "scheduler_grpc.pb.hpp"

#include <gopp/context.hpp>
#include <gopp/grpc.hpp>
#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <sstream>

using namespace jolt::dist;
using namespace std::chrono_literals;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace certs = jolt::testing::certs;
namespace grpc = gopp::grpc;
namespace context = gopp::context;
using gopp::make_chan;
using gopp::make_ptr;
using gopp::ptr;
using jolt::dsl::Segment;
using jolt::dsl::Value;
using jolt::ident::Digest;
using jolt::sec::Role;

namespace {

// The platform of the jobs, which the tests' workers run: this machine's.
constexpr const char* JobOs = jolt::testing::OnMacOS ? "macos" : "linux";
constexpr const char* JobArch = jolt::testing::OnMacOS ? "arm64" : "amd64";

bool exists(std::string_view p) { return !os::Stat(p).second; }
bool isDir(std::string_view p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir();
}
void mkdirAll(std::string_view p) { os::MkdirAll(p, 0777); }
void writeFile(std::string_view p, std::string_view text) { os::WriteFile(p, text, 0666); }
std::string readFile(std::string_view p) { return std::string(gopp::asStringView(os::ReadFile(p).first)); }
// The file's first line, without its newline.
std::string firstLine(std::string_view p) {
    std::string text = readFile(p);
    return text.substr(0, text.find('\n'));
}
std::string linkTarget(std::string_view p) { return jolt::paths::Readlink(p).first.str(); }
// The absolute path p resolves to, without symbolic links; "" if it can't
// be resolved.
std::string realPath(const std::string& p) {
    auto [abs, aerr] = filepath::Abs(p);
    if (aerr) return "";
    auto [resolved, rerr] = filepath::EvalSymlinks(abs);
    return rerr ? "" : resolved.str();
}

gopp::slice<gopp::byte> bytes(std::string_view s) {
    gopp::slice<gopp::byte> out;
    for (char c : s) out = gopp::append(std::move(out), static_cast<gopp::byte>(c));
    return out;
}
std::string text(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }
bool contains(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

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
    bool has(std::string_view part) { return contains(str(), part); }
    std::size_t count(std::string_view part) {
        std::string s = str();
        std::size_t n = 0;
        for (std::size_t at = 0; (at = s.find(part, at)) != std::string::npos; at += part.size()) ++n;
        return n;
    }
};

bool eventually(const std::function<bool()>& pred, std::chrono::milliseconds limit = 30s) {
    auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        gopp::time::Sleep(20ms);
    }
    return pred();
}

std::string freeAddress() {
    auto [ln, err] = gopp::net::Listen("tcp", "127.0.0.1:0");
    std::string a(ln->Addr()->String().view());
    ln->Close();
    return a;
}

Value arg(std::vector<Segment> segments) {
    Value v = Value::String("");
    v.segments = std::move(segments);
    return v;
}
Value txt(const std::string& s) { return arg({Segment(Segment::Kind::text, s)}); }
Value outFile(const std::string& name) { return arg({Segment(Segment::Kind::placeholder, "out"), Segment(Segment::Kind::text, "/" + name)}); }
Value wsPath(const std::string& p) { return arg({Segment(Segment::Kind::path, p)}); }

using BuildStream = grpc::BidiStreamingClient<pb::ClientEvent, pb::BuildEvent>;

// A build client over Builds.Build, with the events it received.
struct BuildClient {
    ptr<grpc::ClientConn> cc;
    ptr<BuildStream> s;
    context::CancelFunc cancel;
    std::uint64_t seq = 0;
    gopp::sync::Mutex mu;
    std::vector<pb::BuildEvent> events;
    gopp::chan<bool> done = make_chan<bool>(1);

    BuildClient(const std::string& addr, const std::string& token) {
        auto tlsConfig = jolt::sec::ClientTLS(certs::Ca1);
        auto [c, err] = grpc::NewClient(addr, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(std::get<gopp::tls::Config>(tlsConfig))),
                                               grpc::WithPerRPCCredentials(jolt::sec::BearerCredentials(token))});
        EXPECT_FALSE(err) << err;
        cc = c;
        auto [ctx, cl] = context::WithTimeout(context::Background(), 120s);
        cancel = cl;
        auto [stream, serr] = pb::NewBuildsClient(cc)->Build(ctx);
        EXPECT_FALSE(serr) << serr;
        s = stream;
    }
    ~BuildClient() {
        cancel();
        done.recv();
        cc->Close();
    }
    void start() {
        auto stream = s;
        auto ch = done;
        gopp::go([this, stream, ch] {
            for (;;) {
                auto [e, err] = stream->Recv();
                if (err) break;
                std::lock_guard g(mu);
                events.push_back(*e);
            }
            ch.send(true);
        });
    }
    gopp::error send(pb::ClientEvent e) {
        e.Seq = ++seq;
        return s->Send(e);
    }
    void open(const std::string& build, const jolt::ident::NixEnvironment* nix = nullptr) {
        pb::ClientEvent e;
        e.Open = make_ptr<pb::OpenBuild>();
        if (nix) e.Open->NixEnvironment = make_ptr<pb::NixEnvironment>(ToWire(*nix));  // DIST-005
        e.Open->BuildId = bytes(build);
        e.Open->FingerprintFormatVersion = jolt::ident::FormatVersion;
        e.Open->JoltVersion = "0.1.0";
        auto t = make_ptr<pb::ToolchainRequest>();
        t->Configuration = "linux-amd64-gcc";
        t->Platform = make_ptr<pb::Platform>();
        t->Platform->Os = JobOs;
        t->Platform->Arch = JobArch;
        t->Kind = "gcc";
        e.Open->Toolchains = gopp::append(std::move(e.Open->Toolchains), t);
        ASSERT_FALSE(send(e));
        start();
    }
    // The identity the scheduler chose for gcc, once it knows one.
    std::string identity() {
        std::string id;
        eventually([&] {
            std::lock_guard g(mu);
            for (const auto& e : events) {
                if (e.Opened && e.Opened->Toolchains.size() > 0 && e.Opened->Toolchains[0]->Identity.size() > 0) id = text(e.Opened->Toolchains[0]->Identity);
                if (e.Toolchain && e.Toolchain->Identity.size() > 0) id = text(e.Toolchain->Identity);
            }
            return !id.empty();
        });
        return id;
    }
    void submit(std::uint64_t id, const pb::JobDescription& d, std::vector<std::uint64_t> deps = {}) {
        pb::ClientEvent e;
        e.Jobs = make_ptr<pb::SubmitJobs>();
        auto j = make_ptr<pb::ClusterJob>();
        j->JobId = id;
        for (auto dep : deps) j->Deps = gopp::append(std::move(j->Deps), dep);
        j->InputsReady = true;
        j->Description = make_ptr<pb::JobDescription>(d);
        e.Jobs->Jobs = gopp::append(std::move(e.Jobs->Jobs), j);
        ASSERT_FALSE(send(e));
    }
    std::optional<pb::JobFinished> finished(std::uint64_t job, std::chrono::milliseconds limit = 60s) {
        std::optional<pb::JobFinished> out;
        eventually(
            [&] {
                std::lock_guard g(mu);
                for (const auto& e : events) {
                    if (e.JobFinished && e.JobFinished->JobId == job) out = *e.JobFinished;
                }
                return out.has_value();
            },
            limit);
        return out;
    }
    // The causes of the job's returns to ready.
    std::vector<std::string> returns(std::uint64_t job) {
        std::lock_guard g(mu);
        std::vector<std::string> out;
        for (const auto& e : events) {
            if (e.JobState && e.JobState->JobId == job && e.JobState->State == pb::JobState::READY && !e.JobState->Cause.empty()) out.push_back(std::string(e.JobState->Cause.view()));
        }
        return out;
    }
    std::vector<std::string> workersOf(std::uint64_t job) {
        std::lock_guard g(mu);
        std::vector<std::string> out;
        for (const auto& e : events) {
            if (e.JobState && e.JobState->JobId == job && e.JobState->State == pb::JobState::RUNNING) out.push_back(std::string(e.JobState->WorkerId.view()));
        }
        return out;
    }
    bool running(std::uint64_t job) { return !workersOf(job).empty(); }
    std::string output(std::uint64_t job) {
        std::lock_guard g(mu);
        std::string out;
        for (const auto& e : events) {
            if (e.JobOutput && e.JobOutput->JobId == job) out += text(e.JobOutput->Data);
        }
        return out;
    }
    // The job's output, each part on its stream, as JobOutput.stderr says
    // (ENGINE-006 rule 28).
    std::vector<jolt::sandbox::OutputPart> outputParts(std::uint64_t job) {
        std::lock_guard g(mu);
        std::vector<jolt::sandbox::OutputPart> out;
        for (const auto& e : events) {
            if (e.JobOutput && e.JobOutput->JobId == job) jolt::sandbox::AppendOutput(out, text(e.JobOutput->Data), e.JobOutput->Stderr);
        }
        return out;
    }
};

// A worker started with cli::Worker.
struct RunningWorker {
    gopp::chan<gopp::os::Signal> signals = make_chan<gopp::os::Signal>(4);
    gopp::chan<int> code = make_chan<int>(1);
    std::shared_ptr<Log> log = std::make_shared<Log>();
    std::shared_ptr<WorkerOptions> started = std::make_shared<WorkerOptions>();
    bool waited = false;

    void stop() { signals.send(gopp::os::Interrupt); }
    int wait() {
        waited = true;
        return code.recv();
    }
};

class WorkerTest : public ::testing::Test {
protected:
    std::string base, ws;
    std::unique_ptr<jolt::testing::TestCacheServer> cache;
    std::string schedAddr;
    gopp::chan<bool> schedStop;
    gopp::chan<int> schedCode;
    Log schedLog;
    bool schedRunning = false;
    std::string workerToken, ciToken;
    std::string gcc;
    std::optional<WorkerToolchain> toolchain;
    std::vector<std::shared_ptr<RunningWorker>> workers;
    std::unique_ptr<jolt::cache::LocalCache> clientCache;
    std::unique_ptr<jolt::engine::CpuSlots> clientCpus;

    void SetUp() override {
        auto [home, set] = os::LookupEnv("HOME");
        base = filepath::Join(set ? home.view() : std::string_view("."), ".cache", "jolt-tests",
                              "worker-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name())
                   .str();
        os::RemoveAll(base);
        mkdirAll(base);
        ws = filepath::Join(base, "ws").str();
        jolt::testing::HelperOnPath();
        JOLT_SKIP_WITHOUT_SHARED_CACHE();
        cache = std::make_unique<jolt::testing::TestCacheServer>(filepath::Join(base, "cache").str());
        cache->Start();
        workerToken = cache->Token(Role::worker);
        ciToken = cache->Token(Role::ci);
        // The same tokens in the scheduler's token store (SEC-001).
        jolt::sec::TokenStore store(filepath::Join(base, "sched", "token-store").str());
        mkdirAll(filepath::Join(base, "sched").str());
        ASSERT_TRUE(std::holds_alternative<jolt::sec::TokenInfo>(store.Import(Role::worker, workerToken)));
        ASSERT_TRUE(std::holds_alternative<jolt::sec::TokenInfo>(store.Import(Role::ci, ciToken)));
        writeFile(filepath::Join(base, "sched", "sched.pem").str(), certs::Leaf1);
        writeFile(filepath::Join(base, "sched", "sched.key").str(), certs::LeafKey1);
        writeFile(filepath::Join(base, "ca.pem").str(), certs::Ca1);
        writeFile(filepath::Join(base, "token").str(), workerToken + "\n");
        os::Chmod(filepath::Join(base, "token").str(), 0600);
        auto g = jolt::testing::OnPath("gcc");
        ASSERT_TRUE(g) << "no gcc on PATH";
        gcc = *g;
        auto lc = jolt::cache::LocalCache::Open(filepath::Join(base, "client-cache").str());
        clientCache = std::move(std::get<std::unique_ptr<jolt::cache::LocalCache>>(lc));
        clientCpus = std::make_unique<jolt::engine::CpuSlots>(filepath::Join(base, "client-cpus").str());
    }

    void TearDown() override {
        for (auto& w : workers) {
            if (w->waited) continue;
            w->stop();
            w->stop();
            w->wait();
        }
        stopScheduler();
        cache.reset();
        os::RemoveAll(base);
    }

    void startScheduler(std::uint32_t fingerprintFormatVersion = jolt::ident::FormatVersion) {
        ServeSettings s;
        if (schedAddr.empty()) schedAddr = freeAddress();
        s.listen = schedAddr;
        s.cert = filepath::Join(base, "sched", "sched.pem").str();
        s.key = filepath::Join(base, "sched", "sched.key").str();
        s.token_store = filepath::Join(base, "sched", "token-store").str();
        s.version = "0.1.0";
        s.cluster.heartbeat_interval = 1s;
        s.cluster.fingerprint_format_version = fingerprintFormatVersion;
        schedStop = make_chan<bool>();
        schedCode = make_chan<int>(1);
        auto ready = make_chan<std::string>(1);
        auto stop = schedStop;
        auto code = schedCode;
        Log* log = &schedLog;
        gopp::go([s, log, stop, ready, code] { code.send(RunScheduler(s, *log, stop, [ready](const std::string& a) { ready.send(a); })); });
        ASSERT_EQ(ready.recv(), schedAddr);
        schedRunning = true;
    }
    void stopScheduler() {
        if (!schedRunning) return;
        schedStop.close();
        schedCode.recv();
        schedRunning = false;
    }

    // worker.conf with the scheduler, the cache, the ca, the token file, a
    // local cache, and extra lines.
    std::string config(const std::string& extra, const std::string& name = "worker.conf") {
        std::string f = filepath::Join(base, name).str();
        writeFile(f, std::format("worker {{\n  scheduler = \"https://{}\"\n  cache = \"{}\"\n  ca = \"ca.pem\"\n  token_file = \"token\"\n"
                                 "  cache_dir = \"worker-cache\"\n  cpus = 4\n{}}}\n",
                                 schedAddr, cache->Url(), extra));
        return f;
    }
    std::string gccToolchain() { return std::format("  toolchain {{\n    kind = \"gcc\"\n    driver = \"{}\"\n  }}\n", gcc); }

    std::shared_ptr<RunningWorker> startWorker(const std::string& extra, jolt::cli::WorkerCliOptions o = {}) {
        auto w = std::make_shared<RunningWorker>();
        o.config = config(extra, std::format("worker{}.conf", workers.size()));
        o.signals = w->signals;
        o.env_token = std::optional<std::string>{};
        if (o.cpu_slots_dir.empty()) o.cpu_slots_dir = filepath::Join(base, "cpus").str();  // not the machine's (ENGINE-005)
        if (o.backoff.empty()) o.backoff = {100ms};
        if (!o.sandbox_unavailable) o.sandbox_unavailable = [] { return std::optional<std::string>{}; };
        // Its toolchains' identities kept beforehand, so that it registers
        // within the tests' waits on a busy machine; not in a cache directory
        // the command line names, which DIST002_S03 checks the worker creates.
        if (!o.cache_dir) jolt::testing::KeepWorkerToolchainIdentities(o);
        auto started = w->started;
        auto prev = o.on_start;
        o.on_start = [started, prev](const WorkerOptions& opts) {
            *started = opts;
            if (prev) prev(opts);
        };
        auto log = w->log;
        auto code = w->code;
        gopp::go([o, log, code] { code.send(jolt::cli::Worker(o, *log)); });
        workers.push_back(w);
        return w;
    }

    void write(const std::string& rel, const std::string& content) {
        mkdirAll(filepath::Dir(filepath::Join(ws, rel)));
        writeFile(filepath::Join(ws, rel).str(), content);
    }

    // A job described as jolt build --remote describes it: fingerprinted by
    // the local executor with the chosen toolchain identity, its input tree
    // pushed to the workspace object store.
    struct Described {
        pb::JobDescription desc;
        Digest fingerprint{};
    };
    // With nix, as a client in a Nix shell describes it, resolving through
    // the environment's variables (DIST-005).
    std::shared_ptr<const jolt::ident::NixEnvironment> nix;
    std::vector<std::string> hosts = {"jolttest"};
    Described describe(const std::string& name, const std::vector<std::string>& inputs, std::vector<Value> run, std::vector<std::string> outputs,
                       std::vector<std::pair<Digest, std::string>> generated = {}, std::vector<DependencyArtifact> deps = {}) {
        Described out;
        jolt::dsl::DeclaredJob job;
        job.id = "job#1";
        job.kind = "job";
        job.file = "lib/jolt.build";
        for (const auto& p : inputs) job.inputs.push_back(Value::Path(p));
        for (const auto& [fp, p] : generated) job.inputs.push_back(Value::Generated(jolt::ident::Hex(fp), p));
        job.outputs = std::move(outputs);
        job.run = std::move(run);
        job.hosts = hosts;
        job.resources.cpus = 1;
        job.resources.timeout = 120;
        jolt::dsl::Config cfg;
        cfg.name = "linux-amd64-gcc";
        cfg.attrs["os"] = Value::String(JobOs);
        cfg.attrs["arch"] = Value::String(JobArch);
        cfg.attrs["toolchain"] = Value::String("gcc");
        cfg.exec_os = JobOs;
        cfg.exec_arch = JobArch;
        jolt::engine::RunRequest req;
        req.job = &job;
        req.config = &cfg;
        req.name = name;
        req.task = "lib";
        req.task_dir = "lib";
        for (const auto& [fp, _] : generated) req.producers[jolt::ident::Hex(fp)] = fp;
        req.inspect = true;
        req.lookup_only = true;
        jolt::engine::Executor exec(
            ws, *clientCache, *clientCpus,
            [](const std::string&, const std::string& n) -> std::optional<jolt::dsl::HostDef> {
                static const jolt::dsl::Stmt empty{};
                jolt::dsl::HostDef h;
                h.name = n;
                h.stmt = &empty;
                return h;
            },
            [](const std::string&) {});
        exec.KeepIndexUnchanged();
        if (nix) exec.SetNixEnvironment(nix, true);
        auto spec = toolchain->spec;
        exec.SetToolchainLookup([spec](const jolt::dsl::Config&) -> std::optional<std::variant<jolt::ident::ToolchainSpec, std::string>> { return spec; });
        auto r = exec.Run(req);
        EXPECT_FALSE(r.error) << *r.error;
        EXPECT_TRUE(r.influences);
        jolt::ident::WorkspaceIndex index(ws, filepath::Join(base, "client-index").str());
        auto t = InputTree(inputs, ws, index);
        EXPECT_TRUE(std::holds_alternative<MerkleTree>(t));
        MerkleTree tree = std::get<MerkleTree>(t);
        auto c = jolt::cache::Client::Dial({cache->Url(), std::string(certs::Ca1), ciToken});
        RemoteStore store(*std::get<std::unique_ptr<jolt::cache::Client>>(c), jolt::cache::NewBuildId());
        auto pushed = Push({&tree}, store);
        EXPECT_FALSE(pushed.error);
        Description d;
        d.name = name;
        d.task_instance = "lib";
        d.configuration = cfg.name;
        d.os = JobOs;
        d.arch = JobArch;
        d.fingerprint = r.fingerprint;
        d.influences = *r.influences;
        d.execution = ExecutionOf(req);
        d.execution.input_tree = tree.root;
        d.execution.dependencies = std::move(deps);
        // As the client describes it (DIST-005): with the environment, and
        // nix_toolchain if its toolchain is the environment's Nix toolchain.
        if (nix) {
            d.nix_environment = nix->identity;
            d.nix_toolchain = r.nix_toolchain;
        }
        // The toolchain identity the scheduler chose, which the worker
        // offers (JobDescription.toolchains, DIST-001); not the
        // environment's Nix toolchain.
        if (!d.nix_toolchain) d.toolchains.push_back(d.influences.toolchain);
        out.desc = ToWire(d);
        out.fingerprint = r.fingerprint;
        return out;
    }

    void identify() {
        auto t = IdentifyToolchain(ConfiguredToolchain{"gcc", gcc}, filepath::Join(base, "worker-cache").str());
        ASSERT_TRUE(std::holds_alternative<WorkerToolchain>(t)) << std::get<std::string>(t);
        toolchain = std::get<WorkerToolchain>(t);
    }

    bool sharedHas(const Digest& fp) {
        auto r = cache->Store().GetArtifact(fp);
        return std::holds_alternative<jolt::cache::SharedArtifact>(r);
    }
};

std::string buildId(char c) { return std::string(16, c); }

}  // namespace

// ---------------------------------------------------------------- DIST-002

TEST_F(WorkerTest, DIST002_S01_AWorkerDetectsAndReportsItsToolchains) {
    // gcc and g++ under their names and with a version suffix, on PATH.
    std::string bin = filepath::Join(base, "bin").str();
    mkdirAll(bin);
    auto gxx = jolt::testing::OnPath("g++");
    ASSERT_TRUE(gxx);
    for (const char* n : {"gcc", "gcc-16"}) os::Symlink(gcc, filepath::Join(bin, n).str());
    for (const char* n : {"g++", "g++-16"}) os::Symlink(std::string(*gxx), filepath::Join(bin, n).str());
    auto found = DetectToolchains(bin);
    ASSERT_EQ(found.size(), 2u);
    EXPECT_EQ(found[0].driver, filepath::Join(bin, "gcc").str());
    EXPECT_EQ(found[1].driver, filepath::Join(bin, "gcc-16").str());

    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = bin;
    auto w = startWorker("", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("registered"); })) << schedLog.str() << w->log->str();
    std::string out = w->log->str();
    EXPECT_TRUE(contains(out, std::format("toolchain gcc {} {}", w->started->toolchains.at(0).version, filepath::Join(bin, "gcc").str()))) << out;
    EXPECT_TRUE(contains(out, filepath::Join(bin, "gcc-16").str())) << out;
    std::string sched = schedLog.str();
    // Its identities, OS, architecture and CPUs reach the scheduler.
    EXPECT_TRUE(contains(sched, filepath::Join(bin, "gcc").str())) << sched;
    EXPECT_TRUE(contains(sched, filepath::Join(bin, "gcc-16").str())) << sched;
    EXPECT_TRUE(contains(sched, std::format("{}/{}", JobOs, JobArch))) << sched;
    EXPECT_TRUE(contains(sched, std::format("{} CPUs", jolt::engine::LogicalCpus()))) << sched;
}

TEST_F(WorkerTest, DIST002_S02_AConfiguredToolchainListReplacesDetection) {
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";  // nothing to detect
    auto w = startWorker(gccToolchain(), o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("registered"); })) << w->log->str();
    ASSERT_EQ(w->started->toolchains.size(), 1u);
    EXPECT_EQ(w->started->toolchains[0].path, gcc);
    EXPECT_TRUE(contains(schedLog.str(), "toolchains gcc")) << schedLog.str();
}

TEST_F(WorkerTest, DIST002_S03_CommandLineOptionsOverrideTheFile) {
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.cache_dir = filepath::Join(base, "scratch-jolt").str();
    o.path = "";
    auto w = startWorker(gccToolchain(), o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("registered"); })) << w->log->str();
    EXPECT_EQ(w->started->cache_dir, filepath::Join(base, "scratch-jolt").str());
    EXPECT_TRUE(isDir(filepath::Join(base, "scratch-jolt").str()));
}

TEST_F(WorkerTest, DIST002_S04_AnInvalidConfigurationStopsTheWorker) {
    std::string f = filepath::Join(base, "worker.conf").str();
    writeFile(f, "worker {\n  scheduler = \"http://sched.example:9091\"\n  cache = \"https://cache.example\"\n  token_file = \"token\"\n}\n");
    jolt::cli::WorkerCliOptions o;
    o.config = f;
    Log err;
    EXPECT_NE(jolt::cli::Worker(o, err), 0);
    std::string e = err.str();
    EXPECT_TRUE(contains(e, f)) << e;
    EXPECT_TRUE(contains(e, "http://sched.example:9091")) << e;
    EXPECT_TRUE(contains(e, "https is required")) << e;

    // An unknown setting, and no token, name the file and the setting.
    writeFile(f, "worker {\n  scheduler = \"https://s\"\n  cache = \"https://c\"\n  colour = \"red\"\n}\n");
    Log err2;
    EXPECT_NE(jolt::cli::Worker(o, err2), 0);
    EXPECT_TRUE(contains(err2.str(), "unknown setting \"colour\"")) << err2.str();
    writeFile(f, "worker {\n  scheduler = \"https://s\"\n  cache = \"https://c\"\n}\n");
    o.env_token = std::optional<std::string>{};
    Log err3;
    EXPECT_NE(jolt::cli::Worker(o, err3), 0);
    EXPECT_TRUE(contains(err3.str(), f + ": token_file is missing")) << err3.str();
}

TEST_F(WorkerTest, DIST002_S05_AWorkerWithoutAWorkingSandboxDoesntRegister) {
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    o.sandbox_unavailable = [] { return std::optional<std::string>("user namespaces are disabled; set user.max_user_namespaces to a positive value"); };
    auto w = startWorker(gccToolchain(), o);
    EXPECT_EQ(w->wait(), 1);
    EXPECT_TRUE(w->log->has("user namespaces are disabled; set user.max_user_namespaces")) << w->log->str();
    EXPECT_FALSE(schedLog.has("registered")) << schedLog.str();
}

TEST_F(WorkerTest, DIST002_S09_AWorkerIsNamedByItsHostNameAcrossRestarts) {
    std::string host = os::Hostname().first.str();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    auto w = startWorker(gccToolchain(), o);
    ASSERT_TRUE(eventually([&] { return schedLog.has(std::format("worker {} registered", host)); })) << schedLog.str();
    w->stop();
    EXPECT_EQ(w->wait(), 0);
    // It exits once the scheduler has its Deregister (DIST-002).
    EXPECT_TRUE(schedLog.has(std::format("worker {} deregistered", host))) << schedLog.str();
    auto w2 = startWorker(gccToolchain(), o);
    EXPECT_TRUE(eventually([&] { return schedLog.count(std::format("worker {} ", host)) >= 3 && w2->log->has("registered"); })) << schedLog.str();
    EXPECT_EQ(w2->started->id, host);
}

TEST_F(WorkerTest, DIST002_S10_AConfiguredWorkerIdReplacesTheHostName) {
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"gpu-a\"\n", o);
    EXPECT_TRUE(eventually([&] { return schedLog.has("worker gpu-a registered"); })) << schedLog.str();
}

TEST_F(WorkerTest, DIST002_S11_AWorkerWithAnotherFingerprintFormatVersionIsRefused) {
    startScheduler(jolt::ident::FormatVersion + 1);
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    auto w = startWorker(gccToolchain(), o);
    EXPECT_EQ(w->wait(), 1);
    std::string out = w->log->str();
    EXPECT_TRUE(contains(out, "https://" + schedAddr)) << out;
    EXPECT_TRUE(contains(out, std::format("fingerprint format version {}", jolt::ident::FormatVersion + 1))) << out;
    EXPECT_TRUE(contains(out, std::format("fingerprint format version {}", jolt::ident::FormatVersion))) << out;
}

// A job runs on the worker: staged from the shared cache by tree, run in
// the sandbox, its output streamed, its artifact published under the
// fingerprint the worker computed (DIST-001, DIST-003, CACHE-INV-004).
TEST_F(WorkerTest, DIST001_AJobRunsOnTheWorkerAndItsArtifactIsPublished) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();

    BuildClient c(schedAddr, ciToken);
    c.open(buildId('a'));
    ASSERT_EQ(c.identity(), std::string(reinterpret_cast<const char*>(toolchain->identity.data()), 32));
    write("lib/in.txt", "hello from the client\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("jolttest"), txt("__jolt-test"), txt("copy"), wsPath("lib/in.txt"), outFile("out.txt")},
                        {"out.txt"});
    c.submit(1, job.desc);
    auto f = c.finished(1);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view());
    EXPECT_EQ(text(f->Fingerprint), std::string(reinterpret_cast<const char*>(job.fingerprint.data()), 32));
    EXPECT_EQ(std::string(f->WorkerId.view()), "w1");
    ASSERT_TRUE(sharedHas(job.fingerprint));
    // The artifact holds the job's output file.
    auto client = jolt::cache::Client::Dial({cache->Url(), std::string(certs::Ca1), ciToken});
    auto dl = std::get<std::unique_ptr<jolt::cache::Client>>(client)->DownloadArtifact(job.fingerprint, filepath::Join(base, "downloaded").str());
    ASSERT_TRUE(std::holds_alternative<jolt::cache::Client::Downloaded>(dl));
    EXPECT_EQ(readFile(filepath::Join(base, "downloaded", "out.txt")), "hello from the client\n");
}

// A worker sends what the command wrote to stdout and to stderr apart
// (ENGINE-006 rules 16 and 28, contracts/scheduler.proto JobOutput.stderr).
TEST_F(WorkerTest, ENGINE006_S37_AWorkerSendsTheCommandsStdoutAndStderrApart) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();

    BuildClient c(schedAddr, ciToken);
    c.open(buildId('s'));
    ASSERT_FALSE(c.identity().empty());
    write("lib/in.txt", "in\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"},
                        {txt("jolttest"), txt("__jolt-test"), txt("say"), txt("out:done"), txt("err:warning: deprecated"),
                         arg({Segment(Segment::Kind::text, "file:"), Segment(Segment::Kind::placeholder, "out"), Segment(Segment::Kind::text, "/out.txt")})},
                        {"out.txt"});
    c.submit(1, job.desc);
    auto f = c.finished(1);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view());
    EXPECT_EQ(c.outputParts(1), (std::vector<jolt::sandbox::OutputPart>{{"done\n", false}, {"warning: deprecated\n", true}}));
}

// What a command writes reaches the build's client while it runs, and
// what the client prints after the job ends is the same as before
// (ENGINE-006 rules 16 and 29).
TEST_F(WorkerTest, ENGINE006_S42_AWorkersOutputReachesTheClientWhileTheJobRuns) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();

    BuildClient c(schedAddr, ciToken);
    c.open(buildId('l'));
    ASSERT_FALSE(c.identity().empty());
    write("lib/in.txt", "in\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("jolttest"), txt("__jolt-test"), txt("drip"), txt("2000"), txt("step 1 of 3"), txt("done")}, {});
    c.submit(1, job.desc);
    ASSERT_TRUE(eventually([&] { return c.output(1) == "step 1 of 3\n"; }, 20s)) << c.output(1);
    EXPECT_FALSE(c.finished(1, 0ms)) << "the first line must come before the job is done";
    auto f = c.finished(1);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view());
    EXPECT_EQ(c.outputParts(1), (std::vector<jolt::sandbox::OutputPart>{{"step 1 of 3\ndone\n", false}}));
}

TEST_F(WorkerTest, ENGINE006_StderrIsMarkedOnTheWayToTheClient) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();

    BuildClient c(schedAddr, ciToken);
    c.open(buildId('m'));
    ASSERT_FALSE(c.identity().empty());
    write("lib/in.txt", "in\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("jolttest"), txt("__jolt-test"), txt("drip"), txt("0"), txt("err:warn")}, {});
    c.submit(1, job.desc);
    auto f = c.finished(1);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view());
    EXPECT_EQ(c.outputParts(1), (std::vector<jolt::sandbox::OutputPart>{{"warn\n", true}}));
}

// A job that fails after its command wrote to both streams sends that
// output as one block, and no job line of the worker's own after it: the
// client prints its line (ENGINE-006 rules 7, 8 and 16).
TEST_F(WorkerTest, ENGINE006_AFailedJobsOutputIsTheCommandsAloneWithNoWorkerJobLine) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();

    BuildClient c(schedAddr, ciToken);
    c.open(buildId('n'));
    ASSERT_FALSE(c.identity().empty());
    write("lib/in.txt", "in\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("jolttest"), txt("__jolt-test"), txt("exit"), txt("o"), txt("e"), txt("3")}, {});
    c.submit(1, job.desc);
    auto f = c.finished(1);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->State, pb::JobState::FAILED) << std::string(f->Error.view());
    // The command writes stdout then stderr, but they are two pipes: which
    // one the worker reads first is up to the scheduler of the machine.
    auto parts = c.outputParts(1);
    ASSERT_EQ(parts.size(), 2u);
    if (parts[0].to_stderr) std::swap(parts[0], parts[1]);
    EXPECT_EQ(parts, (std::vector<jolt::sandbox::OutputPart>{{"o\n", false}, {"e\n", true}}));
}

// What the command wrote with the fixed workspace path in it is sent once,
// as written; the client maps the path to its root (ENGINE-006 rule 17).
TEST_F(WorkerTest, ENGINE006_OutputNamingTheFixedWorkspacePathIsSentOnce) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();

    BuildClient c(schedAddr, ciToken);
    c.open(buildId('p'));
    ASSERT_FALSE(c.identity().empty());
    write("lib/in.txt", "in\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("jolttest"), txt("__jolt-test"), txt("drip"), txt("0"), txt("/jolt/ws/a.c: error")}, {});
    c.submit(1, job.desc);
    auto f = c.finished(1);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view());
    EXPECT_EQ(c.outputParts(1), (std::vector<jolt::sandbox::OutputPart>{{"/jolt/ws/a.c: error\n", false}}));
}

// 2000 lines in a second go out in a dozen events at most, unchanged.
TEST(Worker, ENGINE006_AWorkerBatchesOutputEvents) {
    gopp::sync::Mutex mu;
    std::vector<std::pair<std::string, bool>> events;
    std::string all, expected;
    {
        jolt::dist::OutputBatcher b([&](std::string data, bool err) {
            std::lock_guard g(mu);
            all += data;
            events.emplace_back(std::move(data), err);
        });
        for (int k = 0; k < 2000; ++k) {
            std::string line = std::format("line {}\n", k);
            expected += line;
            b.Write(line, false);
            if (k % 200 == 199) gopp::time::Sleep(95ms);  // 2000 lines in about a second
        }
        b.Flush();
        b.Stop();
    }
    std::lock_guard g(mu);
    EXPECT_EQ(all, expected);
    EXPECT_LE(events.size(), 24u);  // batched: 2000 writes, far fewer events, whatever the timer's phase
    for (const auto& e : events) EXPECT_FALSE(e.second);
}

// Stderr and stdout keep their order and their streams, and a batcher that
// was stopped sends nothing more.
TEST(Worker, ENGINE006_ABatcherKeepsStreamsApartAndSendsNothingAfterStop) {
    std::vector<std::pair<std::string, bool>> events;
    jolt::dist::OutputBatcher b([&](std::string data, bool err) { events.emplace_back(std::move(data), err); }, 10s);
    b.Write("a", false);
    b.Write("b", false);
    b.Write("c", true);
    b.Write("d", false);
    b.Flush();
    EXPECT_EQ(events, (std::vector<std::pair<std::string, bool>>{{"ab", false}, {"c", true}, {"d", false}}));
    b.Write("e", false);
    b.Stop();
    b.Flush();
    EXPECT_EQ(events.size(), 3u);
}

// A job whose description claims an influence the worker doesn't stage
// fails with a fingerprint mismatch naming it, and publishes nothing
// (ADR-0006, CACHE-INV-004).
TEST_F(WorkerTest, ADR0006_AFingerprintMismatchFailsTheJobNamingTheInfluence) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('m'));
    c.identity();
    write("lib/in.txt", "the real content\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("jolttest"), txt("__jolt-test"), txt("copy"), wsPath("lib/in.txt"), outFile("out.txt")},
                        {"out.txt"});
    // The client claims another content for its input.
    auto inf = FromWire(*job.desc.Influences);
    auto claimed = std::get<jolt::ident::JobInfluences>(inf);
    claimed.inputs[0].content = jolt::ident::HashBytes("what the client had\n");
    job.desc.Influences = make_ptr<pb::JobInfluences>(ToWire(claimed));
    Digest fp = jolt::ident::Fingerprint(claimed);
    job.desc.Fingerprint = bytes(std::string_view(reinterpret_cast<const char*>(fp.data()), fp.size()));
    c.submit(1, job.desc);
    auto f = c.finished(1);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->State, pb::JobState::FAILED);
    EXPECT_TRUE(contains(std::string(f->Error.view()), "fingerprint mismatch")) << std::string(f->Error.view());
    ASSERT_GE(f->Mismatch.size(), 1u);
    EXPECT_EQ(std::string(f->Mismatch[0]->Name.view()), "input lib/in.txt");
    EXPECT_FALSE(sharedHas(fp));
    EXPECT_FALSE(sharedHas(job.fingerprint));
}

// A host program's dirs, as the client evaluated them
// (JobExecution.host_programs), are resolved on the worker beside the
// program it finds on its PATH: a directory that isn't there, or a pattern
// that matches none, fails the job naming it and the machine (DSL-015).
TEST_F(WorkerTest, DSL015_AHostProgramsDirThatTheWorkerDoesntHaveFailsTheJob) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    write("lib/in.txt", "hello\n");
    std::uint64_t n = 0;
    // One build each: a failed job stops its build.
    for (const std::string& entry : {std::string("../no-such-dir"), std::string("../no-such-*")}) {
        BuildClient c(schedAddr, ciToken);
        c.open(buildId(static_cast<char>('h' + n)));
        c.identity();
        auto job = describe(std::format("lib job out{}.txt", n), {"lib/in.txt"},
                            {txt("jolttest"), txt("__jolt-test"), txt("copy"), wsPath("lib/in.txt"), outFile(std::format("out{}.txt", n))},
                            {std::format("out{}.txt", n)});
        ASSERT_EQ(job.desc.Execution->HostPrograms.size(), 1u);
        job.desc.Execution->HostPrograms[0]->Dirs = gopp::append(gopp::slice<gopp::string>{}, gopp::string(entry));
        c.submit(++n, job.desc);
        auto f = c.finished(n);
        ASSERT_TRUE(f);
        EXPECT_EQ(f->State, pb::JobState::FAILED);
        std::string err(f->Error.view());
        EXPECT_TRUE(contains(err, entry.substr(3))) << err;
        EXPECT_TRUE(contains(err, "of host.jolttest")) << err;
        EXPECT_TRUE(contains(err, entry.ends_with("*") ? "no directory matches" : "doesn't exist on ")) << err;
    }
}

// A job that reads another's artifact: staged on the same worker from its
// local copy, its input from the dependency's tree (DIST-003, DIST-001).
TEST_F(WorkerTest, DIST003_ADependentJobReadsItsDependencysArtifact) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('d'));
    c.identity();
    write("lib/in.txt", "first\n");
    auto a = describe("lib job a.txt", {"lib/in.txt"}, {txt("jolttest"), txt("__jolt-test"), txt("copy"), wsPath("lib/in.txt"), outFile("a.txt")}, {"a.txt"});
    c.submit(1, a.desc);
    std::string hex = jolt::ident::Hex(a.fingerprint);
    DependencyArtifact dep{a.fingerprint, Digest{}, "linux-amd64-gcc/lib/a", 1};
    auto b = describe("lib job b.txt", {}, {txt("jolttest"), txt("__jolt-test"), txt("copy"), arg({Segment(Segment::Kind::path, "a.txt", hex)}), outFile("b.txt")},
                      {"b.txt"}, {{a.fingerprint, "a.txt"}}, {dep});
    c.submit(2, b.desc, {1});
    auto fa = c.finished(1);
    ASSERT_TRUE(fa);
    EXPECT_EQ(fa->State, pb::JobState::SUCCEEDED) << std::string(fa->Error.view());
    auto fb = c.finished(2);
    ASSERT_TRUE(fb);
    EXPECT_EQ(fb->State, pb::JobState::SUCCEEDED) << std::string(fb->Error.view());
    EXPECT_TRUE(sharedHas(b.fingerprint));
}

TEST_F(WorkerTest, DIST002_S06_AToolchainUpgradeIsNoticedBeforeTheNextJob) {
    identify();
    startScheduler();
    // The first worker's gcc is "upgraded" after it registered: its identity
    // now is another.
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    o.identify = [](const WorkerToolchain& t) -> std::variant<WorkerToolchain, std::string> {
        WorkerToolchain n = t;
        n.identity = jolt::ident::HashBytes("gcc after the upgrade");
        return n;
    };
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('u'));
    c.identity();
    write("lib/in.txt", "x\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("jolttest"), txt("__jolt-test"), txt("copy"), wsPath("lib/in.txt"), outFile("out.txt")},
                        {"out.txt"});
    c.submit(1, job.desc);
    // It registers again with the new identity, and the job returns to ready.
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 re-registered"); })) << schedLog.str();
    ASSERT_TRUE(eventually([&] { return !c.returns(1).empty(); })) << schedLog.str();
    EXPECT_TRUE(contains(c.returns(1)[0], "changed")) << c.returns(1)[0];
    // A worker with the old identity runs it.
    jolt::cli::WorkerCliOptions o2;
    o2.path = "";
    startWorker(gccToolchain() + "  id = \"w2\"\n", o2);
    auto f = c.finished(1);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view());
    EXPECT_EQ(std::string(f->WorkerId.view()), "w2");
}

// DIST-002 rules 4, 6 and 8, CXX-010 rule 12: the worker reports its gcc's
// clang-tidy, found on its PATH, with the toolchain, and checks it again
// before staging a job that names a clang-tidy (JobDescription.clang_tidy):
// "upgraded", it registers again and the job returns to ready, and a
// worker whose clang-tidy is still the one the job names runs it.
TEST_F(WorkerTest, CXX010_AClangTidyUpgradeIsNoticedBeforeTheNextJob) {
    auto tidy = jolt::testing::OnPath("clang-tidy");
    if (!tidy) GTEST_SKIP() << "no clang-tidy on PATH";
    identify();
    const std::string path = filepath::Dir(*tidy).str();
    auto found = FindClangTidy(gcc, toolchain->spec, filepath::Join(base, "worker-cache").str(), path);
    ASSERT_TRUE(found);
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = path;
    o.identify = [](const WorkerToolchain& t) -> std::variant<WorkerToolchain, std::string> {
        WorkerToolchain n = t;
        if (n.clang_tidy) n.clang_tidy->identity = jolt::ident::HashBytes("clang-tidy after the upgrade");
        return n;
    };
    auto w1 = startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();
    // It says which clang-tidy it found with the toolchain.
    EXPECT_TRUE(contains(w1->log->str(), " with clang-tidy " + found->exe)) << w1->log->str();
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('t'));
    c.identity();
    write("lib/in.txt", "x\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("jolttest"), txt("__jolt-test"), txt("copy"), wsPath("lib/in.txt"), outFile("out.txt")},
                        {"out.txt"});
    job.desc.ClangTidy = bytes(std::string_view(reinterpret_cast<const char*>(found->identity.data()), found->identity.size()));
    c.submit(1, job.desc);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 re-registered"); })) << schedLog.str() << w1->log->str();
    ASSERT_TRUE(eventually([&] { return !c.returns(1).empty(); })) << schedLog.str();
    EXPECT_TRUE(contains(c.returns(1)[0], "clang-tidy")) << c.returns(1)[0];
    EXPECT_TRUE(contains(c.returns(1)[0], "changed")) << c.returns(1)[0];
    EXPECT_TRUE(w1->log->has("the clang-tidy of toolchain gcc")) << w1->log->str();
    jolt::cli::WorkerCliOptions o2;
    o2.path = path;
    startWorker(gccToolchain() + "  id = \"w2\"\n", o2);
    auto f = c.finished(1);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view());
    EXPECT_EQ(std::string(f->WorkerId.view()), "w2");
}

TEST_F(WorkerTest, DIST002_S07_StoppingDrainsRunningJobs) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('s'));
    c.identity();
    write("lib/in.txt", "x\n");
    for (std::uint64_t j = 1; j <= 2; ++j) {
        auto job = describe(std::format("lib job out{}.txt", j), {"lib/in.txt"},
                            {txt("jolttest"), txt("__jolt-test"), txt("write"), txt("--sleep"), txt("2"), outFile(std::format("out{}.txt", j)), txt("done")},
                            {std::format("out{}.txt", j)});
        c.submit(j, job.desc);
    }
    ASSERT_TRUE(eventually([&] { return c.running(1) && c.running(2); })) << w->log->str();
    w->stop();
    // It takes no new jobs while it drains.
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 draining"); })) << schedLog.str();
    EXPECT_EQ(w->wait(), 0) << w->log->str();
    for (std::uint64_t j = 1; j <= 2; ++j) {
        auto f = c.finished(j, 1s);
        ASSERT_TRUE(f) << j;
        EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view());
        EXPECT_TRUE(sharedHas(jolt::ident::Digest(*jolt::cache::DigestFromBytes(text(f->Fingerprint)))));
    }
    EXPECT_TRUE(eventually([&] { return schedLog.has("worker w1 deregistered"); })) << schedLog.str();
}

TEST_F(WorkerTest, DIST002_S08_ASecondStopRequestStopsAtOnce) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('t'));
    c.identity();
    write("lib/in.txt", "x\n");
    std::vector<Digest> fps;
    for (std::uint64_t j = 1; j <= 2; ++j) {
        auto job = describe(std::format("lib job out{}.txt", j), {"lib/in.txt"},
                            {txt("jolttest"), txt("__jolt-test"), txt("write"), txt("--sleep"), txt("60"), outFile(std::format("out{}.txt", j)), txt("done")},
                            {std::format("out{}.txt", j)});
        fps.push_back(job.fingerprint);
        c.submit(j, job.desc);
    }
    ASSERT_TRUE(eventually([&] { return c.running(1) && c.running(2); })) << w->log->str();
    w->stop();
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 draining"); })) << schedLog.str();
    auto start = std::chrono::steady_clock::now();
    w->stop();
    EXPECT_EQ(w->wait(), 1) << w->log->str();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 20s);
    // Both jobs return to ready on the scheduler and publish nothing.
    for (std::uint64_t j = 1; j <= 2; ++j) {
        ASSERT_TRUE(eventually([&] { return !c.returns(j).empty(); })) << j << schedLog.str();
        EXPECT_TRUE(contains(c.returns(j)[0], "stopped a second time")) << c.returns(j)[0];
    }
    for (const auto& fp : fps) EXPECT_FALSE(sharedHas(fp));
}

// DIST-004: a worker whose scheduler restarts reconnects and registers
// again; the job it was running is reported once it has reconnected.
TEST_F(WorkerTest, DIST002_AWorkerReconnectsAfterTheSchedulerRestarts) {
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();
    stopScheduler();
    ASSERT_TRUE(eventually([&] { return w->log->has("lost the connection"); })) << w->log->str();
    startScheduler();
    EXPECT_TRUE(eventually([&] { return w->log->count("worker w1 registered with") >= 2; })) << w->log->str();
}

// Workers report what they hold (DIST-003): a job whose input tree a
// worker already holds goes to that worker rather than to an empty one.
TEST_F(WorkerTest, DIST003_S04_AJobGoesToAFreeWorkerThatAlreadyHoldsItsData) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str();
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('h'));
    c.identity();
    std::vector<std::string> inputs;
    for (int k = 0; k < 20; ++k) {
        inputs.push_back(std::format("net/include/h{}.h", k));
        write(inputs.back(), std::string(1000, static_cast<char>('a' + k)));
    }
    auto first = describe("net job a.txt", inputs, {txt("jolttest"), txt("__jolt-test"), txt("copy"), wsPath("net/include/h0.h"), outFile("a.txt")}, {"a.txt"});
    c.submit(1, first.desc);
    auto f1 = c.finished(1);
    ASSERT_TRUE(f1);
    ASSERT_EQ(f1->State, pb::JobState::SUCCEEDED) << std::string(f1->Error.view());
    // w2 registers, holding nothing; the next job with the same inputs goes
    // to w1, which holds them.
    startWorker(gccToolchain() + "  id = \"w2\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w2 registered"); })) << schedLog.str();
    auto second = describe("net job b.txt", inputs, {txt("jolttest"), txt("__jolt-test"), txt("copy"), wsPath("net/include/h1.h"), outFile("b.txt")}, {"b.txt"});
    c.submit(2, second.desc);
    auto f2 = c.finished(2);
    ASSERT_TRUE(f2);
    EXPECT_EQ(f2->State, pb::JobState::SUCCEEDED) << std::string(f2->Error.view());
    EXPECT_EQ(std::string(f2->WorkerId.view()), "w1");
}

// A worker that can't upload the artifact returns the job to ready, with a
// cause naming the failed upload (DIST-001 S15).
TEST_F(WorkerTest, DIST001_S15_AWorkerThatCantUploadReturnsTheJobToReady) {
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('f'));
    c.identity();
    write("lib/in.txt", "x\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"},
                        {txt("jolttest"), txt("__jolt-test"), txt("write"), txt("--sleep"), txt("2"), outFile("out.txt"), txt("done")}, {"out.txt"});
    c.submit(1, job.desc);
    ASSERT_TRUE(eventually([&] { return c.running(1); }));
    cache->Stop();  // unreachable while the command runs
    ASSERT_TRUE(eventually([&] { return !c.returns(1).empty(); }, 60s)) << schedLog.str();
    EXPECT_TRUE(contains(c.returns(1)[0], "upload")) << c.returns(1)[0];
}

// ---------------------------------------------------------------- DIST-005

TEST(WorkerDIST005, S14_AFlaggedJobWhoseIdentityIsntTheEnvironmentsNixToolchainNamesBothIdentities) {
    jolt::ident::Digest wanted{}, env{}, has{};
    wanted.fill(0xaa);
    env.fill(0xee);
    has.fill(0xbb);
    WorkerToolchain t;
    t.kind = "gcc";
    t.version = "16.2.0";
    t.path = "/nix/store/0123-gcc-wrapper-16.2.0/bin/g++";
    t.identity = has;
    auto e = NixToolchainMismatch("lib cxx.compile lib/a.o", wanted, env, {t});
    EXPECT_TRUE(e.starts_with("lib cxx.compile lib/a.o: ")) << e;
    EXPECT_NE(e.find(jolt::ident::Hex(wanted)), std::string::npos) << e;
    EXPECT_NE(e.find(jolt::ident::Hex(has)), std::string::npos) << e;
    EXPECT_NE(e.find(jolt::ident::Hex(env)), std::string::npos) << e;
    EXPECT_NE(e.find("gcc 16.2.0"), std::string::npos) << e;
    auto none = NixToolchainMismatch("j", wanted, env, {});
    EXPECT_NE(none.find("has no Nix toolchain"), std::string::npos) << none;
    EXPECT_NE(none.find(jolt::ident::Hex(wanted)), std::string::npos) << none;
}

TEST_F(WorkerTest, DIST005_S22_AWorkerWhoseUserNixDoesntTrustSaysSoAtStart) {
    startScheduler();
    const std::string says = "can only prepare Nix environments whose store paths all come from its Nix configuration's caches";
    // A user the Nix daemon doesn't trust (trusted-users).
    auto untrusted = std::make_shared<jolt::testing::FakeNixStore>();
    untrusted->trusted = false;
    jolt::cli::WorkerCliOptions o;
    o.has_nix = true;
    o.nix_store = untrusted;
    auto w1 = startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str() << w1->log->str();
    EXPECT_TRUE(w1->log->has(says)) << w1->log->str();
    EXPECT_TRUE(w1->log->has("trusted-users")) << w1->log->str();
    // It still registers with Nix: environments from its caches it can prepare.
    EXPECT_TRUE(w1->started->has_nix);
    // A trusted user's worker, or one whose Nix can't say, doesn't say it.
    for (std::optional<bool> trusted : {std::optional<bool>(true), std::optional<bool>()}) {
        auto store = std::make_shared<jolt::testing::FakeNixStore>();
        store->trusted = trusted;
        o.nix_store = store;
        std::string id = trusted ? "w2" : "w3";
        auto w = startWorker(gccToolchain() + "  id = \"" + id + "\"\n", o);
        ASSERT_TRUE(eventually([&] { return schedLog.has("worker " + id + " registered"); })) << schedLog.str() << w->log->str();
        EXPECT_FALSE(w->log->has(says)) << w->log->str();
    }
}

TEST_F(WorkerTest, DIST005_S01_AWorkerResolvesHostProgramsThroughTheExportedPathNotItsOwn) {
    // A host program that only the exported PATH has: "nixsh", a link to
    // the sh of this Nix shell, in a directory that isn't on the worker's
    // own PATH.
    const std::string path = os::Getenv("PATH").str();
    auto sh = jolt::ident::FindOnPath("sh", path);
    if (!sh || !realPath(*sh).starts_with("/nix/store/") || !jolt::testing::OnPath("nix-store")) {
        GTEST_SKIP() << "the test program doesn't run in a Nix shell with sh from it";
    }
    // The worker roots the environment's store paths in the machine's store.
    if (jolt::testing::NixStoreReadOnly()) GTEST_SKIP() << "the machine's Nix store is read-only here";
    std::string bin = filepath::Join(base, "env-bin").str();
    mkdirAll(bin);
    os::Symlink(std::string(*sh), filepath::Join(bin, "nixsh").str());
    ASSERT_FALSE(jolt::testing::OnPath("nixsh"));
    jolt::ident::EnvVars client = {{"PATH", path}};
    auto found = jolt::ident::NixEnvironmentOf({{"PATH", bin + ":" + path}}, client, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<jolt::ident::NixEnvironment>(found)) << std::get<std::string>(found);
    nix = std::make_shared<const jolt::ident::NixEnvironment>(std::get<jolt::ident::NixEnvironment>(found));
    hosts = {"nixsh"};

    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    o.has_nix = true;  // the machine's store, through nix-store
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str() << w->log->str();
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('n'), nix.get());
    ASSERT_FALSE(c.identity().empty());
    write("lib/in.txt", "hello\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("nixsh"), txt("-c"), txt("read l < \"$0\"; echo \"$l!\" > \"$1\""), wsPath("lib/in.txt"), outFile("out.txt")},
                        {"out.txt"});
    // The client identified it by its store path, not its contents.
    auto parsed = FromWire(job.desc);
    ASSERT_TRUE(std::holds_alternative<Description>(parsed));
    const auto& inf = std::get<Description>(parsed).influences;
    ASSERT_EQ(inf.store_hosts.size(), 1u);
    EXPECT_EQ(inf.store_hosts[0].first, "nixsh");
    EXPECT_EQ("/nix/store/" + inf.store_hosts[0].second.store_path + "/" + inf.store_hosts[0].second.path, realPath(*sh));
    c.submit(1, job.desc);
    auto f = c.finished(1);
    ASSERT_TRUE(f) << w->log->str() << schedLog.str();
    EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view()) << w->log->str();
    EXPECT_EQ(text(f->Fingerprint), std::string(reinterpret_cast<const char*>(job.fingerprint.data()), 32));
    EXPECT_TRUE(w->log->has("prepared the Nix environment")) << w->log->str();
    // Its registration and heartbeats report the store paths it roots.
    EXPECT_TRUE(eventually([&] { return !w->started->has_nix || exists(filepath::Join(base, "worker-cache", "worker", "nix-roots").str()); }));
}

TEST_F(WorkerTest, DIST005_S23_DerivationsOverTheMessageLimitReachTheWorkerInBatchesAndItBuildsFromThem) {
    // The environment of this Nix shell's sh, with a local store path
    // "abc123-joltpkgs-host-tools" whose derivations total 40 MiB and an
    // input source the client pushed: the client sends the open without
    // them and then the batches; the scheduler sends the worker batches
    // before the Assign, and the worker builds the store path from its
    // derivation (a store the test controls) and runs the job.
    const std::string path = os::Getenv("PATH").str();
    auto sh = jolt::ident::FindOnPath("sh", path);
    if (!sh || !realPath(*sh).starts_with("/nix/store/") || !jolt::testing::OnPath("nix-store")) {
        GTEST_SKIP() << "the test program doesn't run in a Nix shell with sh from it";
    }
    std::string bin = filepath::Join(base, "env-bin").str();
    mkdirAll(bin);
    os::Symlink(std::string(*sh), filepath::Join(bin, "nixsh").str());
    jolt::ident::EnvVars client = {{"PATH", path}};
    auto found = jolt::ident::NixEnvironmentOf({{"PATH", bin + ":" + path}}, client, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<jolt::ident::NixEnvironment>(found)) << std::get<std::string>(found);
    auto full = std::get<jolt::ident::NixEnvironment>(found);
    full.closure.push_back({"abc123-joltpkgs-host-tools", 100, true, "00-joltpkgs-host-tools.drv"});
    std::sort(full.closure.begin(), full.closure.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    for (int k = 0; k < 10; ++k) full.derivations.push_back({std::format("{:02}-joltpkgs-host-tools.drv", k), std::string(4u << 20, 'd')});
    full.identity = jolt::ident::NixEnvironmentIdentity(full);
    nix = std::make_shared<const jolt::ident::NixEnvironment>(full);
    hosts = {"nixsh"};
    identify();
    startScheduler();
    auto store = std::make_shared<jolt::testing::FakeNixStore>();
    store->outputs["00-joltpkgs-host-tools.drv"] = {"abc123-joltpkgs-host-tools"};
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    o.has_nix = true;
    o.nix_store = store;
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str() << w->log->str();
    BuildClient c(schedAddr, ciToken);
    jolt::ident::NixEnvironment open = full;
    open.derivations.clear();
    c.open(buildId('n'), &open);
    auto batches = SplitNixDerivations(ToWire(full), NixBatchLimit);
    ASSERT_TRUE((std::holds_alternative<std::vector<pb::NixDerivations>>(batches)));
    EXPECT_GE(std::get<std::vector<pb::NixDerivations>>(batches).size(), 3u);
    for (const auto& b : std::get<std::vector<pb::NixDerivations>>(batches)) {
        pb::ClientEvent e;
        e.NixDerivations = make_ptr<pb::NixDerivations>(b);
        ASSERT_FALSE(c.send(e));
    }
    write("lib/in.txt", "hello\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("nixsh"), txt("-c"), txt("read l < \"$0\"; echo \"$l!\" > \"$1\""), wsPath("lib/in.txt"), outFile("out.txt")},
                        {"out.txt"});
    c.submit(1, job.desc);
    auto f = c.finished(1);
    ASSERT_TRUE(f) << w->log->str() << schedLog.str();
    EXPECT_EQ(f->State, pb::JobState::SUCCEEDED) << std::string(f->Error.view()) << w->log->str();
    // Every derivation reached the worker's store, and it built the one
    // that produces the store path.
    std::lock_guard g(store->mu);
    EXPECT_EQ(store->derivations.size(), 10u);
    for (const auto& d : full.derivations) EXPECT_EQ(store->derivations[d.name].size(), d.content.size()) << d.name;
    EXPECT_EQ(store->built, std::vector<std::string>{"00-joltpkgs-host-tools.drv"});
    EXPECT_TRUE(w->log->has("built 1 from their derivations")) << w->log->str();
}

TEST_F(WorkerTest, DIST005_S14_AFlaggedJobWhoseIdentityIsntTheEnvironmentsNixToolchainFailsAtStaging) {
    const std::string path = os::Getenv("PATH").str();
    auto sh = jolt::ident::FindOnPath("sh", path);
    if (!sh || !realPath(*sh).starts_with("/nix/store/") || !jolt::testing::OnPath("nix-store") ||
        !realPath(gcc).starts_with("/nix/store/")) {
        GTEST_SKIP() << "the test program doesn't run in a Nix shell with sh and gcc from it";
    }
    std::string bin = filepath::Join(base, "env-bin").str();
    mkdirAll(bin);
    os::Symlink(std::string(*sh), filepath::Join(bin, "nixsh").str());
    jolt::ident::EnvVars client = {{"PATH", path}};
    auto found = jolt::ident::NixEnvironmentOf({{"PATH", bin + ":" + path}}, client, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<jolt::ident::NixEnvironment>(found)) << std::get<std::string>(found);
    nix = std::make_shared<const jolt::ident::NixEnvironment>(std::get<jolt::ident::NixEnvironment>(found));
    hosts = {"nixsh"};
    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    o.has_nix = true;
    // A store the test controls: it realises the environment wherever the
    // machine's Nix store can only be read, as in a sandboxed job.
    o.nix_store = std::make_shared<jolt::testing::FakeNixStore>();
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str() << w->log->str();
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('m'), nix.get());
    write("lib/in.txt", "hello\n");
    auto job = describe("lib job out.txt", {"lib/in.txt"}, {txt("nixsh"), txt("-c"), txt("read l < \"$0\"; echo \"$l!\" > \"$1\""), wsPath("lib/in.txt"), outFile("out.txt")},
                        {"out.txt"});
    ASSERT_TRUE(job.desc.NixToolchain) << "its toolchain is the environment's Nix toolchain";
    // Flagged, but with an identity that isn't the environment's.
    std::string wanted(32, '\x5a');
    job.desc.Influences->Toolchain = bytes(wanted);
    c.submit(1, job.desc);
    auto f = c.finished(1);
    ASSERT_TRUE(f) << w->log->str() << schedLog.str();
    EXPECT_EQ(f->State, pb::JobState::FAILED) << w->log->str();
    std::string err(f->Error.view());
    jolt::ident::Digest wd{};
    std::copy(wanted.begin(), wanted.end(), wd.begin());
    EXPECT_NE(err.find("lib job out.txt"), std::string::npos) << err;
    EXPECT_NE(err.find(jolt::ident::Hex(wd)), std::string::npos) << err;
    EXPECT_NE(err.find(jolt::ident::Hex(nix->identity)), std::string::npos) << err;
    EXPECT_NE(err.find("whose Nix toolchain is gcc"), std::string::npos) << err;
}

// ---- DIST-005 integration: a real Nix binary cache and the real /nix/store
//
// A store path that only a throwaway file:// binary cache holds: a file
// the test adds to the store, copies with its closure into the cache,
// signed with a throwaway key, and deletes from the store again. The
// worker, with nix_caches naming only that cache and its real
// SystemNixStore, realises it into /nix/store when it prepares the
// environment, and roots it. The worker passes the caches as substituters
// (DIST-002) and no keys: the cache's key is trusted through the Nix
// configuration, here NIX_CONFIG's extra-trusted-public-keys, as a
// deployment would list it among trusted-public-keys (docs/workers.md).
// The daemon accepts substituters and keys from a client only if it trusts
// the user (trusted-users).

namespace {

// nix-store or nix (next to the nix-store on PATH) with args: its output,
// or nothing, with what it printed in failed.
std::optional<std::string> nixRun(const std::string& program, const std::vector<std::string>& args, std::string* failed = nullptr) {
    auto store = jolt::testing::OnPath("nix-store");
    if (!store) return std::nullopt;
    std::string exe = program == "nix-store" ? std::string(*store) : filepath::Join(filepath::Dir(realPath(*store)), program).str();
    std::vector<std::string> argv = {exe};
    argv.insert(argv.end(), args.begin(), args.end());
    jolt::ident::OutputOptions o;
    o.failed_output = failed;
    o.with_stderr = failed != nullptr;
    return jolt::ident::Output(argv, o);
}

}  // namespace

TEST_F(WorkerTest, DIST005_S02_AWorkerRealisesTheEnvironmentFromARealNixBinaryCacheOncePerWorker) {
    const std::string path = os::Getenv("PATH").str();
    auto sh = jolt::ident::FindOnPath("sh", path);
    if (!jolt::testing::OnPath("nix-store") || !isDir("/nix/store")) GTEST_SKIP() << "there is no Nix on this machine";
    std::string why;
    auto info = nixRun("nix", {"--extra-experimental-features", "nix-command", "store", "info"}, &why);
    if (!info || info->find("Trusted: 1") == std::string::npos) {
        GTEST_SKIP() << "the Nix daemon doesn't trust this user, so it ignores the worker's substituters: add the user to trusted-users "
                        "in /etc/nix/nix.conf and restart nix-daemon (nix store info: "
                     << (info ? *info : why) << ")";
    }
    ASSERT_TRUE(sh && realPath(*sh).starts_with("/nix/store/")) << "sh isn't from the Nix store";

    // ---- the throwaway binary cache, with a store path nothing else roots
    std::string cacheDir = filepath::Join(base, "nix-cache").str();
    mkdirAll(cacheDir);
    std::string keyName = std::format("jolt-test-{}", os::Getpid());
    ASSERT_TRUE(nixRun("nix-store", {"--generate-binary-cache-key", keyName, filepath::Join(base, "key.sec").str(), filepath::Join(base, "key.pub").str()}, &why)) << why;
    std::string pub;
    pub = firstLine(filepath::Join(base, "key.pub"));
    std::string payloadFile = filepath::Join(base, "jolt-dist005-payload.txt").str();
    writeFile(payloadFile, std::format("jolt DIST-005 integration {} {}\n", os::Getpid(), std::chrono::system_clock::now().time_since_epoch().count()));
    auto added = nixRun("nix-store", {"--add", payloadFile}, &why);
    ASSERT_TRUE(added) << why;
    std::string payload = added->substr(0, added->find_last_not_of("\n") + 1);
    ASSERT_TRUE(payload.starts_with("/nix/store/")) << payload;
    const std::string payloadName = payload.substr(11);
    std::string rootsDir = filepath::Join(base, "worker-cache", "worker", "nix-roots").str();
    struct Cleanup {
        std::string roots;
        std::string path;
        ~Cleanup() {
            auto [entries, err] = os::ReadDir(roots);
            for (const auto& e : entries) {
                std::string p = filepath::Join(roots, e->Name()).str();
                if (linkTarget(p) == path) os::Remove(p);
            }
            nixRun("nix-store", {"--delete", path});
        }
    } cleanup{rootsDir, payload};
    ASSERT_TRUE(nixRun("nix", {"--extra-experimental-features", "nix-command", "copy", "--to",
                               std::format("file://{}?compression=none&secret-key={}", cacheDir, filepath::Join(base, "key.sec").str()), payload},
                       &why))
        << why;
    ASSERT_TRUE(exists(filepath::Join(cacheDir, payloadName.substr(0, 32) + ".narinfo"))) << "the cache holds it";

    // ---- the build's Nix environment names it, and sh
    std::string bin = filepath::Join(base, "env-bin").str();
    mkdirAll(bin);
    os::Symlink(std::string(*sh), filepath::Join(bin, "nixsh").str());
    jolt::ident::EnvVars client = {{"PATH", path}};
    auto found = jolt::ident::NixEnvironmentOf({{"JOLT_TEST_PAYLOAD", payload}, {"PATH", bin + ":" + path}}, client, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<jolt::ident::NixEnvironment>(found)) << std::get<std::string>(found);
    nix = std::make_shared<const jolt::ident::NixEnvironment>(std::get<jolt::ident::NixEnvironment>(found));
    ASSERT_TRUE(nix->Holds(payloadName));
    hosts = {"nixsh"};

    // ---- gone from the store: only the cache has it
    ASSERT_TRUE(nixRun("nix-store", {"--delete", payload}, &why)) << why;
    ASSERT_FALSE(exists(payload));

    // The cache's key, trusted through the Nix configuration of the
    // worker's process (and of nothing else once the test is done).
    auto [oldConfig, hadConfig] = os::LookupEnv("NIX_CONFIG");
    std::string savedConfig = oldConfig.str();
    os::Setenv("NIX_CONFIG", savedConfig + (savedConfig.empty() ? "" : "\n") + "extra-trusted-public-keys = " + pub);
    struct RestoreConfig {
        bool had;
        std::string value;
        ~RestoreConfig() {
            if (had) os::Setenv("NIX_CONFIG", value);
            else os::Unsetenv("NIX_CONFIG");
        }
    } restore{hadConfig, savedConfig};

    identify();
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    o.has_nix = true;  // the real SystemNixStore: o.nix_store is unset
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n" + std::format("  nix_caches = [\"file://{}\"]\n", cacheDir), o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str() << w->log->str();
    ASSERT_EQ(w->started->nix_caches, std::vector<std::string>{"file://" + cacheDir});
    ASSERT_FALSE(w->started->nix_store) << "no fake store";
    BuildClient c(schedAddr, ciToken);
    c.open(buildId('i'), nix.get());
    ASSERT_FALSE(c.identity().empty());
    write("lib/in.txt", "hello\n");
    auto first = describe("lib job out.txt", {"lib/in.txt"}, {txt("nixsh"), txt("-c"), txt("read l < \"$0\"; echo \"$l!\" > \"$1\""), wsPath("lib/in.txt"), outFile("out.txt")},
                          {"out.txt"});
    c.submit(1, first.desc);
    auto f1 = c.finished(1);
    ASSERT_TRUE(f1) << w->log->str() << schedLog.str();
    EXPECT_EQ(f1->State, pb::JobState::SUCCEEDED) << std::string(f1->Error.view()) << w->log->str();
    // Realised from the cache into the real store, and rooted by the worker.
    EXPECT_TRUE(exists(payload)) << w->log->str();
    EXPECT_TRUE(nixRun("nix-store", {"--check-validity", payload}, &why)) << why;
    bool rooted = false;
    auto [roots, rerr] = os::ReadDir(rootsDir);
    for (const auto& e : roots) rooted = rooted || linkTarget(filepath::Join(rootsDir, e->Name())) == payload;
    EXPECT_TRUE(rooted) << "a root of the worker's in " << rootsDir;
    EXPECT_TRUE(w->log->has("prepared the Nix environment")) << w->log->str();
    EXPECT_TRUE(w->log->has("realised 1 store paths")) << w->log->str();
    // Once per worker: a second job that needs it realises nothing.
    write("lib/in2.txt", "again\n");
    auto second = describe("lib job out2.txt", {"lib/in2.txt"},
                           {txt("nixsh"), txt("-c"), txt("read l < \"$0\"; echo \"$l!\" > \"$1\""), wsPath("lib/in2.txt"), outFile("out2.txt")}, {"out2.txt"});
    c.submit(2, second.desc);
    auto f2 = c.finished(2);
    ASSERT_TRUE(f2) << w->log->str();
    EXPECT_EQ(f2->State, pb::JobState::SUCCEEDED) << std::string(f2->Error.view()) << w->log->str();
    std::string log = w->log->str();
    std::size_t n = 0;
    for (std::size_t at = 0; (at = log.find("prepared the Nix environment", at)) != std::string::npos; ++at) ++n;
    EXPECT_EQ(n, 1u) << log;
}

// ---------------------------------------------------------------- capabilities

// worker.conf's devices block and secrets_dir (SANDBOX-006, SANDBOX-007).
TEST(SANDBOX006, WorkerConfDeclaresDevicesAndTheSecretsDirectory) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: Windows machines offer no devices (SANDBOX-006 rule 7, S06)";
#endif
    std::string dir = filepath::Join(os::TempDir().str(), ("jolt-workerconf-" + std::to_string(os::Getpid()))).str();
    mkdirAll(dir);
    writeFile(filepath::Join(dir, "worker.conf").str(), "worker {\n  scheduler = \"https://s\"\n  cache = \"https://c\"\n  token_file = \"t\"\n"
                                                        "  devices {\n    board1 = \"/dev/ttyUSB0\"\n  }\n  secrets_dir = \"secrets\"\n}\n");
    auto c = LoadWorkerConfig(filepath::Join(dir, "worker.conf").str());
    ASSERT_TRUE(std::holds_alternative<WorkerFileConfig>(c)) << std::get<std::string>(c);
    const auto& w = std::get<WorkerFileConfig>(c);
    ASSERT_EQ(w.devices.size(), 1u);
    EXPECT_EQ(w.devices.at("board1"), std::string("/dev/ttyUSB0"));
    EXPECT_EQ(w.secrets_dir, filepath::Join(filepath::Abs(dir).first, "secrets").str());
    writeFile(filepath::Join(dir, "worker.conf").str(), "worker {\n  devices {\n    use caps.x\n  }\n}\n");
    auto bad = LoadWorkerConfig(filepath::Join(dir, "worker.conf").str());
    ASSERT_TRUE(std::holds_alternative<std::string>(bad));
    EXPECT_TRUE(contains(std::get<std::string>(bad), "a devices block holds")) << std::get<std::string>(bad);
    os::RemoveAll(dir);
}

// On Windows a devices block in worker.conf is an error naming the file and
// its line, and no worker starts (SANDBOX-006 rule 7).
TEST(SANDBOX006, S06_OnWindowsADevicesBlockInWorkerConfIsAnError) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: Linux workers offer devices";
#else
    std::string dir = filepath::Join(os::TempDir().str(), ("jolt-workerconf-win-" + std::to_string(os::Getpid()))).str();
    mkdirAll(dir);
    const std::string conf = filepath::Join(dir, "worker.conf").str();
    writeFile(conf, "worker {\n  scheduler = \"https://s\"\n  cache = \"https://c\"\n  token_file = \"t\"\n"
                    "  devices {\n    probe = \"COM3\"\n  }\n  secrets_dir = \"secrets\"\n}\n");
    auto c = LoadWorkerConfig(conf);
    os::RemoveAll(dir);
    ASSERT_TRUE(std::holds_alternative<std::string>(c));
    const std::string& e = std::get<std::string>(c);
    EXPECT_TRUE(contains(e, conf + ":5:")) << e;
    EXPECT_TRUE(contains(e, "Windows machines offer no devices")) << e;
#endif
}

// Detection on PATH (DIST-002 rule 5): gcc and g++ pairs on Linux and
// macOS, not on Windows, whose C/C++ toolchains are msvc's; the go on PATH
// everywhere, on Windows go.exe in a ";"-separated PATH (ident::FindOnPath).
#if defined(__APPLE__)
// /usr/bin/javac looks for a JDK and isn't in one (JAVA-001 rule 1): /usr
// isn't read as if it were a JDK's home, which takes a minute.
TEST(WorkerDIST002, ApplesJavacIsNoToolchain) {
    const std::string dir = filepath::Join(os::TempDir().str(), "jolt-javac-" + std::to_string(os::Getpid())).str();
    auto id = jolt::dist::IdentifyToolchain(jolt::dist::ConfiguredToolchain{"java", "/usr/bin/javac"}, dir);
    os::RemoveAll(dir);
    ASSERT_TRUE(std::holds_alternative<std::string>(id));
    EXPECT_NE(std::get<std::string>(id).find("Apple's stand-in"), std::string::npos) << std::get<std::string>(id);
}
#endif

TEST(WorkerDIST002, DetectionFindsGoOnPathAndGccPairsOnlyOffWindows) {
    const std::string dir = filepath::Join(os::TempDir().str(), "jolt-detect-" + std::to_string(os::Getpid())).str();
    const std::string a = filepath::Join(dir, "a").str(), b = filepath::Join(dir, "b").str();
    mkdirAll(a);
    mkdirAll(b);
#if defined(_WIN32)
    for (const char* n : {"gcc.exe", "g++.exe"}) writeFile(filepath::Join(a, n).str(), "");
    writeFile(filepath::Join(b, "go.exe").str(), "");
    const std::string path = filepath::ToOS(a).str() + ";" + filepath::ToOS(b).str();
    const std::string go = filepath::Join(b, "go.exe").str();
#else
    for (const char* n : {"gcc", "g++", "go"}) {
        const std::string p = filepath::Join(n == std::string("go") ? b : a, n).str();
        writeFile(p, "");
        os::Chmod(p, 0755);
    }
    const std::string path = a + ":" + b;
    const std::string go = filepath::Join(b, "go").str();
#endif
    auto found = DetectToolchains(path);
    os::RemoveAll(dir);
    std::vector<std::string> kinds;
    for (const auto& t : found) kinds.push_back(t.kind + " " + t.driver);
#if defined(_WIN32)
    EXPECT_EQ(kinds, (std::vector<std::string>{"go " + go}));
#else
    EXPECT_EQ(kinds, (std::vector<std::string>{"gcc " + filepath::Join(a, "gcc").str(), "go " + go}));
#endif
}

// The default configuration file (DIST-002 rule 1): /etc/jolt/worker.conf
// on Linux, %ProgramData%\jolt\worker.conf on Windows, in Jolt's
// /-separated form (DSL-002 rule 10), whatever ProgramData says.
TEST(WorkerDIST002, ADefaultConfigurationFileIsInEtcOrProgramData) {
#if defined(_WIN32)
    auto [saved, was] = os::LookupEnv("ProgramData");
    os::Setenv("ProgramData", "D:\\Data");
    const std::string moved = DefaultWorkerConfig();
    os::Unsetenv("ProgramData");
    const std::string unset = DefaultWorkerConfig();
    if (was) os::Setenv("ProgramData", saved);
    EXPECT_EQ(moved, "D:/Data/jolt/worker.conf");
    EXPECT_EQ(unset, "C:/ProgramData/jolt/worker.conf");
#else
    EXPECT_EQ(DefaultWorkerConfig(), "/etc/jolt/worker.conf");
#endif
}

// The worker registers with the names of the capabilities it offers, never
// a secret's value (DIST-002, SANDBOX-005, SANDBOX-006, SANDBOX-007).
TEST_F(WorkerTest, DIST002_AWorkerRegistersWithTheNamesOfItsCapabilities) {
    mkdirAll(filepath::Join(base, "secrets").str());
    os::Chmod(filepath::Join(base, "secrets").str(), 0700);
    writeFile(filepath::Join(base, "secrets", "release_token").str(), "file-secret-value");
    os::Chmod(filepath::Join(base, "secrets", "release_token").str(), 0600);
    writeFile(filepath::Join(base, "kvm").str(), "");
    os::Chmod(filepath::Join(base, "kvm").str(), 0600);
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    o.kvm_device = filepath::Join(base, "kvm").str();
    o.binfmt_dir = filepath::Join(base, "no-binfmt").str();
    o.environment = std::vector<std::pair<std::string, std::string>>{{"JOLT_SECRET_SIGNING_KEY", "s3cr3t-key"}};
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n  devices {\n    board1 = \"/dev/ttyUSB0\"\n  }\n  secrets_dir = \"" + filepath::Join(base, "secrets").str() +
                             "\"\n",
                         o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str() << w->log->str();
    std::string sched = schedLog.str();
    EXPECT_TRUE(contains(sched, "capabilities device.board1, kvm, secret.release_token, secret.signing_key")) << sched;
    EXPECT_FALSE(contains(sched + w->log->str(), "s3cr3t-key"));
    EXPECT_FALSE(contains(sched + w->log->str(), "file-secret-value"));
}

// When /dev/kvm appears or becomes unusable while the worker runs, it
// registers again, on the same call, with the new list (DIST-002 rule 13).
TEST_F(WorkerTest, DIST002_AWorkerRegistersAgainWhenKvmAppearsOrDisappears) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: /dev/kvm (docs/windows-port.md)";
#else
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    o.kvm_device = filepath::Join(base, "kvm").str();
    o.binfmt_dir = filepath::Join(base, "no-binfmt").str();
    o.environment = std::vector<std::pair<std::string, std::string>>{};
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n", o);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 registered"); })) << schedLog.str() << w->log->str();
    EXPECT_FALSE(schedLog.has("capabilities")) << schedLog.str();
    // It appears.
    writeFile(filepath::Join(base, "kvm").str(), "");
    os::Chmod(filepath::Join(base, "kvm").str(), 0600);
    ASSERT_TRUE(eventually([&] { return schedLog.has("worker w1 re-registered") && schedLog.has("capabilities kvm"); })) << schedLog.str() << w->log->str();
    EXPECT_TRUE(w->log->has("the capabilities of worker w1 changed to kvm: registering again")) << w->log->str();
    // It becomes unusable.
    os::Chmod(filepath::Join(base, "kvm").str(), 0);
    if (!gopp::unix::Access(filepath::Join(base, "kvm").str(), gopp::unix::R_OK_ | gopp::unix::W_OK_)) os::Remove(filepath::Join(base, "kvm").str());  // as root, a mode doesn't stop it
    ASSERT_TRUE(eventually([&] { return schedLog.count("worker w1 re-registered") >= 2; })) << schedLog.str() << w->log->str();
    EXPECT_TRUE(w->log->has("the capabilities of worker w1 changed to none: registering again")) << w->log->str();
    // Registered again on the same call, not reconnected.
    EXPECT_EQ(w->log->count("registered with the scheduler"), 1u) << w->log->str();
    EXPECT_FALSE(w->log->has("lost the connection")) << w->log->str();
#endif
}

// A secrets directory others can read stops the worker before it
// registers, saying to run chmod 700 (SANDBOX-007).
TEST_F(WorkerTest, SANDBOX007_AWorkerWhoseSecretsDirectoryOthersCanReadDoesntRegister) {
    mkdirAll(filepath::Join(base, "secrets").str());
    os::Chmod(filepath::Join(base, "secrets").str(), 0755);
    startScheduler();
    jolt::cli::WorkerCliOptions o;
    o.path = "";
    auto w = startWorker(gccToolchain() + "  id = \"w1\"\n  secrets_dir = \"" + filepath::Join(base, "secrets").str() + "\"\n", o);
    EXPECT_EQ(w->wait(), 1);
    EXPECT_TRUE(w->log->has("chmod 700 " + filepath::Join(base, "secrets").str())) << w->log->str();
    EXPECT_FALSE(schedLog.has("registered")) << schedLog.str();
}

// DIST-001 rule 10, RUST-001 rule 8: a description lists the toolchains a
// job needs in no particular order; of a rust job's C/C++ toolchains, the
// worker tells the configuration's, which links the program, from the host
// configuration's, which links the build scripts when it cross-compiles,
// by the job's toolchain identity.
TEST(WorkerDIST001, AWorkerTellsTheConfigurationsCToolchainFromTheHostConfigurationsWhateverTheirOrder) {
    auto id = [](char c) {
        jolt::ident::Digest d;
        d.fill(static_cast<std::uint8_t>(c));
        return d;
    };
    const jolt::ident::Digest rust = id('R'), config = id('C'), host = id('H');
    const std::string target = "aarch64-unknown-linux-gnu";
    jolt::dist::Description d;
    d.influences.kind = "rust.build";
    d.influences.run = {{jolt::ident::ArgPart{jolt::ident::ArgPart::Kind::text, "--target=" + target}}};
    d.influences.toolchain = jolt::ident::RustJobIdentity(rust, target, config, host);
    for (const auto& [listed, c, h] : {std::tuple{std::vector{config, host}, 0u, 1u}, std::tuple{std::vector{host, config}, 1u, 0u}}) {
        auto r = jolt::dist::CxxToolchainRoles(d, listed, rust, true);
        EXPECT_EQ(r.config, std::optional<std::size_t>(c));
        EXPECT_EQ(r.host, std::optional<std::size_t>(h));
    }
    // One listed: the configuration's alone, the same toolchain for both,
    // or the host configuration's alone (the configuration names none).
    d.influences.toolchain = jolt::ident::RustJobIdentity(rust, target, config, std::nullopt);
    auto r = jolt::dist::CxxToolchainRoles(d, {config}, rust, true);
    EXPECT_EQ(r.config, std::optional<std::size_t>(0));
    EXPECT_FALSE(r.host);
    d.influences.toolchain = jolt::ident::RustJobIdentity(rust, target, config, config);
    r = jolt::dist::CxxToolchainRoles(d, {config}, rust, true);
    EXPECT_EQ(r.config, std::optional<std::size_t>(0));
    EXPECT_EQ(r.host, std::optional<std::size_t>(0));
    d.influences.toolchain = jolt::ident::RustJobIdentity(rust, target, std::nullopt, host);
    r = jolt::dist::CxxToolchainRoles(d, {host}, rust, true);
    EXPECT_FALSE(r.config);
    EXPECT_EQ(r.host, std::optional<std::size_t>(0));
    // A job whose configuration's C/C++ toolchain isn't listed (a task's or
    // the Nix environment's): the one listed is the host configuration's.
    r = jolt::dist::CxxToolchainRoles(d, {host}, rust, false);
    EXPECT_FALSE(r.config);
    EXPECT_EQ(r.host, std::optional<std::size_t>(0));
    // A C/C++ job: its one toolchain is the configuration's.
    jolt::dist::Description c;
    c.influences.kind = "cxx.compile";
    r = jolt::dist::CxxToolchainRoles(c, {config}, std::nullopt, true);
    EXPECT_EQ(r.config, std::optional<std::size_t>(0));
    EXPECT_FALSE(r.host);
}
