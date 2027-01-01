// End-to-end tests of jolt build --remote (DIST-001, DIST-003, DIST-004,
// ENGINE-005, SEC-001): real builds against a real jolt scheduler and a
// real jolt cache serve in process, over TLS 1.3 with the workspace's ca,
// sharing one token store, and test workers that pose as workers over
// scheduler.proto. A test worker fetches each job's input tree and
// dependency artifacts from the shared cache, as a worker stages them, and
// "runs" the job by writing each output with the job's name and the
// contents of everything it staged, which it uploads to the shared cache.
#include "cache/client.hpp"
#include "cache/remote.hpp"
#include "cache/testserver.hpp"
#include "dist/client.hpp"
#include "dist/remote_store.hpp"
#include "dist/serve.hpp"
#include "dist/stage.hpp"
#include "dist/wire.hpp"
#include "dist/worker_toolchains.hpp"
#include "dsl/config.hpp"
#include "engine/session.hpp"
#include "ident/rust.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"
#include "sec/client.hpp"
#include "sec/testcert.hpp"

#include "scheduler_grpc.pb.hpp"
#include "util/clock.hpp"

#include <gopp/bytes.hpp>
#include <gopp/context.hpp>
#include <gopp/grpc.hpp>
#include <gopp/os.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <optional>
#include <sstream>

#include <sys/stat.h>

using namespace jolt::engine;
using namespace jolt::testing;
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

rule text.shout {
  param src: path
  use host.sh
  job {
    inputs  = [src]
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "while read l; do echo \"$l!\"; done < \"$0\" > ${out}/out.txt", src]
  }
  provide texts += outputs(".txt")
  export out { files = outputs(".txt") }
}

rule text.count {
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
    run     = ["${host.sh}", "-c", "for f in \"$0\" \"$1\"; do while read l; do echo \"$l\"; done < \"$f\"; done > ${out}/pair.txt", a, b]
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

std::string readAll(const std::string& p) {
    return ReadFile(p);
}
void writeAt(const std::string& p, const std::string& t) {
    WriteFile(p, t);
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
        // An identity of its own for its toolchain, instead of 32 times
        // identity's character: the client's gcc's (DIST-001 rule 27).
        std::string real_identity = {};
        // More toolchains it reports, by kind, each with an identity of
        // 32 times its character.
        std::vector<std::pair<std::string, char>> more = {};
        // The triples of its toolchains, by their identities' characters
        // (OfferedToolchain.triple, DIST-002); empty for the others.
        std::map<char, std::string> triples = {};
        // The clang-tidy identities of its toolchains, by their identities'
        // characters, each 32 times its character (OfferedToolchain.clang_tidy,
        // CXX-010 rule 12); none for the others.
        std::map<char, char> tidies = {};
    };

    TestWorker(Options o, std::string schedulerAddr, std::string cacheUrl, std::string token, std::string dir)
        : o_(std::move(o)), addr_(std::move(schedulerAddr)), cacheUrl_(std::move(cacheUrl)), token_(std::move(token)), dir_(std::move(dir)) {
        MkdirAll(Join(dir_, "objects"));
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

    std::string Identity() const { return o_.real_identity.empty() ? std::string(32, o_.identity) : o_.real_identity; }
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
    // The descriptions of the jobs it ran, in order.
    std::vector<jolt::dist::Description> Descriptions() {
        std::lock_guard g(mu_);
        return descriptions_;
    }
    std::size_t Assigned() const { return assigned_.load(); }
    bool Registered() const { return registered_.load(); }

    // What a job prints; a job whose name contains "fail" fails.
    std::string output = "warning: unused variable 'x'\n";
    // What it prints on stderr after output, if anything (ENGINE-006 rule
    // 28).
    std::string err_output;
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
    // While set, a job whose name contains part waits after it reported
    // that its command succeeded, before it uploads (ENGINE-006 rule 14);
    // Holding says whether one waits there now.
    void HoldUpload(std::string part) {
        std::lock_guard g(mu_);
        holdUpload_ = std::move(part);
    }
    void ReleaseUpload() {
        std::lock_guard g(mu_);
        holdUpload_.clear();
    }
    bool HoldingUpload() const { return holdingUpload_.load(); }

private:
    Options o_;
    std::string addr_, cacheUrl_, token_;
    std::string dir_;
    std::atomic<bool> stop_{false}, done_{false}, registered_{false};
    std::atomic<std::size_t> assigned_{0};
    gopp::sync::Mutex mu_;
    context::CancelFunc cancel_;
    std::vector<std::string> ran_, toolchains_;
    std::vector<jolt::dist::Description> descriptions_;
    std::string hold_;
    std::string holdUpload_;
    std::atomic<bool> holdingUpload_{false};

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
        if (auto tr = o_.triples.find(o_.identity); tr != o_.triples.end()) t->Triple = tr->second;
        if (auto ti = o_.tidies.find(o_.identity); ti != o_.tidies.end()) t->ClangTidy = bytes(std::string(32, ti->second));
        r->Toolchains = gopp::append(std::move(r->Toolchains), t);
        for (const auto& [kind, c] : o_.more) {
            auto m = make_ptr<pb::OfferedToolchain>();
            m->Kind = kind;
            m->Version = kind == "rust" ? "1.80.0" : o_.version;
            m->Path = "/usr/bin/" + kind;
            m->Identity = bytes(std::string(32, c));
            if (auto tr = o_.triples.find(c); tr != o_.triples.end()) m->Triple = tr->second;
            r->Toolchains = gopp::append(std::move(r->Toolchains), m);
        }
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
            descriptions_.push_back(desc);
        }
        jolt::cache::BuildId build{};
        std::string b = text(a.Attempt->BuildId);
        std::memcpy(build.data(), b.data(), std::min(b.size(), build.size()));
        auto client = jolt::cache::Client::Dial({.url = cacheUrl_, .ca_pem = std::string(jolt::testing::certs::Ca1), .token = token_});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::Client>>(client));
        auto& c = *std::get<std::unique_ptr<jolt::cache::Client>>(client);
        jolt::dist::RemoteStore remote(c, build);
        jolt::dist::DirStore local(Join(dir_, "objects"));
        jolt::dist::Stager stager(local);

        // Staging: the input tree and each dependency artifact's tree.
        std::string job = Join(dir_, "job-" + std::to_string(a.Attempt->JobId) + "-" + std::to_string(a.Attempt->Attempt));
        RemoveAll(job);
        std::string staged;
        auto place = [&](const jolt::ident::Digest& root, const std::string& at) -> bool {
            auto f = stager.Fetch(root, remote);
            if (f.error) return false;
            if (stager.Place(root, at)) return false;
            std::vector<std::string> files;
            for (const auto& rel : WalkTree(at)) {
                if (IsRegular(Join(at, rel))) files.push_back(rel);
            }
            std::sort(files.begin(), files.end());
            for (const auto& rel : files) staged += rel + ":" + readAll(Join(at, rel));
            return true;
        };
        auto returned = [&](const std::string& cause) {
            pb::WorkerEvent r;
            r.Returned = make_ptr<pb::AttemptReturned>();
            r.Returned->Attempt = a.Attempt;
            r.Returned->Cause = cause;
            s.Send(r);
        };
        if (!place(desc.execution.input_tree, Join(job, "ws"))) return returned("can't fetch the input tree");
        for (const auto& dep : desc.execution.dependencies) {
            if (dep.staged_at != jolt::ident::Hex(dep.producer)) continue;
            if (!place(dep.tree, Join(job, "deps", dep.staged_at))) return returned("can't fetch a dependency artifact");
        }

        pb::WorkerEvent running;
        running.Running = make_ptr<pb::AttemptRunning>();
        running.Running->Attempt = a.Attempt;
        running.Running->Command = make_ptr<pb::CommandDetail>();
        running.Running->Command->WorkspaceDir = Join(job, "ws");
        s.Send(running);
        if (!output.empty()) {
            pb::WorkerEvent out;
            out.Output = make_ptr<pb::AttemptOutput>();
            out.Output->Attempt = a.Attempt;
            out.Output->Data = bytes(output);
            s.Send(out);
        }
        if (!err_output.empty()) {
            pb::WorkerEvent out;
            out.Output = make_ptr<pb::AttemptOutput>();
            out.Output->Attempt = a.Attempt;
            out.Output->Data = bytes(err_output);
            out.Output->Stderr = true;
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
            // A directory output (DSL-008), such as rust.crates' crates/:
            // one file in it.
            const std::string file = o.ends_with("/") ? o + "file" : o;
            writeAt(Join(job, "out", file), content);
            files.push_back({file, content.size(), jolt::ident::HashBytes(content), false});
        }
        std::sort(files.begin(), files.end(), [](const auto& x, const auto& y) { return x.path < y.path; });
        pb::WorkerEvent cs;
        cs.CommandSucceeded = make_ptr<pb::AttemptCommandSucceeded>();
        cs.CommandSucceeded->Attempt = a.Attempt;
        cs.CommandSucceeded->Fingerprint = bytes(std::string(desc.fingerprint.begin(), desc.fingerprint.end()));
        s.Send(cs);
        for (;;) {
            std::string hold;
            {
                std::lock_guard g(mu_);
                hold = holdUpload_;
            }
            if (hold.empty() || !contains(desc.name, hold) || stop_.load()) break;
            holdingUpload_.store(true);
            gopp::time::Sleep(gopp::time::Millisecond * 20);
        }
        holdingUpload_.store(false);
        auto up = c.UploadArtifact(build, desc.fingerprint, Join(job, "out"), files, output);
        if (up) return returned("can't upload: " + up.String());
        result.Result->State = pb::JobState::SUCCEEDED;
        result.Result->Fingerprint = bytes(std::string(desc.fingerprint.begin(), desc.fingerprint.end()));
        s.Send(result);
    }
};

class RemoteTest : public WorkspaceTest {
protected:
    std::string localCache;
    std::unique_ptr<TestCacheServer> cache;
    std::string schedulerAddr;
    std::unique_ptr<gopp::bytes::Buffer> schedulerLog;
    gopp::chan<bool> stopScheduler;
    gopp::chan<int> schedulerExit;
    jolt::dist::SchedulerConfig cluster;
    std::vector<std::unique_ptr<TestWorker>> workers;
    std::string ciToken, devToken, workerToken;
    std::optional<int> jobs;  // jolt build -j (ENGINE-005)
    std::optional<gopp::chan<int>> interrupts;  // the user's (ENGINE-003)
    bool remoteOnly = false;                     // --remote-only (DIST-001, DIST-007)
    // The build mode, which replaces build()'s remote and remoteOnly, the
    // option as given, and the user's client.conf (DIST-007, DSL-026).
    std::optional<BuildMode> mode;
    std::string modeOption;
    std::optional<std::string> clientConf;
    std::optional<std::vector<std::pair<std::string, std::string>>> environment;  // MAKEFLAGS (ENGINE-005)
    // The lines of the jobs that executed commands, and their output on
    // its streams, if set (ENGINE-006 rule 28).
    bool captureJobs = false;
    std::vector<std::pair<std::string, std::vector<jolt::sandbox::OutputPart>>> jobsPrinted;
    gopp::sync::Mutex printedMu;
    // The output window and --mute (ENGINE-006 rules 29 and 31), and the
    // build's status, if set.
    bool window = false, mute = false;
    std::function<void(const BuildStatus&)> onStatus;
    // What the build printed so far, while it runs.
    std::string printedNow() {
        std::lock_guard g(printedMu);
        return printed;
    }

    void SetUp() override {
        makeWorkspace("remote-");
        localCache = Join(base, "cache");
        JOLT_SKIP_WITHOUT_SHARED_CACHE();
        cache = std::make_unique<TestCacheServer>(Join(base, "server"));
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
        RemoveAll(base);
    }

    // jolt scheduler, with the cache's certificate and token store, on
    // listen, or a free loopback port.
    void startScheduler(std::string listen = {}) {
        jolt::dist::ServeSettings s;
        s.listen = listen.empty() ? jolt::testing::FreeAddr() : listen;
        s.cert = Join(base, "server", "tls", "cache.pem");
        s.key = Join(base, "server", "tls", "cache.key");
        s.token_store = cache->Config().TokenStore();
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

    // Whether the client can run the build's jobs itself: on macOS, the
    // configurations and the test workers are then for macOS.
    bool clientRuns = false;

    TestWorker& worker(TestWorker::Options o, const std::string& token = {}) {
        if (OnMacOS && clientRuns) {
            o.os = "macos";
            o.arch = "arm64";
        }
        workers.push_back(std::make_unique<TestWorker>(o, schedulerAddr, cache->Url(), token.empty() ? workerToken : token, Join(base, "worker-" + o.id)));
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
        writeAt(Join(ws, "jolt.workspace"), clientRuns ? OfThisMachine(w) : w);
        writeAt(Join(ws, "certs", "ca.pem"), std::string(jolt::testing::certs::Ca1));
        writeAt(Join(ws, "build/rules/test.rules"), rules);
        writeAt(Join(ws, "gen/in.txt"), "a\nb\n");
        writeAt(Join(ws, "gen/jolt.build"), "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
        writeAt(Join(ws, "two/a.txt"), "first\n");
        writeAt(Join(ws, "two/b.txt"), "second\n");
        writeAt(Join(ws, "two/other.txt"), "not an input\n");
        writeAt(Join(ws, "two/jolt.build"), "task pair {\n  use rule.pair {\n    a = \"a.txt\"\n    b = \"b.txt\"\n  }\n}\n");
        writeAt(Join(ws, "bad/jolt.build"), "task fail {\n  use rule.fail\n}\n");
        writeAt(Join(ws, "huge/jolt.build"), "task huge {\n  use rule.text.shout { src = \"h.txt\" }\n}\n");
        writeAt(Join(ws, "huge/h.txt"), "h\n");
    }

    SessionResult build(std::vector<std::string> requests, const std::string& token, bool remote = true, int verbosity = 0,
                        std::function<void(const std::string&)> beforeParse = {}, int priority = 0) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = localCache;
        if (mode) o.mode = mode;
        else if (remote) o.mode = remoteOnly ? BuildMode::remote_only : BuildMode::remote;
        o.mode_option = modeOption;
        o.client_config = clientConf;
        o.priority = priority;
        o.jobs = jobs;
        o.interrupts = interrupts;
        o.verbosity = verbosity;
        o.environment = environment;
        o.print = [this](const std::string& s) {
            std::lock_guard g(printedMu);
            printed += s;
        };
        if (captureJobs) {
            o.print_job = [this](const std::string& line, const std::vector<jolt::sandbox::OutputPart>& output) {
                std::lock_guard g(printedMu);
                jobsPrinted.emplace_back(line, output);
            };
        }
        o.window = window;
        o.mute = mute;
        o.status = onStatus;
        o.before_parse = std::move(beforeParse);
        o.token = SessionOptions::TokenSource{token.empty() ? std::nullopt : std::optional<std::string>(token), Join(base, "no-token-file")};
        // The product's own timeouts for the shared cache (CACHE-002) and
        // the scheduler's answer to an open or attach, not shorter ones: a
        // loaded machine can delay a call to the in-process servers by
        // seconds.
        o.shared_timeout = jolt::cache::SharedCacheOptions{}.timeout;
        o.remote_backoff = std::vector<std::chrono::milliseconds>{50ms, 100ms, 200ms};
        o.remote_timeout = jolt::dist::RemoteOptions{}.answer_timeout;
        o.remote_clang_tidy_wait = 1000ms;  // as the scheduler's no-worker wait (CXX-010 rule 12)
        // jolt.workspace names no Nix shell (DIST-005): these test workers
        // pose as workers without Nix, so the jobs are DIST-001's.
        return RunSession(o);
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
    std::string count = readAll(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt"));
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
    writeAt(Join(ws, "two/a.txt"), "edited\n");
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

// The rust tests of DIST-001 (S28 to S30): PATH with dir first, or without
// the directories that hold a rustc, and the package tool, whose build
// script makes it a rust job that needs the host's toolchain when it
// cross-compiles (RUST-001 rule 8).
namespace {

struct RustPath {
    std::string old;
    explicit RustPath(const std::string& dir) : old(gopp::os::Getenv("PATH").view()) {
        std::string path = dir;
        std::size_t k = 0;
        while (k <= old.size()) {
            std::size_t c = old.find(':', k);
            std::string d = old.substr(k, c == std::string::npos ? std::string::npos : c - k);
            if (!d.empty() && (!dir.empty() || !IsRegular(Join(d, "rustc")))) path += (path.empty() ? "" : ":") + d;
            if (c == std::string::npos) break;
            k = c + 1;
        }
        gopp::os::Setenv("PATH", path);
    }
    ~RustPath() { gopp::os::Setenv("PATH", old); }
};

jolt::ident::Digest identityOf(char c) {
    jolt::ident::Digest d;
    d.fill(static_cast<std::uint8_t>(c));
    return d;
}

void rustPackage(const std::string& ws) {
    writeAt(Join(ws, "tool/jolt.build"), "task tool {\n  use rule.rust.executable\n}\n");
    writeAt(Join(ws, "tool/Cargo.toml"), "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    writeAt(Join(ws, "tool/Cargo.lock"), "version = 4\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
    writeAt(Join(ws, "tool/build.rs"), "fn main() {}\n");
    writeAt(Join(ws, "tool/src/main.rs"), "fn main() {}\n");
}

}  // namespace

// DIST-001 rule 10 and S28, RUST-001 rule 8: a rust job that
// cross-compiles (the target riscv64gc-unknown-linux-gnu, on workers whose
// rustc's host triple is aarch64-unknown-linux-gnu), whose execution
// platform, linux arm64, isn't the client's, linux amd64, gets the C/C++
// toolchain of the builtin configuration host of its kind chosen among the
// workers of its execution platform, not of the client's. Its description
// lists the identities of its three toolchains, in no particular order,
// and the worker of that platform that reports them all runs it.
TEST_F(RemoteTest, DIST001_S28_ACrossCompilingRustJobGetsTheHostToolchainOfItsExecutionPlatform) {
    auto host = jolt::dsl::HostConfig();
    if (auto* e = std::get_if<std::string>(&host)) GTEST_SKIP() << *e;
    // The configuration's C/C++ toolchain is of another kind than host's,
    // so that the two have different identities.
    const std::string hostKind = std::get<jolt::dsl::Config>(host).attrs.at("toolchain").Plain();
    const std::string other = hostKind == "gcc" ? "clang" : "gcc";
    RustPath path(FakeRustToolchain(Join(base, "rust"), {"x86_64-unknown-linux-gnu", "riscv64gc-unknown-linux-gnu"}));
    startScheduler();
    workspace(true, "config linux-arm64 {\n  os        = \"linux\"\n  arch      = \"arm64\"\n  toolchain = [\"" + other + "\", \"rust-riscv\"]\n}\n");
    writeAt(Join(ws, "build/rules/rust.rules"), "toolchain rust-riscv : rust { target = \"riscv64gc-unknown-linux-gnu\" }\n");
    rustPackage(ws);
    // x1, of the client's platform, has the host's kind and the rust
    // toolchain; a1, of linux arm64, the configuration's C/C++ toolchain
    // (C), the rust toolchain (R) and one of the host's kind (H).
    auto& x1 = worker({.id = "x1", .kind = hostKind, .identity = 'A', .more = {{"rust", 'R'}},
                       .triples = {{'A', "x86_64-linux-gnu"}, {'R', "aarch64-unknown-linux-gnu"}}});
    auto& a1 = worker({.id = "a1", .arch = "arm64", .kind = other, .identity = 'C', .more = {{"rust", 'R'}, {hostKind, 'H'}},
                       .triples = {{'C', "riscv64-linux-gnu"}, {'R', "aarch64-unknown-linux-gnu"}, {'H', "aarch64-linux-gnu"}}});
    auto r = build({"tool@linux-arm64"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(x1.Ran().empty());
    bool built = false;
    for (const auto& d : a1.Descriptions()) {
        if (d.influences.kind != "rust.build") continue;
        built = true;
        std::vector<jolt::ident::Digest> listed = d.toolchains, want = {identityOf('C'), identityOf('R'), identityOf('H')};
        std::sort(listed.begin(), listed.end());
        std::sort(want.begin(), want.end());
        EXPECT_EQ(listed, want) << d.name;
        EXPECT_EQ(d.influences.toolchain,
                  jolt::ident::RustJobIdentity(identityOf('R'), "riscv64gc-unknown-linux-gnu", identityOf('C'), identityOf('H')))
            << d.name;
    }
    EXPECT_TRUE(built) << printed;
}

// DIST-001 rule 10 and S29, RUST-001 rule 8: a client without rustc builds
// for aarch64-unknown-linux-gnu on workers whose rustc has that host
// triple: the job doesn't cross-compile, so it needs no toolchain of the
// configuration host.
TEST_F(RemoteTest, DIST001_S29_ARustJobForItsExecutionPlatformsHostTripleDoesntCrossCompileWhateverTheClientHas) {
    auto host = jolt::dsl::HostConfig();
    if (auto* e = std::get_if<std::string>(&host)) GTEST_SKIP() << *e;
    const std::string hostKind = std::get<jolt::dsl::Config>(host).attrs.at("toolchain").Plain();
    const std::string other = hostKind == "gcc" ? "clang" : "gcc";
    RustPath path("");  // no rustc
    startScheduler();
    workspace(true, "config linux-arm64 {\n  os        = \"linux\"\n  arch      = \"arm64\"\n  toolchain = [\"" + other + "\", \"rust\"]\n}\n");
    rustPackage(ws);
    auto& a1 = worker({.id = "a1", .arch = "arm64", .kind = other, .identity = 'C', .more = {{"rust", 'R'}, {hostKind, 'H'}},
                       .triples = {{'C', "aarch64-linux-gnu"}, {'R', "aarch64-unknown-linux-gnu"}, {'H', "aarch64-linux-gnu"}}});
    auto r = build({"tool@linux-arm64"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    bool built = false;
    for (const auto& d : a1.Descriptions()) {
        if (d.influences.kind != "rust.build") continue;
        built = true;
        std::vector<jolt::ident::Digest> listed = d.toolchains, want = {identityOf('C'), identityOf('R')};
        std::sort(listed.begin(), listed.end());
        std::sort(want.begin(), want.end());
        EXPECT_EQ(listed, want) << d.name;
        EXPECT_EQ(d.influences.toolchain, jolt::ident::RustJobIdentity(identityOf('R'), "aarch64-unknown-linux-gnu", identityOf('C'), std::nullopt))
            << d.name;
    }
    EXPECT_TRUE(built) << printed;
}

// DIST-001 rule 10 and S30, RUST-001 rule 8: the client's rustc has the
// host triple x86_64-unknown-linux-gnu, the job's target, but the workers
// of its execution platform, linux arm64, have a rustc of host triple
// aarch64-unknown-linux-gnu: the job cross-compiles, and needs the
// configuration host's toolchain of that platform.
TEST_F(RemoteTest, DIST001_S30_ARustJobCrossCompilesWhenItsExecutionPlatformsRustcHasAnotherHostTriple) {
    auto host = jolt::dsl::HostConfig();
    if (auto* e = std::get_if<std::string>(&host)) GTEST_SKIP() << *e;
    const std::string hostKind = std::get<jolt::dsl::Config>(host).attrs.at("toolchain").Plain();
    const std::string other = hostKind == "gcc" ? "clang" : "gcc";
    RustPath path(FakeRustToolchain(Join(base, "rust"), {"x86_64-unknown-linux-gnu"}));
    startScheduler();
    workspace(true, "config amd64-on-arm {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"" + other +
                        "\", \"rust\"]\n  exec {\n    os   = \"linux\"\n    arch = \"arm64\"\n  }\n}\n");
    rustPackage(ws);
    auto& a1 = worker({.id = "a1", .arch = "arm64", .kind = other, .identity = 'C', .more = {{"rust", 'R'}, {hostKind, 'H'}},
                       .triples = {{'C', "x86_64-linux-gnu"}, {'R', "aarch64-unknown-linux-gnu"}, {'H', "aarch64-linux-gnu"}}});
    auto r = build({"tool@amd64-on-arm"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    bool built = false;
    for (const auto& d : a1.Descriptions()) {
        if (d.influences.kind != "rust.build") continue;
        built = true;
        std::vector<jolt::ident::Digest> listed = d.toolchains, want = {identityOf('C'), identityOf('R'), identityOf('H')};
        std::sort(listed.begin(), listed.end());
        std::sort(want.begin(), want.end());
        EXPECT_EQ(listed, want) << d.name;
        EXPECT_EQ(d.influences.toolchain,
                  jolt::ident::RustJobIdentity(identityOf('R'), "x86_64-unknown-linux-gnu", identityOf('C'), identityOf('H')))
            << d.name;
    }
    EXPECT_TRUE(built) << printed;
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

TEST_F(RemoteTest, ENGINE006_S37_AJobThatRanOnAWorkerHasItsStdoutAndStderrApart) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    w.output = "done\n";
    w.err_output = "warning: deprecated\n";
    captureJobs = true;
    auto r = build({"pair"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_EQ(jobsPrinted.size(), 1u) << printed;
    EXPECT_EQ(jobsPrinted[0].first, "succeeded pair@linux-amd64-gcc job pair.txt (1.2 s)\n");
    EXPECT_EQ(jobsPrinted[0].second, (std::vector<jolt::sandbox::OutputPart>{{"done\n", false}, {"warning: deprecated\n", true}}));
}

TEST_F(RemoteTest, ENGINE006_S42_AWorkersJobIsInTheWindowWhileItRuns) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    w.output.clear();
    // On stderr, with a path of the fixed workspace path (ENGINE-006 rule
    // 17), and then the job holds until the window showed it.
    w.err_output = "/jolt/ws/two/a.txt: step 1 of 3\n";
    w.Hold("pair");
    window = true;
    const std::string expected = "pair@linux-amd64-gcc job pair.txt: " + ws + "/two/a.txt: step 1 of 3";
    gopp::sync::Mutex mu;
    bool seen = false;
    const auto started = jolt::util::SteadyClock::now();
    onStatus = [&](const BuildStatus& s) {
        std::lock_guard g(mu);
        if (!s.window.empty() && s.window.back() == expected && !contains(printedNow(), "succeeded pair@")) seen = true;
        if (seen || jolt::util::SteadyClock::now() - started > 20s) w.Release();
    };
    auto r = build({"pair"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::lock_guard g(mu);
    EXPECT_TRUE(seen) << printed;
}

// Rule 14 for a job on a worker: once its command has succeeded there
// (JobCommandSucceeded), it counts as succeeded, not running, while the
// worker uploads its artifact; its line comes when it has finished.
TEST_F(RemoteTest, ENGINE006_Rule14_AWorkersJobCountsAsSucceededOnceItsCommandSucceeded) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    w.HoldUpload("pair");
    gopp::sync::Mutex mu;
    std::optional<BuildStatus> held;  // a status while the worker holds the upload
    bool printedEarly = false;
    const auto started = jolt::util::SteadyClock::now();
    onStatus = [&](const BuildStatus& s) {
        std::lock_guard g(mu);
        // The latest while it holds: the client learns of the command's
        // success a moment after the worker said it.
        if (w.HoldingUpload()) {
            held = s;
            printedEarly = printedEarly || contains(printedNow(), "succeeded pair@");
        }
        if ((held && held->running == 0) || jolt::util::SteadyClock::now() - started > 20s) w.ReleaseUpload();
    };
    auto r = build({"pair"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::lock_guard g(mu);
    ASSERT_TRUE(held.has_value()) << printed;
    EXPECT_EQ(held->running, 0u) << "still running while the worker uploads";
    EXPECT_EQ(held->failed, 0u);
    EXPECT_GE(held->succeeded, 1u);
    EXPECT_FALSE(printedEarly) << "its line comes once it has finished\n" << printed;
    EXPECT_TRUE(contains(printed, "succeeded pair@linux-amd64-gcc job pair.txt (")) << printed;
}

TEST_F(RemoteTest, ENGINE006_S48_MuteHidesASucceededRemoteJobsOutput) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    w.output = "step 1 of 3\n";
    mute = true;
    window = true;  // --mute shows no window, whatever the terminal
    gopp::sync::Mutex mu;
    std::vector<std::vector<std::string>> windows;
    onStatus = [&](const BuildStatus& s) {
        std::lock_guard g(mu);
        windows.push_back(s.window);
    };
    captureJobs = true;
    auto r = build({"pair"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_EQ(jobsPrinted.size(), 1u) << printed;
    EXPECT_TRUE(jobsPrinted[0].first.starts_with("succeeded pair@linux-amd64-gcc job pair.txt (")) << jobsPrinted[0].first;
    EXPECT_TRUE(jobsPrinted[0].second.empty());
    {
        std::lock_guard g(mu);
        for (const auto& win : windows) EXPECT_TRUE(win.empty()) << win.front();
    }
    // Without print_job, the line alone.
    captureJobs = false;
    jobsPrinted.clear();
    w.output = "step 2 of 3\n";
    writeAt(Join(ws, "two/a.txt"), "changed\n");
    auto again = build({"pair"}, ciToken);
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_TRUE(contains(printed, "succeeded pair@linux-amd64-gcc job pair.txt (")) << printed;
    EXPECT_FALSE(contains(printed, "step 2 of 3")) << printed;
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

// ---------------------------------------------------------------------------
// DIST-001 rules 25 to 37: the client runs the jobs of its build that would
// wait. Its jobs run in its own sandbox, as a local build's.
// ---------------------------------------------------------------------------

namespace {

// Whether the client can run jobs here, as a local build would.
std::optional<std::string> clientCantRun() {
    if (auto why = jolt::sandbox::Unavailable()) return *why;
    if (!jolt::testing::OnPath("g++")) return std::string("no g++ for the configuration's toolchain");
    return std::nullopt;
}

// The identity of the client's gcc, the first on PATH, as a worker beside
// it computes it (DIST-002, ADR-0006): a worker that reports it has the
// client's toolchain. Empty if there is none.
std::string clientGcc(const std::string& cacheDir) {
    const std::string path(gopp::os::Getenv("PATH").view());
    for (const auto& t : jolt::dist::DetectToolchains(path)) {
        if (t.kind != "gcc") continue;
        auto w = jolt::dist::IdentifyToolchain(t, cacheDir, path);
        if (auto* id = std::get_if<jolt::dist::WorkerToolchain>(&w)) return std::string(id->identity.begin(), id->identity.end());
        return {};
    }
    return {};
}

}  // namespace

// The worker has one CPU, which the first of the two independent jobs
// holds until the client has run the other one: the client doesn't wait
// for it (S31), and with a ci token its artifact is in the shared cache
// under the fingerprint a worker would give it, so that another client
// with an empty local cache runs nothing (S35). The worker reports the
// client's gcc: the client has the toolchain identity the scheduler chose.
TEST_F(RemoteTest, DIST001_S31_S35_TheClientRunsAJobTheBusyClusterWouldMakeWaitAndPublishesIt) {
    if (auto why = clientCantRun()) GTEST_SKIP() << *why;
    clientRuns = true;
    const std::string gcc = clientGcc(Join(base, "ident"));
    if (gcc.empty()) GTEST_SKIP() << "no gcc on PATH";
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 1, .real_identity = gcc});
    w.Hold(".txt");
    std::atomic<bool> before{false};
    gopp::go([this, &w, &before] {
        // Released once the client has run the other job.
        for (int i = 0; i < 3000; ++i) {
            std::string p = printedNow();
            if (contains(p, "succeeded pair@") || contains(p, "succeeded huge@")) break;
            gopp::time::Sleep(gopp::time::Millisecond * 10);
        }
        before.store(w.Ran().size() == 1);
        w.Release();
    });
    auto r = build({"pair", "huge"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(before.load()) << "the client's job finished while the worker held its own";
    ASSERT_EQ(w.Ran().size(), 1u);
    // The client's job ran in its own sandbox: its artifact is the real
    // command's output, not a test worker's.
    if (contains(w.Ran()[0], "pair")) {
        EXPECT_EQ(readAll(Join(ws, ".jolt/out/linux-amd64-gcc/huge/out/out.txt")), "h!\n");
    } else {
        EXPECT_EQ(readAll(Join(ws, ".jolt/out/linux-amd64-gcc/pair/out/pair.txt")), "first\nsecond\n");
    }
    // S35: another client, with an empty local cache, runs nothing.
    RemoveAll(localCache);
    auto again = build({"pair", "huge"}, ciToken);
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(w.Ran().size(), 1u);
    EXPECT_FALSE(contains(printed, "succeeded pair@")) << printed;
    EXPECT_FALSE(contains(printed, "succeeded huge@")) << printed;
}

// S32 at the level of a build: a free worker with enough CPUs gets every
// job, the client none, although it could run them.
TEST_F(RemoteTest, DIST001_S32_AFreeWorkerGetsTheJobsBeforeTheClient) {
    const std::string gcc = clientGcc(Join(base, "ident"));
    if (gcc.empty()) GTEST_SKIP() << "no gcc on PATH";
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 8, .real_identity = gcc});
    auto r = build({"pair", "huge", "gen"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(w.Ran().size(), 4u);
}

// S37: no worker can run the build's jobs, here because the only worker of
// linux/amd64 has no CPU for them, and the client can: they run there and
// don't fail after the no-worker wait (1 s here).
TEST_F(RemoteTest, DIST001_S37_AJobThatOnlyTheClientCanRunDoesntFailAfterTheWait) {
    if (auto why = clientCantRun()) GTEST_SKIP() << *why;
    clientRuns = true;
    const std::string gcc = clientGcc(Join(base, "ident"));
    if (gcc.empty()) GTEST_SKIP() << "no gcc on PATH";
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 0, .real_identity = gcc});
    auto r = build({"gen"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(w.Ran().empty());
    EXPECT_EQ(readAll(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
}

// Rules 10 and 27 for a zig toolchain: the client's zig has the identity
// the scheduler chose, the only worker's, which has no CPU for the zig.build
// job, so the job runs on the client.
TEST_F(RemoteTest, DIST001_ZIG001_TheClientTakesAZigJobWhenItsZigHasTheChosenIdentity) {
    if (auto why = clientCantRun()) GTEST_SKIP() << *why;
    clientRuns = true;
    const std::string path(gopp::os::Getenv("PATH").view());
    std::string identity, version;
    for (const auto& t : jolt::dist::DetectToolchains(path)) {
        if (t.kind != "zig") continue;
        auto w = jolt::dist::IdentifyToolchain(t, Join(base, "ident"), path);
        ASSERT_TRUE(std::holds_alternative<jolt::dist::WorkerToolchain>(w)) << std::get<std::string>(w);
        const auto& id = std::get<jolt::dist::WorkerToolchain>(w);
        identity.assign(id.identity.begin(), id.identity.end());
        version = id.version;
    }
    if (identity.empty()) GTEST_SKIP() << "no zig on PATH: the Zig rules aren't tested (ZIG-001)";
    startScheduler();
    workspace(true, "config linux-amd64-zig {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"zig\"]\n}\n");
    writeAt(Join(ws, "hello/main.zig"), "const std = @import(\"std\");\n\npub fn main() void {\n    std.debug.print(\"hello\\n\", .{});\n}\n");
    writeAt(Join(ws, "hello/jolt.build"), "task hello {\n  use rule.zig.executable { name = \"hello\" }\n}\n");
    auto& w = worker({.id = "w1", .kind = "zig", .version = version, .cpus = 0, .real_identity = identity, .more = {{"gcc", 'G'}}});
    auto r = build({"hello@linux-amd64-zig"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(w.Ran().empty());
    EXPECT_TRUE(contains(printed, "succeeded hello@linux-amd64-zig")) << printed;
}

// S36 and S38: with a read-only token, what the client ran stays in its
// local cache, nothing is uploaded, and the count job, which reads the
// shout job's artifact, runs on the client too.
TEST_F(RemoteTest, DIST001_S36_S38_AClientWithAReadOnlyTokenKeepsWhatItRunsInItsLocalCache) {
    if (auto why = clientCantRun()) GTEST_SKIP() << *why;
    clientRuns = true;
    const std::string gcc = clientGcc(Join(base, "ident"));
    if (gcc.empty()) GTEST_SKIP() << "no gcc on PATH";
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 0, .real_identity = gcc});
    auto r = build({"gen"}, devToken, true, 2);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(w.Ran().empty());
    EXPECT_EQ(readAll(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
    EXPECT_FALSE(contains(printed, "uploaded ")) << printed;
    EXPECT_FALSE(contains(printed, "uploading")) << printed;
    // Not in the shared cache: a ci client with an empty local cache and a
    // worker with CPUs build them again there.
    auto& x = worker({.id = "x1", .cpus = 8, .real_identity = gcc});
    RemoveAll(localCache);
    auto again = build({"gen"}, ciToken);
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(x.Ran().size(), 2u);
}

// S39: with --remote-only the client takes nothing: the second job waits
// for the worker's CPU, although the client could run it.
TEST_F(RemoteTest, DIST001_S39_RemoteOnlyKeepsTheClientFromTakingClusterJobs) {
    const std::string gcc = clientGcc(Join(base, "ident"));
    if (gcc.empty()) GTEST_SKIP() << "no gcc on PATH";
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 1, .real_identity = gcc});
    w.Hold(".txt");
    gopp::go([&w] {
        for (int i = 0; i < 1000 && w.Assigned() == 0; ++i) gopp::time::Sleep(gopp::time::Millisecond * 10);
        gopp::time::Sleep(gopp::time::Millisecond * 1500);
        w.Release();
    });
    remoteOnly = true;
    auto r = build({"pair", "huge"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(w.Ran().size(), 2u);
}

// ENGINE-005-S30: a client that uses a jobserver takes no jobs from the
// cluster, and takes no slot for them.
TEST_F(RemoteTest, ENGINE005_S30_AClientThatUsesAJobserverTakesNoJobsFromTheCluster) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: make's FIFO jobserver (docs/windows-port.md, milestone 3)";
#else
    const std::string gcc = clientGcc(Join(base, "ident"));
    if (gcc.empty()) GTEST_SKIP() << "no gcc on PATH";
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 1, .real_identity = gcc});
    w.Hold(".txt");
    gopp::go([&w] {
        for (int i = 0; i < 1000 && w.Assigned() == 0; ++i) gopp::time::Sleep(gopp::time::Millisecond * 10);
        gopp::time::Sleep(gopp::time::Millisecond * 1500);
        w.Release();
    });
    const std::string fifo = Join(base, "js");
    MkdirAll(base);
    ASSERT_FALSE(gopp::syscall::Mkfifo(fifo, 0600));
    auto f = gopp::os::OpenFile(fifo, gopp::os::O_RDWR_ | gopp::syscall::O_NONBLOCK_, 0).first;
    ASSERT_TRUE(f);
    for (int k = 0; k < 8; ++k) ASSERT_EQ(f->WriteString("+").first, 1);
    environment = std::vector<std::pair<std::string, std::string>>{{"MAKEFLAGS", "-j8 --jobserver-auth=fifo:" + fifo}};
    auto r = build({"pair", "huge"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(w.Ran().size(), 2u);
    // Its 8 tokens are all there.
    std::string got;
    auto [rc, err] = f->SyscallConn();
    ASSERT_FALSE(err);
    rc->Control([&](gopp::uintptr fd) {
        std::array<gopp::byte, 1> c{};
        while (gopp::syscall::Read(static_cast<int>(fd), c).first == 1) got += static_cast<char>(c[0]);
    });
    EXPECT_EQ(got, "++++++++");
    f->Close();
#endif
}

// ---------------------------------------------------------------------------
// ENGINE-003: interrupting a --remote build. The scheduler's side is tested
// in scheduler_test.cpp (SchedulerENGINE003); here the client tells it.
// ---------------------------------------------------------------------------

TEST_F(RemoteTest, ENGINE003_S10_AnInterruptLetsTheRunningClusterJobFinishAndCancelsTheRest) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    // gen's shout job runs on the worker until released; its count job
    // reads its artifact.
    w.Hold("out.txt");
    interrupts = gopp::make_chan<int>(4);
    gopp::go([&w, c = *interrupts] {
        for (int i = 0; i < 1000 && w.Assigned() == 0; ++i) gopp::time::Sleep(gopp::time::Millisecond * 10);
        gopp::time::Sleep(gopp::time::Millisecond * 300);
        c.trySend(1);
        gopp::time::Sleep(gopp::time::Millisecond * 500);
        w.Release();
    });
    auto r = build({"gen"}, ciToken);
    EXPECT_EQ(r.exit_code, 130) << errors(r) << printed;
    EXPECT_TRUE(contains(printed, "succeeded gen@linux-amd64-gcc job out.txt")) << printed;
    EXPECT_FALSE(contains(printed, "count.txt")) << printed;
    EXPECT_EQ(w.Ran().size(), 1u) << "the count job was never assigned";
    EXPECT_TRUE(r.summary.starts_with("build failed in ")) << r.summary;
    // The shout job's artifact was published: a build without interrupts
    // runs only the count job.
    interrupts.reset();
    auto again = build({"gen"}, ciToken);
    EXPECT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(w.Ran().size(), 2u);
}

TEST_F(RemoteTest, ENGINE003_S11_ASecondInterruptCancelsTheRunningClusterJob) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1"});
    w.Hold("out.txt");  // never released: only the cancel ends it
    interrupts = gopp::make_chan<int>(4);
    // When the second interrupt was sent; the build ends after it.
    auto second = std::make_shared<std::atomic<jolt::util::SteadyClock::rep>>(0);
    gopp::go([&w, c = *interrupts, second] {
        for (int i = 0; i < 1000 && w.Assigned() == 0; ++i) gopp::time::Sleep(gopp::time::Millisecond * 10);
        gopp::time::Sleep(gopp::time::Millisecond * 300);
        c.trySend(1);
        gopp::time::Sleep(gopp::time::Millisecond * 200);
        second->store(jolt::util::SteadyClock::now().time_since_epoch().count());
        c.trySend(1);
    });
    auto r = build({"gen"}, ciToken);
    // Measured from the second interrupt, not the build's start, which a
    // loaded machine delays: the held cluster job was cancelled.
    ASSERT_NE(second->load(), 0) << printed;
    EXPECT_LT(jolt::util::SteadyClock::now() - jolt::util::SteadyClock::time_point(jolt::util::SteadyClock::duration(second->load())), 20s);
    EXPECT_EQ(r.exit_code, 130) << errors(r) << printed;
    EXPECT_TRUE(contains(printed, "cancelled gen@linux-amd64-gcc job out.txt (")) << printed;
    EXPECT_FALSE(contains(printed, "succeeded gen@linux-amd64-gcc job out.txt")) << printed;
    EXPECT_TRUE(r.errors.empty()) << errors(r);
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
    // Neither jolt.workspace nor a client.conf names a scheduler.
    workspace(false);
    modeOption = "--remote";
    auto r = build({"pair"}, ciToken);
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_EQ(errors(r), "the build mode remote, selected with --remote, needs a scheduler in jolt.workspace or client.conf\n");
    // No job is executed: the build didn't start.
    EXPECT_TRUE(r.jobs.empty());
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "log")));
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
    std::string file = Join(base, "token");
    writeAt(file, ciToken + "\n");
    Chmod(file, 0644);
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"pair"};
    o.cache_dir = localCache;
    o.mode = BuildMode::remote;
    o.token = SessionOptions::TokenSource{std::nullopt, file};
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(contains(errors(r), file)) << errors(r);
    EXPECT_TRUE(contains(errors(r), "chmod 600")) << errors(r);
}

TEST_F(RemoteTest, SEC001_S10_WithoutATokenRemoteExitsWith2) {
    startScheduler();
    workspace();
    auto r = build({"pair"}, "");
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_TRUE(contains(errors(r), "no token is configured")) << errors(r);
}

// ---------------------------------------------------------------------------
// DIST-007: build modes. The Background: jolt.workspace names a scheduler
// and a shared cache, and the token may write to it (ci). The scenarios'
// "lib" is the task pair here, whose one job reads two files. S08 to S10,
// which stop before the build starts, are in build_mode_test.cpp.
// ---------------------------------------------------------------------------

namespace {

// The fingerprints of the task instance's jobs in a build's result.
std::vector<std::string> fingerprintsOf(const SessionResult& r, const std::string& task) {
    for (const auto& i : r.instances) {
        if (i.task == task) return i.fingerprints;
    }
    return {};
}

}  // namespace

TEST_F(RemoteTest, DIST007_S01_WithoutAnOptionOrAClientConfModeTheBuildIsLocalAndUsesTheSharedCache) {
    if (auto why = clientCantRun()) GTEST_SKIP() << *why;
    clientRuns = true;
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 8});
    // No mode option, no client.conf.
    auto r = build({"pair"}, ciToken, false, 1);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(contains(printed, "mode local by default\n")) << printed;
    // The compile job ran on the client's machine, not on the cluster.
    EXPECT_TRUE(contains(printed, "succeeded pair@")) << printed;
    EXPECT_TRUE(w.Ran().empty());
    EXPECT_EQ(readAll(Join(ws, ".jolt/out/linux-amd64-gcc/pair/out/pair.txt")), "first\nsecond\n");
    // Its artifact was uploaded: with an empty local cache, the next build
    // fetches it and runs nothing.
    RemoveAll(localCache);
    auto again = build({"pair"}, ciToken, false);
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_FALSE(contains(printed, "succeeded pair@")) << printed;
    EXPECT_EQ(readAll(Join(ws, ".jolt/out/linux-amd64-gcc/pair/out/pair.txt")), "first\nsecond\n");
}

TEST_F(RemoteTest, DIST007_S02_LocalOnlyNeverConnectsToTheSharedCache) {
    if (auto why = clientCantRun()) GTEST_SKIP() << *why;
    clientRuns = true;
    startScheduler();
    workspace();
    // The shared cache holds the job's artifact.
    auto first = build({"pair"}, ciToken, false);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    RemoveAll(localCache);
    // -ll: the job runs on the client although the shared cache holds its
    // artifact; nothing was looked up there.
    mode = BuildMode::local_only;
    modeOption = "-ll";
    auto r = build({"pair"}, ciToken, false, 2);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(contains(printed, "succeeded pair@")) << printed;
    EXPECT_FALSE(contains(printed, "shared cache")) << printed;
    // Without a token, a build that connected would warn that none is
    // configured for the shared cache; with the server gone, that it is
    // unreachable. -ll warns of neither.
    RemoveAll(localCache);
    cache->Stop();
    auto offline = build({"pair"}, "", false, 2);
    ASSERT_EQ(offline.exit_code, 0) << errors(offline) << printed;
    EXPECT_TRUE(contains(printed, "succeeded pair@")) << printed;
    EXPECT_FALSE(contains(printed, "shared cache")) << printed;
    EXPECT_FALSE(contains(printed, "warning")) << printed;
    EXPECT_FALSE(contains(errors(offline), "shared cache")) << errors(offline);
}

TEST_F(RemoteTest, DIST007_S03_LocalFetchesAHitFromTheSharedCache) {
    if (auto why = clientCantRun()) GTEST_SKIP() << *why;
    clientRuns = true;
    startScheduler();
    workspace();
    auto first = build({"pair"}, ciToken, false);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    RemoveAll(localCache);
    RemoveAll(Join(ws, ".jolt"));
    mode = BuildMode::local;
    modeOption = "-l";
    auto r = build({"pair"}, ciToken, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(contains(printed, "succeeded pair@")) << "the job doesn't run: " << printed;
    EXPECT_EQ(readAll(Join(ws, ".jolt/out/linux-amd64-gcc/pair/out/pair.txt")), "first\nsecond\n");
}

TEST_F(RemoteTest, DIST007_S04_RemoteSendsJobsToTheCluster) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 8});
    mode = BuildMode::remote;
    modeOption = "-r";
    auto r = build({"pair"}, ciToken, false, 1);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(contains(printed, "mode remote from -r\n")) << printed;
    ASSERT_EQ(w.Ran().size(), 1u);
    EXPECT_TRUE(contains(w.Ran()[0], "pair")) << w.Ran()[0];
}

// As DIST-001-S39: the worker's one CPU is taken; with -rr (-r -r, which
// the command line makes remote-only, build_mode_test.cpp) the client,
// which could run the second job, takes none, and both run on the worker
// once its CPU is free.
TEST_F(RemoteTest, DIST007_S05_RemoteOnlyKeepsTheClientFromTakingClusterJobs) {
    const std::string gcc = clientGcc(Join(base, "ident"));
    if (gcc.empty()) GTEST_SKIP() << "no gcc on PATH";
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 1, .real_identity = gcc});
    w.Hold(".txt");
    gopp::go([&w] {
        for (int i = 0; i < 1000 && w.Assigned() == 0; ++i) gopp::time::Sleep(gopp::time::Millisecond * 10);
        gopp::time::Sleep(gopp::time::Millisecond * 1500);
        w.Release();
    });
    mode = BuildMode::remote_only;
    modeOption = "-rr";
    auto r = build({"pair", "huge"}, ciToken, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Both ran on the worker (whose job lines the client shows as its own).
    EXPECT_EQ(w.Ran().size(), 2u);
}

TEST_F(RemoteTest, DIST007_S06_ClientConfSetsTheDefaultMode) {
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 8});
    const std::string conf = Join(base, "xdg", "jolt", "client.conf");
    writeAt(conf, "mode = \"remote\"\n");
    clientConf = conf;
    auto r = build({"pair"}, ciToken, false, 1);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(w.Ran().size(), 1u) << "the job was sent to the scheduler";
    EXPECT_TRUE(contains(printed, "mode remote from " + conf + " line 1\n")) << printed;
}

TEST_F(RemoteTest, DIST007_S07_AModeOptionReplacesClientConfs) {
    if (auto why = clientCantRun()) GTEST_SKIP() << *why;
    clientRuns = true;
    // No scheduler listens at jolt.workspace's address, and no token is
    // configured: a build that connected to the scheduler would exit with
    // code 2, and one that connected to the shared cache would warn.
    schedulerAddr = jolt::testing::FreeAddr();
    workspace();
    const std::string conf = Join(base, "xdg", "jolt", "client.conf");
    writeAt(conf, "mode = \"remote\"\n");
    clientConf = conf;
    mode = BuildMode::local_only;
    modeOption = "-ll";
    auto r = build({"pair"}, "", false, 1);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(contains(printed, "mode local-only from -ll\n")) << printed;
    EXPECT_TRUE(contains(printed, "succeeded pair@")) << printed;
    EXPECT_FALSE(contains(printed, "shared cache")) << printed;
    EXPECT_FALSE(contains(printed, "warning")) << printed;
}

TEST_F(RemoteTest, DIST007_S11_AJobHasTheSameFingerprintInEveryMode) {
    if (auto why = clientCantRun()) GTEST_SKIP() << *why;
    clientRuns = true;
    // The worker has the client's gcc, so that the scheduler chooses the
    // toolchain identity the local build uses: the fingerprints may differ
    // only by the mode.
    const std::string gcc = clientGcc(Join(base, "ident"));
    if (gcc.empty()) GTEST_SKIP() << "no gcc on PATH";
    startScheduler();
    workspace();
    auto& w = worker({.id = "w1", .cpus = 8, .real_identity = gcc});
    mode = BuildMode::local_only;
    modeOption = "-ll";
    auto local = build({"pair"}, ciToken, false);
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    EXPECT_TRUE(w.Ran().empty());
    // A clean copy of the workspace: no .jolt, an empty local cache. -ll
    // uploaded nothing, so the worker runs the job.
    RemoveAll(localCache);
    RemoveAll(Join(ws, ".jolt"));
    mode = BuildMode::remote;
    modeOption = "-r";
    auto remote = build({"pair"}, ciToken, false);
    ASSERT_EQ(remote.exit_code, 0) << errors(remote) << printed;
    ASSERT_EQ(w.Ran().size(), 1u);
    const auto a = fingerprintsOf(local, "pair"), b = fingerprintsOf(remote, "pair");
    ASSERT_EQ(a.size(), 1u);
    ASSERT_EQ(b.size(), 1u);
    EXPECT_FALSE(a[0].empty());
    EXPECT_EQ(a[0], b[0]);
}

// ---------------------------------------------------------------------------
// CXX-010 rule 12: in a remote build, clang-tidy's identity is the workers'
// ---------------------------------------------------------------------------

namespace {

// PATH without the directories that hold a clang-tidy, while it lives: the
// client's machine has none (CXX-010-S16). The test workers report theirs.
struct NoClangTidyOnPath {
    std::string old;
    NoClangTidyOnPath() : old(gopp::os::Getenv("PATH").view()) {
        std::string path;
        std::size_t k = 0;
        while (k <= old.size()) {
            std::size_t c = old.find(':', k);
            std::string d = old.substr(k, c == std::string::npos ? std::string::npos : c - k);
            if (!d.empty() && !IsRegular(Join(d, "clang-tidy"))) path += (path.empty() ? "" : ":") + d;
            if (c == std::string::npos) break;
            k = c + 1;
        }
        gopp::os::Setenv("PATH", path);
    }
    ~NoClangTidyOnPath() { gopp::os::Setenv("PATH", old); }
};

void tidyTask(const std::string& ws) {
    writeAt(Join(ws, "lib/jolt.build"), "task lib {\n  cxx.sources = [\"a.cpp\", \"b.cpp\"]\n  use rule.cxx.library\n  use rule.cxx.tidy\n}\n");
    writeAt(Join(ws, "lib/a.cpp"), "int a() { return 1; }\n");
    writeAt(Join(ws, "lib/b.cpp"), "int b() { return 2; }\n");
}

bool fingerprintedWith(const jolt::dist::Description& d, const jolt::ident::Digest& tidy) {
    for (const auto& [name, id] : d.influences.hosts) {
        if (name == "toolchain.clang_tidy") return id == tidy;
    }
    return false;
}

}  // namespace

// S16: both workers report the same clang-tidy (T) with the chosen gcc
// identity; the client has no clang-tidy. The cxx.tidy jobs are
// fingerprinted with T, their descriptions name it, and they run on the
// workers.
TEST_F(RemoteTest, CXX010_S16_ARemoteBuildChecksWithTheClangTidyTheWorkersReport) {
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
    NoClangTidyOnPath noTidy;
    startScheduler();
    workspace();
    tidyTask(ws);
    remoteOnly = true;
    auto& w1 = worker({.id = "w1", .tidies = {{'A', 'T'}}});
    auto& w2 = worker({.id = "w2", .tidies = {{'A', 'T'}}});
    auto r = build({"lib"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::size_t tidies = 0;
    for (auto* w : {&w1, &w2}) {
        for (const auto& d : w->Descriptions()) {
            if (d.influences.kind != "cxx.tidy") continue;
            ++tidies;
            ASSERT_TRUE(d.clang_tidy) << d.name;
            EXPECT_EQ(*d.clang_tidy, identityOf('T')) << d.name;
            EXPECT_TRUE(fingerprintedWith(d, identityOf('T'))) << d.name;
        }
    }
    EXPECT_EQ(tidies, 2u) << printed;
}

// S17: w2 reports the same gcc without a clang-tidy: every cxx.tidy job
// runs on w1; the compiles, which need no clang-tidy, have no clang_tidy.
TEST_F(RemoteTest, CXX010_S17_AWorkerWithoutAClangTidyGetsNoCxxTidyJob) {
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
    startScheduler();
    workspace();
    tidyTask(ws);
    remoteOnly = true;
    auto& w1 = worker({.id = "w1", .cpus = 1, .tidies = {{'A', 'T'}}});
    auto& w2 = worker({.id = "w2", .cpus = 1});
    auto r = build({"lib"}, ciToken);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::size_t tidies = 0;
    for (const auto& d : w1.Descriptions()) {
        if (d.influences.kind == "cxx.tidy") ++tidies;
        else EXPECT_FALSE(d.clang_tidy) << d.name;
    }
    EXPECT_EQ(tidies, 2u);
    for (const auto& d : w2.Descriptions()) EXPECT_NE(d.influences.kind, "cxx.tidy") << d.name;
}

// While no worker that reports the chosen gcc identity reports a
// clang-tidy, the cxx.tidy jobs wait, and then fail naming the job, the
// execution platform, the toolchain and clang-tidy; the compiles run.
TEST_F(RemoteTest, CXX010_ACxxTidyJobFailsWhenNoWorkerReportsAClangTidyWithinTheWait) {
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
    startScheduler();
    workspace();
    tidyTask(ws);
    remoteOnly = true;
    worker({.id = "w1"});
    auto r = build({"lib"}, ciToken);
    EXPECT_EQ(r.exit_code, 1) << errors(r) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(contains(e, "lib")) << e;
    EXPECT_TRUE(contains(e, "cxx.tidy")) << e;
    EXPECT_TRUE(contains(e, "linux/amd64")) << e;
    EXPECT_TRUE(contains(e, "gcc toolchain identity " + jolt::ident::Hex(identityOf('A')))) << e;
    EXPECT_TRUE(contains(e, "clang-tidy")) << e;
}
