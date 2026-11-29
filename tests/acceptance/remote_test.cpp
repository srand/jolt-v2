// End-to-end tests of jolt build --remote (DIST-001, DIST-003, DIST-004,
// ENGINE-005, SEC-001): real builds against a real jolt scheduler and a
// real jolt cache serve in process, over TLS 1.3 with the workspace's ca,
// sharing one token store, and test workers that pose as workers over
// scheduler.proto. A test worker fetches each job's input tree and
// dependency artifacts from the shared cache, as a worker stages them, and
// "runs" the job by writing each output with the job's name and the
// contents of everything it staged, which it uploads to the shared cache.
#include "cache/client.hpp"
#include "cache/testserver.hpp"
#include "dist/remote_store.hpp"
#include "dist/serve.hpp"
#include "dist/stage.hpp"
#include "dist/wire.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"
#include "sec/client.hpp"
#include "sec/testcert.hpp"

#include "scheduler_grpc.pb.hpp"

#include <gopp/bytes.hpp>
#include <gopp/context.hpp>
#include <gopp/grpc.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <sys/stat.h>
#include <unistd.h>

using namespace jolt::engine;
namespace fs = std::filesystem;
namespace pb = jolt::scheduler::v1;
namespace grpc = gopp::grpc;
namespace context = gopp::context;
using gopp::make_ptr;
using gopp::ptr;
using jolt::sec::Role;
using jolt::testing::TestCacheServer;
using namespace std::chrono_literals;

namespace {

const char* rules = R"(host sh

rule shout {
  param src: path
  use host.sh
  job {
    inputs  = [src]
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "while read l; do echo \"$l!\"; done < \"$0\" > ${out}/out.txt", src]
  }
  provides texts += outputs(".txt")
  export out { files = outputs(".txt") }
}

rule count {
  param texts: list<path>
  use host.sh
  job {
    inputs  = texts
    outputs = ["count.txt"]
    run     = ["${host.sh}", "-c", "n=0; while read l; do n=$((n+1)); done < \"$0\"; echo $n > ${out}/count.txt"] + texts
  }
  export out { files = outputs(".txt") }
}

rule pair {
  param a: path
  param b: path
  use host.sh
  job {
    inputs  = [a, b]
    outputs = ["pair.txt"]
    run     = ["${host.sh}", "-c", "cat \"$0\" \"$1\" > ${out}/pair.txt", a, b]
  }
  export out { files = outputs(".txt") }
}

rule fail {
  use host.sh
  job {
    outputs = ["x"]
    run     = ["${host.sh}", "-c", "echo broken >&2; exit 3"]
  }
  export out { files = outputs("") }
}
)";

gopp::slice<gopp::byte> bytes(std::string_view s) {
    auto out = gopp::slice<gopp::byte>::make(s.size());
    if (!s.empty()) std::memcpy(out.data(), s.data(), s.size());
    return out;
}
std::string text(const gopp::slice<gopp::byte>& b) { return std::string(reinterpret_cast<const char*>(b.data()), b.size()); }
bool contains(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

std::string readAll(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
void write(const fs::path& p, const std::string& t) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << t;
}

// A worker over Workers.Work (DIST-002's protocol), in a fiber of its own,
// that reconnects and registers again when its stream ends.
class TestWorker {
public:
    struct Options {
        std::string id;
        std::string os = "linux", arch = "amd64";
        std::string kind = "gcc", version = "13.2.0";
        char identity = 'A';
        std::uint32_t cpus = 4;
    };

    TestWorker(Options o, std::string schedulerAddr, std::string cacheUrl, std::string token, fs::path dir)
        : o_(std::move(o)), addr_(std::move(schedulerAddr)), cacheUrl_(std::move(cacheUrl)), token_(std::move(token)), dir_(std::move(dir)) {
        fs::create_directories(dir_ / "objects");
        gopp::go([this] { loop(); });
    }
    ~TestWorker() {
        stop_.store(true);
        {
            std::lock_guard g(mu_);
            if (cancel_) cancel_();
        }
        while (!done_.load()) gopp::time::Sleep(gopp::time::Millisecond * 10);
    }

    std::string Identity() const { return std::string(32, o_.identity); }
    // The names of the jobs it ran, in order, and the toolchain identities
    // their descriptions named.
    std::vector<std::string> Ran() {
        std::lock_guard g(mu_);
        return ran_;
    }
    std::vector<std::string> Toolchains() {
        std::lock_guard g(mu_);
        return toolchains_;
    }
    std::size_t Assigned() const { return assigned_.load(); }
    bool Registered() const { return registered_.load(); }

    // What a job prints; a job whose name contains "fail" fails.
    std::string output = "warning: unused variable 'x'\n";
    // While set, a job whose name contains hold_ waits before it reports
    // its result.
    void Hold(std::string part) {
        std::lock_guard g(mu_);
        hold_ = std::move(part);
    }
    void Release() {
        std::lock_guard g(mu_);
        hold_.clear();
    }

private:
    Options o_;
    std::string addr_, cacheUrl_, token_;
    fs::path dir_;
    std::atomic<bool> stop_{false}, done_{false}, registered_{false};
    std::atomic<std::size_t> assigned_{0};
    gopp::sync::Mutex mu_;
    context::CancelFunc cancel_;
    std::vector<std::string> ran_, toolchains_;
    std::string hold_;

    void loop() {
        while (!stop_.load()) {
            session();
            registered_.store(false);
            if (!stop_.load()) gopp::time::Sleep(gopp::time::Millisecond * 50);
        }
        done_.store(true);
    }

    void session() {
        gopp::tls::Config cfg;
        cfg.RootCAs = gopp::x509::NewCertPool();
        cfg.RootCAs->AppendCertsFromPEM(std::string(jolt::testing::certs::Ca1));
        auto [cc, err] = grpc::NewClient(addr_, {grpc::WithTransportCredentials(grpc::credentials::NewTLS(cfg)),
                                                 grpc::WithPerRPCCredentials(jolt::sec::BearerCredentials(token_)),
                                                 grpc::WithDefaultCallOptions_MaxCallRecvMsgSize(16 << 20)});
        if (err) return;
        auto [ctx, cancel] = context::WithCancel(context::Background());
        {
            std::lock_guard g(mu_);
            cancel_ = cancel;
        }
        auto [s, serr] = pb::NewWorkersClient(cc)->Work(ctx);
        if (serr) {
            cc->Close();
            return;
        }
        pb::WorkerEvent e;
        auto& r = e.Register = make_ptr<pb::RegisterWorker>();
        r->WorkerId = o_.id;
        r->JoltVersion = "0.0.0-dev";
        r->Platform = make_ptr<pb::Platform>();
        r->Platform->Os = o_.os;
        r->Platform->Arch = o_.arch;
        r->LogicalCpus = o_.cpus;
        r->CpuLimit = o_.cpus;
        r->TotalMemory = 32ULL << 30;
        r->FingerprintFormatVersion = jolt::ident::FormatVersion;
        auto t = make_ptr<pb::OfferedToolchain>();
        t->Kind = o_.kind;
        t->Version = o_.version;
        t->Path = "/usr/bin/g++";
        t->Identity = bytes(Identity());
        r->Toolchains = gopp::append(std::move(r->Toolchains), t);
        if (!s->Send(e)) {
            for (;;) {
                auto [c, rerr] = s->Recv();
                if (rerr) break;
                if (c->Registered) registered_.store(true);
                if (c->Assign) {
                    ++assigned_;
                    run(*s, *c->Assign);
                }
            }
        }
        cancel();
        cc->Close();
    }

    void run(grpc::BidiStreamingClient<pb::WorkerEvent, pb::WorkerCommand>& s, const pb::Assign& a) {
        auto d = jolt::dist::FromWire(*a.Description);
        ASSERT_TRUE(std::holds_alternative<jolt::dist::Description>(d)) << std::get<std::string>(d);
        const auto& desc = std::get<jolt::dist::Description>(d);
        {
            std::lock_guard g(mu_);
            ran_.push_back(desc.name);
            toolchains_.push_back(std::string(desc.influences.toolchain.begin(), desc.influences.toolchain.end()));
        }
        jolt::cache::BuildId build{};
        std::string b = text(a.Attempt->BuildId);
        std::memcpy(build.data(), b.data(), std::min(b.size(), build.size()));
        auto client = jolt::cache::Client::Dial({.url = cacheUrl_, .ca_pem = std::string(jolt::testing::certs::Ca1), .token = token_});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::Client>>(client));
        auto& c = *std::get<std::unique_ptr<jolt::cache::Client>>(client);
        jolt::dist::RemoteStore remote(c, build);
        jolt::dist::DirStore local(dir_ / "objects");
        jolt::dist::Stager stager(local);

        // Staging: the input tree and each dependency artifact's tree.
        fs::path job = dir_ / ("job-" + std::to_string(a.Attempt->JobId) + "-" + std::to_string(a.Attempt->Attempt));
        fs::remove_all(job);
        std::string staged;
        auto place = [&](const jolt::ident::Digest& root, const fs::path& at) -> bool {
            auto f = stager.Fetch(root, remote);
            if (f.error) return false;
            if (stager.Place(root, at)) return false;
            std::vector<fs::path> files;
            for (auto& p : fs::recursive_directory_iterator(at)) {
                if (p.is_regular_file()) files.push_back(p.path());
            }
            std::sort(files.begin(), files.end());
            for (const auto& p : files) staged += fs::relative(p, at).generic_string() + ":" + readAll(p);
            return true;
        };
        auto returned = [&](const std::string& cause) {
            pb::WorkerEvent r;
            r.Returned = make_ptr<pb::AttemptReturned>();
            r.Returned->Attempt = a.Attempt;
            r.Returned->Cause = cause;
            s.Send(r);
        };
        if (!place(desc.execution.input_tree, job / "ws")) return returned("can't fetch the input tree");
        for (const auto& dep : desc.execution.dependencies) {
            if (dep.staged_at != jolt::ident::Hex(dep.producer)) continue;
            if (!place(dep.tree, job / "deps" / dep.staged_at)) return returned("can't fetch a dependency artifact");
        }

        pb::WorkerEvent running;
        running.Running = make_ptr<pb::AttemptRunning>();
        running.Running->Attempt = a.Attempt;
        running.Running->Command = make_ptr<pb::CommandDetail>();
        running.Running->Command->WorkspaceDir = (job / "ws").string();
        s.Send(running);
        if (!output.empty()) {
            pb::WorkerEvent out;
            out.Output = make_ptr<pb::AttemptOutput>();
            out.Output->Attempt = a.Attempt;
            out.Output->Data = bytes(output);
            s.Send(out);
        }
        for (;;) {
            std::string hold;
            {
                std::lock_guard g(mu_);
                hold = hold_;
            }
            if (hold.empty() || !contains(desc.name, hold) || stop_.load()) break;
            gopp::time::Sleep(gopp::time::Millisecond * 20);
        }
        pb::WorkerEvent result;
        result.Result = make_ptr<pb::AttemptResult>();
        result.Result->Attempt = a.Attempt;
        result.Result->RunMs = 1200;
        if (contains(desc.name, "fail")) {
            result.Result->State = pb::JobState::FAILED;
            result.Result->Error = desc.name + ": the command exited with code 3";
            s.Send(result);
            return;
        }
        // The artifact: each output, uploaded under the fingerprint.
        std::vector<jolt::cache::FileEntry> files;
        for (const auto& o : desc.influences.outputs) {
            std::string content = desc.name + "\n" + staged;
            write(job / "out" / o, content);
            files.push_back({o, content.size(), jolt::ident::HashBytes(content), false});
        }
        std::sort(files.begin(), files.end(), [](const auto& x, const auto& y) { return x.path < y.path; });
        pb::WorkerEvent cs;
        cs.CommandSucceeded = make_ptr<pb::AttemptCommandSucceeded>();
        cs.CommandSucceeded->Attempt = a.Attempt;
        cs.CommandSucceeded->Fingerprint = bytes(std::string(desc.fingerprint.begin(), desc.fingerprint.end()));
        s.Send(cs);
        auto up = c.UploadArtifact(build, desc.fingerprint, job / "out", files, output);
        if (up) return returned("can't upload: " + up.String());
        result.Result->State = pb::JobState::SUCCEEDED;
        result.Result->Fingerprint = bytes(std::string(desc.fingerprint.begin(), desc.fingerprint.end()));
        s.Send(result);
    }
};

class RemoteTest : public ::testing::Test {
protected:
    fs::path base, ws, localCache;
    std::unique_ptr<TestCacheServer> cache;
    std::string schedulerAddr;
    std::unique_ptr<gopp::bytes::Buffer> schedulerLog;
    gopp::chan<bool> stopScheduler;
    gopp::chan<int> schedulerExit;
    jolt::dist::SchedulerConfig cluster;
    std::vector<std::unique_ptr<TestWorker>> workers;
    std::string ciToken, devToken, workerToken;
    std::string printed;
    std::optional<int> jobs;  // jolt build -j (ENGINE-005)

    void SetUp() override {
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("remote-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        localCache = base / "cache";
        cache = std::make_unique<TestCacheServer>(base / "server");
        cache->Start();
        ciToken = cache->Token(Role::ci);
        devToken = cache->Token(Role::developer);
        workerToken = cache->Token(Role::worker);
        cluster.no_worker_wait = 1s;
        cluster.jolt_version = "0.0.0-dev";
    }
    void TearDown() override {
        workers.clear();
        stopSchedulerNow();
        cache.reset();
        std::error_code ec;
        fs::remove_all(base, ec);
    }

    // jolt scheduler, with the cache's certificate and token store, on
    // listen, or a free loopback port.
    void startScheduler(std::string listen = {}) {
        jolt::dist::ServeSettings s;
        s.listen = listen.empty() ? jolt::testing::FreeAddr() : listen;
        s.cert = (base / "server" / "tls" / "cache.pem").string();
        s.key = (base / "server" / "tls" / "cache.key").string();
        s.token_store = cache->Config().TokenStore().string();
        s.cluster = cluster;
        s.version = "0.0.0-dev";
        schedulerLog = std::make_unique<gopp::bytes::Buffer>();
        stopScheduler = gopp::make_chan<bool>();
        schedulerExit = gopp::make_chan<int>(1);
        auto ready = gopp::make_chan<std::string>(1);
        auto* log = schedulerLog.get();
        auto stop = stopScheduler;
        auto exit = schedulerExit;
        gopp::go([s, log, stop, exit, ready] { exit.send(jolt::dist::RunScheduler(s, *log, stop, [ready](const std::string& a) { ready.send(a); })); });
        schedulerAddr = ready.recv();
    }
    void stopSchedulerNow() {
        if (!schedulerLog) return;
        stopScheduler.close();
        schedulerExit.recv();
        schedulerLog.reset();
    }

    TestWorker& worker(TestWorker::Options o, const std::string& token = {}) {
        workers.push_back(std::make_unique<TestWorker>(o, schedulerAddr, cache->Url(), token.empty() ? workerToken : token, base / ("worker-" + o.id)));
        for (int i = 0; i < 500 && !workers.back()->Registered(); ++i) gopp::time::Sleep(gopp::time::Millisecond * 10);
        EXPECT_TRUE(workers.back()->Registered());
        return *workers.back();
    }

    // The workspace: gen shouts in.txt and counts its lines; pair reads a
    // and b; bad fails; huge is a directory of recipes discovery walks.
    void workspace(bool scheduler = true, std::string extraConfigs = "") {
        std::string w = "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"build/rules\"\n  ca             = \"certs/ca.pem\"\n";
        w += "  cache { url = \"" + cache->Url() + "\" }\n";
        if (scheduler) w += "  scheduler { url = \"https://" + schedulerAddr + "\" }\n";
        w += "}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n" + extraConfigs;
        write(ws / "jolt.workspace", w);
        write(ws / "certs" / "ca.pem", std::string(jolt::testing::certs::Ca1));
        write(ws / "build/rules/test.rules", rules);
        write(ws / "gen/in.txt", "a\nb\n");
        write(ws / "gen/jolt.build", "task gen {\n  use rule.shout { src = \"in.txt\" }\n  use rule.count\n}\n");
        write(ws / "two/a.txt", "first\n");
        write(ws / "two/b.txt", "second\n");
        write(ws / "two/other.txt", "not an input\n");
        write(ws / "two/jolt.build", "task pair {\n  use rule.pair {\n    a = \"a.txt\"\n    b = \"b.txt\"\n  }\n}\n");
        write(ws / "bad/jolt.build", "task fail {\n  use rule.fail\n}\n");
        write(ws / "huge/jolt.build", "task huge {\n  use rule.shout { src = \"h.txt\" }\n}\n");
        write(ws / "huge/h.txt", "h\n");
    }

    SessionResult build(std::vector<std::string> requests, const std::string& token, bool remote = true, int verbosity = 0,
                        std::function<void(const std::string&)> beforeParse = {}, int priority = 0) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = localCache;
        o.remote = remote;
        o.priority = priority;
        o.jobs = jobs;
        o.verbosity = verbosity;
        o.print = [this](const std::string& s) { printed += s; };
        o.before_parse = std::move(beforeParse);
        o.token = SessionOptions::TokenSource{token.empty() ? std::nullopt : std::optional<std::string>(token), base / "no-token-file"};
        o.shared_timeout = 2000ms;
        o.remote_backoff = std::vector<std::chrono::milliseconds>{50ms, 100ms, 200ms};
        o.remote_timeout = 2000ms;
        // A client outside a Nix shell (DIST-005): these test workers pose
        // as workers without Nix, so the jobs are DIST-001's.
        o.environment = jolt::ident::ProcessEnvironment();
        std::erase_if(*o.environment, [](const auto& kv) { return kv.first == "IN_NIX_SHELL"; });
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The sum of what the debug level's push lines say was pushed.
    std::size_t pushed() const {
        std::size_t n = 0;
        std::istringstream in(printed);
        for (std::string l; std::getline(in, l);) {
            if (!l.starts_with("push ")) continue;
            auto at = l.find(" asked about, ");
            if (at != std::string::npos) n += std::stoul(l.substr(at + 14));
        }
        return n;
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// DIST-001
// ---------------------------------------------------------------------------

TEST_F(RemoteTest, DIST001_ABuildRunsItsJobsOnWorkersAndPlacesTheirArtifacts) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    auto r = build({"gen"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(w.Ran().size(), 2u);
    // The count job read the shout job's artifact, which the worker staged
    // from the shared cache (DIST-003); its artifact is in .jolt/out.
    std::string count = readAll(ws / ".jolt/out/linux-amd64-gcc/gen/out/count.txt");
    EXPECT_TRUE(contains(count, "count")) << count;
    EXPECT_TRUE(contains(count, "out.txt:")) << count;
    // The shout job's artifact, staged for the count job, has the input
    // the client pushed.
    EXPECT_TRUE(contains(count, "gen/in.txt:a\nb\n")) << count;
    // Every executing job was looked up in the shared cache again: a second
    // build runs nothing.
    auto again = build({"gen"}, ciToken);
    ASSERT_EQ(again.exit_code, 0) << errors(again);
    EXPECT_EQ(w.Ran().size(), 2u);
}

TEST_F(RemoteTest, DIST001_S01_TheFirstJobReachesTheClusterBeforeDiscoveryFinishes) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    std::atomic<bool> before{false};
    auto r = build({"gen"}, ciToken, true, 0, [&](const std::string& file) {
        if (file != "huge/jolt.build") return;
        // Discovery of huge is slow: the cluster already has a job.
        for (int i = 0; i < 1000 && w.Assigned() == 0; ++i) gopp::time::Sleep(gopp::time::Millisecond * 10);
        before.store(w.Assigned() > 0);
    });
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(before.load());
}

TEST_F(RemoteTest, DIST001_S02_OnlyChangedWorkspaceFilesArePushed) {
    startScheduler();
    workspace();
    worker({.id = "w1"});
    auto first = build({"pair"}, ciToken, true, 2);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_EQ(pushed(), 4u) << printed;  // a.txt, b.txt, two/ and the root, but not other.txt (DIST-003-S01)
    write(ws / "two/a.txt", "edited\n");
    auto second = build({"pair"}, ciToken, true, 2);
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_EQ(pushed(), 3u) << printed;  // the edited file and the tree objects above it
}

TEST_F(RemoteTest, DIST001_S04_ADeveloperWithAReadOnlyTokenCanPushWorkspaceObjects) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    auto r = build({"pair"}, devToken, true, 2);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_GT(pushed(), 0u);
    EXPECT_EQ(w.Ran().size(), 1u);
    // The developer client uploads no artifact: no write was refused.
    EXPECT_FALSE(contains(printed, "uploading")) << printed;
}

TEST_F(RemoteTest, DIST001_S06_JobsGoOnlyToWorkersWithTheBuildsToolchainIdentity) {
    startScheduler();
    workspace();
    std::vector<TestWorker*> as;
    for (const char* id : {"a1", "a2", "a3"}) as.push_back(&worker({.id = id, .identity = 'A'}));
    auto& b = worker({.id = "b1", .identity = 'B'});
    auto r = build({"gen", "pair"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::size_t ran = 0;
    for (auto* a : as) {
        ran += a->Ran().size();
        for (const auto& t : a->Toolchains()) EXPECT_EQ(t, std::string(32, 'A'));
    }
    EXPECT_EQ(ran, 3u);
    EXPECT_TRUE(b.Ran().empty());
}

TEST_F(RemoteTest, DIST001_S07_AJobNoWorkerCanRunFailsAfterTheNoWorkerWait) {
    startScheduler();
    workspace(true, "config windows-amd64-msvc {\n  os        = \"windows\"\n  arch      = \"amd64\"\n  toolchain = \"msvc\"\n}\n");
    worker({.id = "w1"});
    auto r = build({"pair@windows-amd64-msvc"}, ciToken);
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_TRUE(contains(errors(r), "windows/amd64")) << errors(r);
    EXPECT_TRUE(contains(errors(r), "msvc")) << errors(r);
    EXPECT_TRUE(contains(errors(r), "pair")) << errors(r);
}

TEST_F(RemoteTest, DIST001_S10_ADeveloperCantRaiseThePriorityOfABuild) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    auto r = build({"pair"}, devToken, true, 0, {}, 3);
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(contains(errors(r), "priority 3")) << errors(r);
    EXPECT_TRUE(contains(errors(r), "at most 0")) << errors(r);
    EXPECT_EQ(w.Assigned(), 0u);
    // A priority outside -10 to 10 too.
    auto out = build({"pair"}, ciToken, true, 0, {}, 11);
    EXPECT_EQ(out.exit_code, 2);
    EXPECT_TRUE(contains(errors(out), "11")) << errors(out);
    // A ci token may.
    auto ci = build({"pair"}, ciToken, true, 0, {}, 5);
    EXPECT_EQ(ci.exit_code, 0) << errors(ci);
}

TEST_F(RemoteTest, DIST001_S11_AWorkersOutputIsShownOnTheClient) {
    startScheduler();
    workspace();
    worker({.id = "w1"});
    auto r = build({"pair"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(contains(printed, "succeeded pair@linux-amd64-gcc job pair.txt (1.2 s)\nwarning: unused variable 'x'\n")) << printed;
}

TEST_F(RemoteTest, DIST001_S12_AnArtifactOnlyInTheLocalCacheIsBuiltAgainOnTheCluster) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    // A local build without a token: its artifacts are only in the local cache.
    auto local = build({"gen"}, "", false);
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    auto r = build({"gen"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(w.Ran().size(), 2u);
}

TEST_F(RemoteTest, DIST001_S18_AClientWithAnotherFingerprintFormatVersionIsRefusedWhenItOpensTheBuild) {
    cluster.fingerprint_format_version = jolt::ident::FormatVersion + 1;
    startScheduler();
    workspace();
    auto r = build({"pair"}, ciToken);
    EXPECT_EQ(r.exit_code, 2);
    std::string e = errors(r);
    EXPECT_TRUE(contains(e, schedulerAddr)) << e;
    EXPECT_TRUE(contains(e, std::to_string(jolt::ident::FormatVersion))) << e;
    EXPECT_TRUE(contains(e, std::to_string(jolt::ident::FormatVersion + 1))) << e;
}

TEST_F(RemoteTest, DIST001_AJobThatFailsOnAWorkerFailsTheBuild) {
    startScheduler();
    workspace();
    worker({.id = "w1"});
    auto r = build({"fail"}, ciToken);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_TRUE(contains(errors(r), "the command exited with code 3")) << errors(r);
}

TEST_F(RemoteTest, DIST001_AnUnreachableSchedulerExitsWith2AfterEveryAttempt) {
    startScheduler();
    workspace();
    stopSchedulerNow();
    auto r = build({"pair"}, ciToken);
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(contains(errors(r), "unreachable")) << errors(r);
}

// ---------------------------------------------------------------------------
// DIST-004: a scheduler restart
// ---------------------------------------------------------------------------

TEST_F(RemoteTest, DIST004_S05_AClientResubmitsItsBuildAfterASchedulerRestart) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    w.Hold("count");
    std::string listen = schedulerAddr;
    auto done = gopp::make_chan<SessionResult>(1);
    gopp::go([this, done] { done.send(build({"gen"}, ciToken, true, 2)); });
    // The shout job has succeeded and the count job is running.
    for (int i = 0; i < 1000 && w.Assigned() < 2; ++i) gopp::time::Sleep(gopp::time::Millisecond * 10);
    ASSERT_EQ(w.Assigned(), 2u);
    stopSchedulerNow();
    startScheduler(listen);
    w.Release();
    SessionResult r = done.recv();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(contains(printed, "resubmitting")) << printed;
    // The shout job didn't run again; the count job ran once more.
    auto ran = w.Ran();
    EXPECT_EQ(std::count_if(ran.begin(), ran.end(), [](const std::string& n) { return n.ends_with(" out.txt"); }), 1)
        << ran.size();
}

// ---------------------------------------------------------------------------
// ENGINE-005 and SEC-001: errors before the build starts
// ---------------------------------------------------------------------------

TEST_F(RemoteTest, ENGINE005_S02_RemoteWithoutASchedulerIsAnError) {
    workspace(false);
    auto r = build({"pair"}, ciToken);
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_EQ(errors(r), "--remote needs a scheduler in jolt.workspace\n");
}

TEST_F(RemoteTest, ENGINE005_WithRemoteMinusJDoesntCountJobsSentToTheCluster) {
    startScheduler();
    workspace();
    // Two workers of one CPU each, whose jobs wait until released: both
    // independent jobs run at once on the cluster, although -j is 1.
    auto& w1 = worker({.id = "w1", .cpus = 1});
    auto& w2 = worker({.id = "w2", .cpus = 1});
    w1.Hold(".txt");
    w2.Hold(".txt");
    jobs = 1;
    auto done = gopp::make_chan<SessionResult>(1);
    gopp::go([this, done] { done.send(build({"gen", "pair"}, ciToken)); });
    for (int i = 0; i < 1000 && w1.Assigned() + w2.Assigned() < 2; ++i) gopp::time::Sleep(gopp::time::Millisecond * 10);
    EXPECT_EQ(w1.Assigned() + w2.Assigned(), 2u) << "two jobs running on the cluster at once";
    w1.Release();
    w2.Release();
    SessionResult r = done.recv();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(w1.Ran().size() + w2.Ran().size(), 3u);  // gen's two jobs and pair's
}

TEST_F(RemoteTest, SEC001_S08_ATokenFileOthersCanReadIsRefused) {
    startScheduler();
    workspace();
    fs::path file = base / "token";
    write(file, ciToken + "\n");
    ::chmod(file.c_str(), 0644);
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"pair"};
    o.cache_dir = localCache;
    o.remote = true;
    o.token = SessionOptions::TokenSource{std::nullopt, file};
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(contains(errors(r), file.string())) << errors(r);
    EXPECT_TRUE(contains(errors(r), "chmod 600")) << errors(r);
}

TEST_F(RemoteTest, SEC001_S10_WithoutATokenRemoteExitsWith2) {
    startScheduler();
    workspace();
    auto r = build({"pair"}, "");
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(contains(errors(r), "no token is configured")) << errors(r);
}
