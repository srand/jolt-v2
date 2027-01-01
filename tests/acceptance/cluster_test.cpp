// End-to-end tests of jolt build --remote with real workers (DIST-001,
// DIST-002, DIST-003, ADR-0006): a real jolt scheduler, a real jolt cache
// serve and real jolt workers (cli::Worker, from their worker.conf) in
// process, over TLS 1.3 with one token store, and real builds of
// representative workspaces. Each workspace is built locally first, without
// a scheduler or a shared cache, and then with --remote: the artifacts in
// the output directory and every job's fingerprint must be the same, as the
// worker recomputes each fingerprint from what it staged and runs a job only
// if it equals the client's (ADR-0006, CACHE-INV-004).
#include "acceptance/gcc_sdk.hpp"
#include "acceptance/image_program.hpp"
#include "cache/testserver.hpp"
#include "cli/cluster.hpp"
#include "cli/worker.hpp"
#include "dist/fake_nix_store.hpp"
#include "dist/keep_identities.hpp"
#include "dist/serve.hpp"
#include "dist/worker_toolchains.hpp"
#include "engine/email_report.hpp"
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "ident/go.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"
#include "sec/testcert.hpp"
#include "util/clock.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <sstream>


using namespace jolt::engine;
using namespace std::chrono_literals;
using namespace jolt::testing;
using gopp::make_chan;
using jolt::sec::Role;
using jolt::testing::TestCacheServer;

namespace {

bool contains(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

std::string readFile(const std::string& p) {
    return ReadFile(p);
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

bool eventually(const std::function<bool()>& pred, std::chrono::milliseconds limit = 30s) {
    auto end = jolt::util::SteadyClock::now() + limit;
    while (jolt::util::SteadyClock::now() < end) {
        if (pred()) return true;
        gopp::time::Sleep(20ms);
    }
    return pred();
}

// How a test's worker differs from the default (DIST-005): whether it has
// Nix, its Nix store, and whether it offers the machine's gcc.
struct WorkerSetup {
    std::optional<bool> has_nix = {};
    std::shared_ptr<jolt::dist::NixStore> nix_store = {};
    bool toolchain = true;
    std::optional<std::string> driver = {};  // the gcc it offers; the machine's if unset
    // SANDBOX-005, SANDBOX-006, SANDBOX-007: more lines of worker.conf (its
    // devices block, secrets_dir), its KVM device (none if unset), and its
    // environment's JOLT_SECRET_<NAME> (none if unset).
    std::string conf = {};
    std::optional<std::string> kvm = {};
    std::vector<std::pair<std::string, std::string>> secrets = {};
    // SANDBOX-010: its binfmt_misc directory (none if unset).
    std::optional<std::string> binfmt_dir = {};
    // The PATH it detects its toolchains on, without a toolchain list
    // (DIST-002 rule 5); with toolchain false and none, an empty directory.
    std::optional<std::string> path = {};
    // SANDBOX-011 rule 9: why its account can't audit a job.
    std::function<std::optional<std::string>()> audit_unavailable = {};
};

std::size_t count(std::string_view s, std::string_view part) {
    std::size_t n = 0;
    for (std::size_t at = 0; (at = s.find(part, at)) != std::string_view::npos; at += part.size()) ++n;
    return n;
}

// A worker started with cli::Worker (jolt worker).
struct RunningWorker {
    std::string id;
    gopp::chan<gopp::os::Signal> signals = make_chan<gopp::os::Signal>(4);
    gopp::chan<int> code = make_chan<int>(1);
    std::shared_ptr<Log> log = std::make_shared<Log>();
};

// What a build left: the files of its output directory, with their
// contents, and each job's fingerprint by task instance and job.
struct Outcome {
    std::map<std::string, std::string> files;
    std::map<std::string, std::string> fingerprints;
};

const char* plainRules = R"(host sh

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
)";

class ClusterTest : public WorkspaceTest {
protected:
    std::unique_ptr<TestCacheServer> cache;
    std::string schedulerAddr;
    Log schedulerLog;
    gopp::chan<bool> stopScheduler;
    gopp::chan<int> schedulerExit;
    bool schedulerRunning = false;
    std::string ciToken, workerToken;
    std::string gcc;
    std::vector<std::shared_ptr<RunningWorker>> workers;
    std::string extraConfigs;  // more configurations in jolt.workspace
    std::string defaultConfig = "linux-amd64-gcc";
    // Files whose contents differ from run to run, such as reports with
    // times, by suffix: only their presence is compared.
    std::vector<std::string> volatileSuffixes;
    // Serves downloads (DOWNLOAD-001), if a test starts it.
    gopp::ptr<gopp::httptest::Server> server;
    // The client's environment (DIST-005); this process's if unset.
    std::optional<std::vector<std::pair<std::string, std::string>>> clientEnv;
    // jolt.workspace names the Nix shell shell.nix (DIST-005), which the
    // fake nix-shell of the test program dumps as the environment this
    // process runs in: the Nix shell of the tests (tests/sandbox/helper.hpp).
    // Unless the test gives clientEnv, the client finds the fake Nix
    // programs first on PATH, and the machine's nix-store after them.
    bool nixShell = false;
    // The scheduler's limit on returns to ready (ENGINE-003).
    int maxReturns = 3;
    // The client's token with --remote; the ci token if unset.
    std::optional<std::string> clientToken;
    // Which store paths of the Nix environment a substituter of the
    // client's Nix configuration offers (DIST-005); all of them if unset.
    std::function<std::set<std::string>(const std::vector<std::string>&)> substituted;
    // The client's verbosity (ENGINE-006).
    int verbosity = 0;
    // The scheduler logs a line per job state change, naming the worker
    // (DIST-004).
    bool schedulerVerbose = false;
    // The user's client.conf (DSL-026); none if unset.
    std::optional<std::string> clientConfig;
    // The client's PIP_INDEX_URL (PYTHON-001 rule 5); this process's if unset.
    std::optional<std::string> pipIndex;
    // jolt build's email report (ENGINE-015), if set.
    std::optional<jolt::engine::EmailRequest> email;
    // Called before the client downloads a remote job's session artifacts
    // (ENGINE-016).
    std::function<void(const std::string&)> beforeSessionDownload;
    // Variables of this process's environment the test set, with their
    // values before it; TearDown restores them.
    std::vector<std::pair<std::string, std::optional<std::string>>> savedEnv;

    void setEnv(const std::string& name, const std::string& value) {
        auto [old, ok] = gopp::os::LookupEnv(name);
        savedEnv.emplace_back(name, ok ? std::optional<std::string>(old.view()) : std::nullopt);
        gopp::os::Setenv(name, value);
    }

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        auto g = jolt::testing::OnPath("gcc");
        if (!g) GTEST_SKIP() << "no gcc on PATH";
        gcc = *g;
        jolt::testing::HelperOnPath();
        // In a sandboxed job, such as jolt.verify's, the Nix daemon can't be
        // reached and the store's database is read-only (host.nix-store):
        // the nix-store of the clients and workers of these tests, and their
        // own, read the database directly, read-only, as ident's queries do
        // there (DIST-005).
        if (jolt::testing::NixStoreReadOnly() && !gopp::os::LookupEnv("NIX_REMOTE").second) {
            setEnv("NIX_REMOTE", "local?read-only=true");
            std::string conf(gopp::os::Getenv("NIX_CONFIG").view());
            setEnv("NIX_CONFIG", (conf.empty() ? std::string() : conf + "\n") + "extra-experimental-features = read-only-local-store");
        }
        makeWorkspace("cluster-");
        JOLT_SKIP_WITHOUT_SHARED_CACHE();
        cache = std::make_unique<TestCacheServer>(Join(base, "server"));
        cache->Start();
        ciToken = cache->Token(Role::ci);
        workerToken = cache->Token(Role::worker);
        WriteFile(Join(base, "ca.pem"), jolt::testing::certs::Ca1);
        WriteFile(Join(base, "worker-token"), workerToken + "\n");
        Chmod(Join(base, "worker-token"), 0600);
        startScheduler();
    }

    void TearDown() override {
        for (auto& w : workers) {
            w->signals.send(gopp::os::Interrupt);
            w->signals.send(gopp::os::Interrupt);
            w->code.recv();
        }
        workers.clear();
        if (schedulerRunning) {
            stopScheduler.close();
            schedulerExit.recv();
        }
        if (server) server->Close();
        cache.reset();
        if (!base.empty()) RemoveAll(base);
        for (auto it = savedEnv.rbegin(); it != savedEnv.rend(); ++it) {
            if (it->second) gopp::os::Setenv(it->first, *it->second);
            else gopp::os::Unsetenv(it->first);
        }
        savedEnv.clear();
    }

    // jolt scheduler, with the cache's certificate and token store.
    void startScheduler() {
        jolt::dist::ServeSettings s;
        s.listen = jolt::testing::FreeAddr();
        s.cert = Join(base, "server", "tls", "cache.pem");
        s.key = Join(base, "server", "tls", "cache.key");
        s.token_store = cache->Config().TokenStore();
        s.cluster.no_worker_wait = 5s;
        s.cluster.heartbeat_interval = 1s;
        s.cluster.jolt_version = "0.0.0-dev";
        s.cluster.max_returns = maxReturns;
        s.version = "0.0.0-dev";
        s.verbose = schedulerVerbose;
        stopScheduler = make_chan<bool>();
        schedulerExit = make_chan<int>(1);
        auto ready = make_chan<std::string>(1);
        Log* log = &schedulerLog;
        auto stop = stopScheduler;
        auto exit = schedulerExit;
        gopp::go([s, log, stop, exit, ready] { exit.send(jolt::dist::RunScheduler(s, *log, stop, [ready](const std::string& a) { ready.send(a); })); });
        schedulerAddr = ready.recv();
        schedulerRunning = true;
    }

    // jolt worker with its own worker.conf and local cache, offering the
    // machine's gcc; returns once it has registered.
    RunningWorker& startWorker(const std::string& id, const WorkerSetup& setup = {}) {
        auto w = std::make_shared<RunningWorker>();
        w->id = id;
        std::string dir = Join(base, id);
        MkdirAll(dir);
        std::string toolchain = setup.toolchain && !setup.path
                                    ? std::format("  toolchain {{\n    kind   = \"gcc\"\n    driver = \"{}\"\n  }}\n", setup.driver.value_or(gcc))
                                    : "";
        WriteFile(Join(dir, "worker.conf"),
                  std::format("worker {{\n  scheduler  = \"https://{}\"\n  cache      = \"{}\"\n  ca         = \"{}\"\n  token_file = \"{}\"\n"
                              "  cache_dir  = \"cache\"\n  cpus       = 4\n  id         = \"{}\"\n{}{}}}\n",
                              schedulerAddr, cache->Url(), Join(base, "ca.pem"), Join(base, "worker-token"), id, toolchain, setup.conf));
        jolt::cli::WorkerCliOptions o;
        o.config = Join(dir, "worker.conf");
        o.has_nix = setup.has_nix;
        o.nix_store = setup.nix_store;
        if (setup.path) {
            o.path = *setup.path;
        } else if (!setup.toolchain) {
            // Nothing to detect: it offers no toolchain.
            MkdirAll(Join(dir, "empty"));
            o.path = Join(dir, "empty");
        }
        o.signals = w->signals;
        o.env_token = std::optional<std::string>{};
        o.cpu_slots_dir = Join(base, "cpus");  // not the machine's (ENGINE-005)
        o.device_locks_dir = Join(base, "locks");
        o.kvm_device = setup.kvm.value_or(Join(dir, "no-kvm"));
        o.binfmt_dir = setup.binfmt_dir.value_or(Join(dir, "no-binfmt"));
        o.environment = setup.secrets;
        o.audit_unavailable = setup.audit_unavailable;
        o.backoff = {100ms};
        if (server) o.http.transport = server->Client().Transport;
        // Its toolchains' identities kept beforehand, so that it registers
        // within the wait below on a busy machine.
        jolt::testing::KeepWorkerToolchainIdentities(o);
        auto log = w->log;
        auto code = w->code;
        gopp::go([o, log, code] { code.send(jolt::cli::Worker(o, *log)); });
        workers.push_back(w);
        EXPECT_TRUE(eventually([&] { return contains(w->log->str(), "registered with the scheduler"); })) << w->log->str();
        return *w;
    }

    // jolt.workspace, with the shared cache and the scheduler for a remote
    // build.
    void workspace(bool remote) {
        std::string w = "workspace {\n  default_config = " + defaultConfig + "\n  rules          = \"build/rules\"\n";
        if (remote) {
            write("certs/ca.pem", std::string(jolt::testing::certs::Ca1));
            w += "  ca             = \"certs/ca.pem\"\n";
            w += "  cache { url = \"" + cache->Url() + "\" }\n";
            w += "  scheduler { url = \"https://" + schedulerAddr + "\" }\n";
        }
        if (nixShell) {
            w += "  nix { shell = \"shell.nix\" }\n";
            write("shell.nix", "inherit\n");
        }
        w += "}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n" + extraConfigs;
        write("jolt.workspace", w);
    }

    // --remote-only: the client takes none of the cluster's jobs (DIST-001
    // rule 34), for the scenarios about what no worker can run.
    bool remoteOnly = false;
    // --audit or --no-audit (SANDBOX-011), and --salt.
    std::optional<bool> audit;
    std::string salt;

    SessionResult run(std::vector<std::string> requests, bool remote, const std::string& localCache) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = localCache;
        if (remote) o.mode = remoteOnly ? jolt::engine::BuildMode::remote_only : jolt::engine::BuildMode::remote;
        o.run_jobs = true;
        o.audit = audit;
        o.salt = salt;
        o.verbosity = verbosity;
        if (gopp::os::LookupEnv("JOLT_TEST_DIFF").second) o.verbosity = 2;
        o.print = [this](const std::string& s) { printed += s; };
        o.token = SessionOptions::TokenSource{remote ? std::optional<std::string>(clientToken.value_or(ciToken)) : std::nullopt, Join(base, "no-token-file")};
        o.shared_timeout = 5000ms;
        o.remote_backoff = std::vector<std::chrono::milliseconds>{50ms, 100ms, 200ms};
        o.remote_timeout = 5000ms;
        o.client_config = clientConfig;
        o.pip_index_url = pipIndex;
        o.email = email;
        o.before_session_download = beforeSessionDownload;
        if (server) o.http.transport = server->Client().Transport;
        if (clientEnv) o.environment = *clientEnv;
        else if (nixShell) o.environment = jolt::testing::EnvironmentWithPath(jolt::testing::FakeNixPrograms(Join(base, "fake-nix")));
        // No Nix binary cache is asked: unless a test says otherwise, every
        // store path of the environment is offered by one, so none is local
        // (DIST-005).
        o.nix_substituted = substituted ? substituted : [](const std::vector<std::string>& names) {
            return std::set<std::string>(names.begin(), names.end());
        };
        auto res = RunSession(o);
        if (auto [dd, ok] = gopp::os::LookupEnv("JOLT_TEST_DIFF"); ok) {
            std::string d = Join(dd.view(), ::testing::UnitTest::GetInstance()->current_test_info()->name());
            MkdirAll(d);
            AppendFile(Join(d, remote ? "remote.log" : "local.log"), printed + workerLogs());
        }
        return res;
    }

    Outcome outcome(const SessionResult& r) {
        Outcome o;
        std::string out = Join(ws, ".jolt", "out");
        for (const auto& rel : WalkTree(out)) {
            if (IsRegular(Join(out, rel))) o.files[rel] = readFile(Join(out, rel));
        }
        for (const auto& i : r.instances) {
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
                const auto& j = i.jobs[k];
                // The Go build caches are shared by every task of the build
                // with their settings (GO-001 rule 9) and declared by
                // whichever of them is evaluated first: named by their id,
                // which says the configuration and the settings, not by
                // that task.
                const bool shared = j.kind == "go.stdcache" || j.kind == "go.depcache";
                std::string name = (shared ? j.id : i.name) + " " + j.kind;
                if (!j.outputs.empty()) name += " " + j.outputs.front();
                o.fingerprints[name] = i.fingerprints[k];
            }
        }
        return o;
    }

    // A known gap of the contract or the requirements, which needs the
    // user's decision: the remote build fails with an error that contains
    // error, or the files differing names differ from the local build's.
    // The test is then skipped with reason (expected to fail until the gap
    // is decided); anything else that differs fails it.
    struct Gap {
        std::string error;
        std::vector<std::string> differing;
        std::string reason;
    };

    // Builds requests locally, then with --remote on the workers, and
    // compares the two. Returns the remote build's result. With
    // JOLT_TEST_DIFF set, the builds' debug output and the files that
    // differ are written below that directory.
    SessionResult compare(const std::vector<std::string>& requests, std::size_t nworkers = 1, const Gap& gap = {}) {
        workspace(false);
        auto local = run(requests, false, Join(base, "local-cache"));
        EXPECT_EQ(local.exit_code, 0) << errors(local) << printed;
        Outcome l = outcome(local);
        EXPECT_FALSE(l.files.empty());
        RemoveAll(Join(ws, ".jolt"));

        for (std::size_t k = workers.size(); k < nworkers; ++k) startWorker("w" + std::to_string(k + 1));
        workspace(true);
        auto remote = run(requests, true, Join(base, "remote-cache"));
        if (remote.exit_code != 0 && !gap.error.empty() && contains(errors(remote), gap.error)) {
            [&] { GTEST_SKIP() << "expected to fail: " << gap.reason << "\n" << errors(remote); }();
            return remote;
        }
        EXPECT_EQ(remote.exit_code, 0) << errors(remote) << printed << workerLogs();
        if (remote.exit_code != 0) return remote;
        Outcome r = outcome(remote);
        // The same artifacts.
        std::vector<std::string> known;
        for (const auto& [path, content] : l.files) {
            auto it = r.files.find(path);
            if (it == r.files.end()) {
                ADD_FAILURE() << path << " is missing after the remote build";
                continue;
            }
            if (it->second == content) continue;
            if (std::any_of(volatileSuffixes.begin(), volatileSuffixes.end(), [&](const std::string& x) { return path.ends_with(x); })) continue;
            if (std::find(gap.differing.begin(), gap.differing.end(), path) != gap.differing.end()) known.push_back(path);
            else ADD_FAILURE() << path << " differs after the remote build";
            if (auto [dd, ok] = gopp::os::LookupEnv("JOLT_TEST_DIFF"); ok) {
                std::string d = Join(dd.view(), ::testing::UnitTest::GetInstance()->current_test_info()->name());
                MkdirAll(d);
                std::string flat = path;
                std::replace(flat.begin(), flat.end(), '/', '_');
                WriteFile(Join(d, flat + ".local"), content);
                WriteFile(Join(d, flat + ".remote"), it->second);
            }
        }
        for (const auto& [path, _] : r.files) EXPECT_TRUE(l.files.contains(path)) << path << " is only in the remote build";
        // The same fingerprints (ADR-0006).
        EXPECT_EQ(r.fingerprints, l.fingerprints);
        if (!known.empty() && !HasFailure()) {
            std::string names;
            for (const auto& k : known) names += " " + k;
            [&] { GTEST_SKIP() << "expected to fail: " << gap.reason << "\ndiffering:" << names; }();
        }
        return remote;
    }

    // Stops a worker as a second SIGTERM does, and forgets it.
    void stopWorker(const std::string& id) {
        auto it = std::find_if(workers.begin(), workers.end(), [&](const auto& w) { return w->id == id; });
        ASSERT_NE(it, workers.end());
        (*it)->signals.send(gopp::os::Interrupt);
        (*it)->signals.send(gopp::os::Interrupt);
        (*it)->code.recv();
        workers.erase(it);
    }
    RunningWorker& worker(const std::string& id) {
        for (auto& w : workers) {
            if (w->id == id) return *w;
        }
        throw std::runtime_error("no worker " + id);
    }

    std::string workerLogs() {
        std::string s;
        for (const auto& w : workers) s += "--- worker " + w->id + "\n" + w->log->str();
        return s;
    }

    // Builds the program of the images of SANDBOX-008's tests outside any
    // image, with the machine's gcc (statically, but on macOS, which has
    // no static programs), puts it at image/fake, and removes
    // what the build left in the workspace.
    void imageProgram() {
        workspace(false);
        write("fake/jolt.build", "task fake {\n  use rule.cxx.executable\n  cxx.sources = [\"fake.c\"]\n" + std::string(OnMacOS ? "" : "  cxx.ldflags = [\"-static\"]\n") + "}\n");
        write("fake/fake.c", jolt::testing::ImageProgramSource);
        auto built = run({"fake"}, false, Join(base, "fake-cache"));
        ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
        MkdirAll(Join(ws, "image"));
        ASSERT_TRUE(CopyFile(Join(ws, ".jolt/out/linux-amd64-gcc/fake/bin/fake"), Join(ws, "image/fake")));
        RemoveAll(Join(ws, "fake"));
        RemoveAll(Join(ws, ".jolt"));
    }

    static constexpr const char* rustHost = OnMacOS ? "aarch64-apple-darwin" : "x86_64-unknown-linux-gnu";

    // The program of the images (imageProgram) as a go and a rust
    // toolchain outside any image: <base>/fake-go/bin/go, whose GOROOT is
    // <base>/fake-go, and <base>/fake-rust/bin/rustc and cargo, whose
    // sysroot is <base>/fake-rust and has the standard library of
    // rustHost, its host triple; first on this process's PATH, where the
    // client finds them (GO-001, RUST-001).
    void fakeGoAndRust() {
        write("build/rules/none.rules", "# The builtin rules only.\n");
        imageProgram();
        const std::string fake = Join(ws, "image/fake");
        ASSERT_TRUE(IsRegular(fake));
        for (auto [dir, name] : {std::pair{"fake-go/bin", "go"}, std::pair{"fake-rust/bin", "rustc"}, std::pair{"fake-rust/bin", "cargo"}}) {
            MkdirAll(Join(base, dir));
            ASSERT_TRUE(CopyFile(fake, Join(base, dir, name)));
            ASSERT_TRUE(Chmod(Join(base, dir, name), 0755));
        }
        WriteFile(Join(base, "fake-rust/lib/rustlib", rustHost, "lib/marker"), "\n");
        if (OnMacOS) WriteFile(Join(base, "fake-rust/host-triple"), std::string(rustHost) + "\n");
        RemoveAll(Join(ws, "image"));
        std::string path(gopp::os::Getenv("PATH").view());
        setEnv("PATH", Join(base, "fake-go/bin") + jolt::testing::PathSep + Join(base, "fake-rust/bin") + jolt::testing::PathSep + path);
    }
    // worker.conf's toolchain block of a kind and driver (DIST-002).
    static std::string toolchainBlock(const std::string& kind, const std::string& driver) {
        return std::format("  toolchain {{\n    kind   = \"{}\"\n    driver = \"{}\"\n  }}\n", kind, driver);
    }

    // Serves body at /<name>, and returns its URL and SHA-256.
    std::pair<std::string, std::string> serve(const std::string& name, std::string body) {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>(
            [body](gopp::http::ResponseWriter& w, gopp::http::Request&) { gopp::io::WriteString(w, body); }));
        auto sum = gopp::sha256::Sum256(body);
        std::string hex;
        for (auto c : sum) hex += std::format("{:02x}", c);
        return {server->URL.str() + "/" + name, hex};
    }
    // A gzip-compressed tar of files, under top/.
    static std::string tarGzOf(const std::map<std::string, std::string>& files, const std::string& top) {
        namespace tar = gopp::tar;
        auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
        auto zw = gopp::gzip::NewWriter(buf);
        auto tw = tar::NewWriter(zw);
        for (const auto& [name, text] : files) {
            tar::Header h;
            h.Name = gopp::string(top + "/" + name);
            h.Typeflag = tar::TypeReg;
            h.Mode = 0644;
            h.Size = static_cast<gopp::int64>(text.size());
            EXPECT_FALSE(tw->WriteHeader(h));
            EXPECT_FALSE(gopp::io::WriteString(*tw, text).second);
        }
        EXPECT_FALSE(tw->Close());
        EXPECT_FALSE(zw->Close());
        return std::string(gopp::asStringView(buf->Bytes()));
    }
};

}  // namespace

TEST_F(ClusterTest, DIST001_APlainJobAndItsDependentRunOnAWorker) {
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\nb\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
    compare({"gen"});
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
}

// DIST-008: a cluster of jolt cluster init, a worker and a developer's
// machine that joined it with jolt cluster join, and a remote build of the
// developer with nothing but what join wrote (S05, S06); then the
// developer's token revoked (S14); a machine joined with the inspect join
// string can't build (S24). The fixture's own servers are unused.
TEST_F(ClusterTest, DIST008_S05_S06_S14_S24_ADeveloperBuildsOnAWorkerOfAJoinedClusterUntilItsTokenIsRevokedAndAnInspectMachineCant) {
    jolt::cli::ClusterOptions c;
    c.dir = Join(base, "cluster");
    c.goos = "linux";
    c.advertise_addr = "127.0.0.1";
    c.scheduler_port = std::stoi(jolt::testing::FreeAddr().substr(10));
    c.cache_port = std::stoi(jolt::testing::FreeAddr().substr(10));
    c.hostname = [] { return std::string("build1"); };
    c.cache_settings = [](jolt::cache::ServerConfig& s) { s.min_free = 0; };
    c.scheduler_settings = [](jolt::dist::SchedulerConfig& s) {
        s.heartbeat_interval = 1s;
        s.no_worker_wait = 5s;
        s.jolt_version = "0.0.0-dev";
    };
    auto signals = make_chan<gopp::os::Signal>(4);
    auto ready = make_chan<bool>(1);
    auto exit = make_chan<int>(1);
    c.signals = signals;
    c.on_ready = [ready](const jolt::dist::ClusterInfo&) { ready.send(true); };
    auto out = std::make_shared<Log>(), log = std::make_shared<Log>();
    gopp::go([c, out, log, exit] { exit.send(jolt::cli::ClusterInit(c, *out, *log)); });
    bool up = false;
    gopp::select(gopp::recv(ready, [&](bool) { up = true; }), gopp::recv(exit, [&](int) {}));
    ASSERT_TRUE(up) << log->str();
    auto joinString = [&](const std::string& role) {
        std::istringstream in(out->str());
        for (std::string line; std::getline(in, line);) {
            if (line == role + ":" && std::getline(in, line)) return line;
        }
        return std::string();
    };
    struct Stop {
        gopp::chan<gopp::os::Signal> signals;
        gopp::chan<int> exit;
        ~Stop() {
            signals.send(gopp::os::Interrupt);
            exit.recv();
        }
    } stop{signals, exit};

    // The worker joins, and runs.
    auto w = std::make_shared<RunningWorker>();
    w->id = "w1";
    jolt::cli::ClusterJoinOptions wj;
    wj.config = Join(base, "w1", "etc", "worker.conf");
    wj.hostname = [] { return std::string("w1"); };
    wj.env_token = std::optional<std::string>{};
    // It offers the gcc on PATH, whose identity is kept in its cache
    // beforehand, as KeepWorkerToolchainIdentities does.
    {
        std::string path = gopp::os::Getenv("PATH").str();
        MkdirAll(Join(base, "w1", "cache"));
        for (const auto& t : jolt::dist::DetectToolchains(path)) (void)jolt::dist::IdentifyToolchain(t, Join(base, "w1", "cache"), path);
    }
    wj.worker.env_token = std::optional<std::string>{};
    wj.worker.cache_dir = Join(base, "w1", "cache");
    wj.worker.id = "w1";
    wj.worker.signals = w->signals;
    wj.worker.cpu_slots_dir = Join(base, "cpus");
    wj.worker.device_locks_dir = Join(base, "locks");
    wj.worker.kvm_device = Join(base, "w1", "no-kvm");
    wj.worker.binfmt_dir = Join(base, "w1", "no-binfmt");
    wj.worker.has_nix = false;
    wj.worker.backoff = {100ms};
    std::string workerJoin = joinString("worker");
    gopp::go([wj, w, workerJoin] {
        std::istringstream in(workerJoin + "\n");
        auto o = wj;
        o.in = &in;
        w->code.send(jolt::cli::ClusterJoin(o, *w->log, *w->log));
    });
    workers.push_back(w);
    ASSERT_TRUE(eventually([&] { return contains(w->log->str(), "registered with the scheduler"); })) << w->log->str();

    // The developer joins.
    jolt::cli::ClusterJoinOptions dj;
    dj.config_dir = Join(base, "laptop");
    dj.hostname = [] { return std::string("laptop"); };
    dj.env_token = std::optional<std::string>{};
    std::istringstream in(joinString("developer") + "\n");
    dj.in = &in;
    Log jo, je;
    ASSERT_EQ(jolt::cli::ClusterJoin(dj, jo, je), 0) << je.str();
    std::string token = readFile(Join(base, "laptop", "token"));
    while (!token.empty() && token.back() == '\n') token.pop_back();

    // Its build, with jolt.workspace naming no server: client.conf does.
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\nb\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
    workspace(false);
    clientConfig = Join(base, "laptop", "client.conf");
    clientToken = token;
    remoteOnly = true;  // every job on the worker
    auto r = run({"gen"}, true, Join(base, "laptop-cache"));
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed << w->log->str() << log->str();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
    EXPECT_FALSE(contains(printed + w->log->str() + log->str(), token));

    // S24: a machine joined with the inspect join string can't build: the
    // scheduler refuses it as permission denied, naming the role.
    {
        jolt::cli::ClusterJoinOptions ij;
        ij.config_dir = Join(base, "ops");
        ij.hostname = [] { return std::string("ops"); };
        ij.env_token = std::optional<std::string>{};
        std::istringstream iin(joinString("inspect") + "\n");
        ij.in = &iin;
        Log io, ie;
        ASSERT_EQ(jolt::cli::ClusterJoin(ij, io, ie), 0) << ie.str();
        std::string opsToken = readFile(Join(base, "ops", "token"));
        while (!opsToken.empty() && opsToken.back() == '\n') opsToken.pop_back();
        clientConfig = Join(base, "ops", "client.conf");
        clientToken = opsToken;
        RemoveAll(Join(ws, ".jolt"));
        auto refused = run({"gen"}, true, Join(base, "ops-cache"));
        EXPECT_NE(refused.exit_code, 0) << printed;
        EXPECT_TRUE(contains(errors(refused) + printed, "an inspect token may not submit builds")) << errors(refused) << printed;
        EXPECT_FALSE(contains(printed + log->str(), opsToken));
        clientConfig = Join(base, "laptop", "client.conf");
        clientToken = token;
    }

    // Revoked, the next build is refused.
    std::string id;
    {
        Log to, te;
        ASSERT_EQ(jolt::cli::ClusterTokens(c, to, te), 0) << te.str();
        std::istringstream lines(to.str());
        for (std::string line; std::getline(lines, line);) {
            if (contains(line, " laptop ")) id = line.substr(0, line.find(' '));
        }
    }
    ASSERT_FALSE(id.empty());
    Log ro, re;
    ASSERT_EQ(jolt::cli::ClusterRevoke(c, id, ro, re), 0) << re.str();
    RemoveAll(Join(ws, ".jolt"));
    write("gen/in.txt", "a\nb\nc\n");
    r = run({"gen"}, true, Join(base, "laptop-cache"));
    EXPECT_NE(r.exit_code, 0) << printed;
}

TEST_F(ClusterTest, DIST001_ACxxLibraryAndExecutableWithHeaders) {
    write("build/rules/.keep", "");
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = ["src/a.cpp", "src/b.cpp"]
  cxx.headers = ["include/lib.h", "include/detail.h"]
  export headers { incpaths = ["include"] }
}
)");
    write("lib/include/lib.h", "#pragma once\n#include \"detail.h\"\nint a();\nint b();\n");
    write("lib/include/detail.h", "#pragma once\nconstexpr int base = 40;\n");
    write("lib/src/a.cpp", "#include \"lib.h\"\nint a() { return base; }\n");
    write("lib/src/b.cpp", "#include \"lib.h\"\nint b() { return 2; }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\n#include \"lib.h\"\nint main() { std::printf(\"%d\\n\", a() + b()); }\n");
    // The library's headers are staged by name on the worker too
    // (JobExecution.staged_by_name): the same -I paths, the same binary.
    compare({"app"}, 2);
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")}).value_or(""), "42\n");
}

// DSL-044 rule 4: a check job runs on a worker, where it gives the result
// and the fingerprints of the local build, and its artifact is published
// to the shared cache, from which a machine without the result gets it:
// no job goes to the cluster.
// The build's choice travels with each job (SANDBOX-011 rule 6): a worker
// checks the job of a build that audits and fails it, naming what it
// reached for, and runs the same job of a build that doesn't without a
// report. A worker's workspace holds the job's declared files only, so the
// workspace file the job doesn't declare isn't there to be reported: what
// the audit names is the job's connection.
// As a macOS worker whose account isn't an administrator's.
TEST_F(ClusterTest, SANDBOX011_S13_AWorkerWhoseAccountCantAuditFailsAnAuditedJob) {
    write("build/rules/say.rules", R"(host sh

rule say {
  use host.sh
  job {
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "echo done > ${out}/out.txt"]
  }
  export out { files = outputs(".txt") }
}
)");
    write("gen/jolt.build", "task gen {\n  use rule.say\n}\n");
    remoteOnly = true;
    WorkerSetup setup;
    setup.audit_unavailable = [] { return std::optional<std::string>("an audit on macOS needs an administrator's account"); };
    startWorker("w1", setup);
    workspace(true);
    const std::string job = "gen@linux-amd64-gcc job out.txt";
    audit = true;
    auto r = run({"gen"}, true, Join(base, "remote-cache"));
    EXPECT_EQ(r.exit_code, 1) << printed << workerLogs() << schedulerLog.str();
    EXPECT_TRUE(contains(errors(r), job + ": the worker w1 can't audit the job: an audit on macOS needs an administrator's account")) << errors(r) << workerLogs();
    // It runs a job of a build that doesn't audit.
    audit = false;
    r = run({"gen"}, true, Join(base, "remote-cache"));
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
}

TEST_F(ClusterTest, SANDBOX011_S08_AWorkerAuditsTheJobsOfABuildThatAudits) {
    write("build/rules/peek.rules", R"(host sh
host jolttest

rule peek {
  param src: path
  use host.sh
  use host.jolttest
  job {
    inputs  = [src]
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "\"$0\" __jolt-test try-read secret.txt; \"$0\" __jolt-test connect 93.184.216.34 443; echo done > ${out}/out.txt; exit 0", "${host.jolttest}"]
  }
  export out { files = outputs(".txt") }
}
)");
    write("gen/in.txt", "a\n");
    write("gen/secret.txt", "secret\n");
    write("gen/jolt.build", "task gen {\n  use rule.peek { src = \"in.txt\" }\n}\n");
    // As jolt runs: a build audits only when it is asked to (the test
    // program's builds audit otherwise, tests/main.cpp).
    struct ProductDefault {
        bool was = jolt::engine::AuditByDefault();
        ProductDefault() { jolt::engine::SetAuditByDefault(false); }
        ~ProductDefault() { jolt::engine::SetAuditByDefault(was); }
    } productDefault;
    // -rr: no job runs on the client (DIST-007), so both builds' jobs run
    // on w1, the only worker.
    remoteOnly = true;
    startWorker("w1");
    workspace(true);
    const std::string job = "gen@linux-amd64-gcc job out.txt";
    audit = true;
    auto r = run({"gen"}, true, Join(base, "remote-cache"));
    EXPECT_EQ(r.exit_code, 1) << printed << workerLogs() << schedulerLog.str();
    EXPECT_TRUE(contains(errors(r), job + ": the sandbox forbids what it tried: connect to " + (OnMacOS ? "port 443" : "93.184.216.34:443"))) << errors(r) << printed << workerLogs();
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/out.txt")));
    // Without an audit, and with a salt so that it is another job, the
    // worker runs it without a report.
    audit.reset();
    salt = "other";
    r = run({"gen"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs() << schedulerLog.str();
    EXPECT_TRUE(contains(printed, "succeeded " + job + " (")) << printed;
    EXPECT_FALSE(contains(errors(r) + printed, "the sandbox forbids")) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/out.txt")), "done\n");
}

TEST_F(ClusterTest, DSL044_ACheckJobRunsOnAWorkerAndItsResultComesFromTheSharedCache) {
    write("build/rules/.keep", "");
    write("net/jolt.build", PollHeaders(R"(task net {
  use rule.cxx.library
  let epoll = cc.has_header("sys/epoll.h")
  cxx.sources = ["net.c"] + (epoll ? ["epoll.c"] : ["poll.c"])
  cxx.defines = (epoll ? ["HAVE_EPOLL=1"] : []) + ["SIZEOF_LONG=${cc.sizeof("long")}"] + (cc.has_function("no_such_function") ? ["HAVE_NO_SUCH=1"] : [])
}
)"));
    write("net/net.c", "#if SIZEOF_LONG != 8 || defined(HAVE_NO_SUCH)\n#error the checks' results\n#endif\nint net(void) { return 0; }\n");
    write("net/epoll.c", "#ifndef HAVE_EPOLL\n#error no HAVE_EPOLL\n#endif\nint net_poll(void) { return 1; }\n");
    write("net/poll.c", "int net_poll(void) { return 2; }\n");
    // -rr: no job runs on the client (DIST-007), so the check jobs run on
    // the worker.
    remoteOnly = true;
    auto r = compare({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs() << schedulerLog.str();
    EXPECT_TRUE(contains(PollHeaders(printed), "succeeded net@linux-amd64-gcc cxx.check cc.has_header(\"sys/epoll.h\") = true (")) << printed;
    EXPECT_TRUE(contains(printed, "succeeded net@linux-amd64-gcc cxx.check cc.sizeof(\"long\") = 8 (")) << printed;
    EXPECT_TRUE(contains(printed, "succeeded net@linux-amd64-gcc cxx.check cc.has_function(\"no_such_function\") = false (")) << printed;
    // What the linker printed for the program it rejects is in the check's
    // log, with the source, the command and the result, and not in the
    // build's output (DSL-044 rules 6 and 9).
    const char* undefined = OnMacOS ? "Undefined symbols" : "undefined reference";
    EXPECT_FALSE(contains(printed, undefined)) << printed;
    std::size_t logs = 0;
    bool rejected = false;
    const std::string logDir = Join(ws, ".jolt", "log");
    for (const auto& rel : WalkTree(logDir)) {
        if (rel.find("/cxx.check/") == std::string::npos || !rel.ends_with(".log")) continue;
        ++logs;
        const std::string text = ReadFile(Join(logDir, rel));
        EXPECT_TRUE(contains(text, "check.c:\n")) << text;
        EXPECT_TRUE(contains(text, "\ncommand: ")) << text;
        EXPECT_TRUE(contains(text, "\nresult: ")) << text;
        rejected = rejected || (contains(text, undefined) && contains(text, "\nresult: false\n"));
    }
    EXPECT_EQ(logs, 3u);
    EXPECT_TRUE(rejected);

    // Another machine: its local cache is empty. The results come from
    // the shared cache, as the objects do, and the scheduler gets no job
    // (a remote build needs a worker all the same, whose toolchain the
    // fingerprints name, DIST-001).
    RemoveAll(Join(ws, ".jolt"));
    const std::size_t before = schedulerLog.str().size();
    auto again = run({"net"}, true, Join(base, "other-cache"));
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    // No check job runs, nor a compile: their artifacts are downloaded.
    EXPECT_FALSE(contains(printed, "succeeded net@linux-amd64-gcc cxx.check")) << printed;
    EXPECT_FALSE(contains(printed, "cxx.compile")) << printed;
    const std::string after = schedulerLog.str().substr(before);
    EXPECT_TRUE(!contains(after, " finished: ") || contains(after, " finished: 0 succeeded, 0 failed, 0 cancelled")) << after;
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/net/archive/libnet.a"))) << printed;
}

// CXX-016 S12: the compiles on the workers read the precompiled header
// that the cxx.pch job published under its fingerprint, wherever it ran,
// with no warning about an invalid precompiled header, and build what the
// client builds alone.
TEST_F(ClusterTest, CXX016_S12_APrecompiledHeaderBuiltOnOneWorkerIsUsedOnAnother) {
    write("build/rules/.keep", "");
    write("core/jolt.build", "task core {\n  use rule.cxx.library\n  cxx.sources = [\"src/a.cpp\", \"src/b.cpp\"]\n  cxx.headers = [\"src/config.hpp\"]\n"
                             "  cxx.pch     = \"src/pch.hpp\"\n}\n");
    write("core/src/pch.hpp", "#pragma once\n#include <vector>\n#include \"config.hpp\"\n");
    write("core/src/config.hpp", "#pragma once\nconstexpr int base = 40;\n");
    write("core/src/a.cpp", "int a() { std::vector<int> v{base, 1}; return v[0] + v[1]; }\n");
    write("core/src/b.cpp", "int b() { std::vector<int> v{base}; return v[0]; }\n");
    compare({"core"}, 2);
    EXPECT_EQ(printed.find("Winvalid-pch"), std::string::npos) << printed;
    EXPECT_EQ(workerLogs().find("Winvalid-pch"), std::string::npos) << workerLogs();
}

// ENGINE-019: two libraries that require each other build on workers as
// they do locally: each one's compiles get the other's headers, and the
// program links both archives.
TEST_F(ClusterTest, ENGINE019_TwoLibrariesThatRequireEachOtherBuildOnWorkers) {
    write("build/rules/.keep", "");
    for (const auto& [name, other] : {std::pair{"a", "b"}, std::pair{"b", "a"}}) {
        const std::string n = name, o = other;
        write(n + "/jolt.build", "task " + n + " {\n  use rule.cxx.library\n  requires    = [" + o + "]\n  cxx.sources = [\"" + n +
                                     ".cpp\"]\n  cxx.headers = [\"include/" + n + ".h\"]\n  export headers { incpaths = [\"include\"] }\n}\n");
        write(n + "/include/" + n + ".h", "#pragma once\nint " + n + "_own();\nint " + n + "_both();\n");
        write(n + "/" + n + ".cpp", "#include \"a.h\"\n#include \"b.h\"\nint " + n + "_own() { return " + (n == "a" ? "40" : "2") + "; }\nint " + n +
                                        "_both() { return " + n + "_own() + " + o + "_own(); }\n");
    }
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [a]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\n#include \"a.h\"\n#include \"b.h\"\nint main() { std::printf(\"%d %d\\n\", a_both(), b_both()); }\n");
    compare({"app"}, 2);
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")}).value_or(""), "42 42\n");
}

TEST_F(ClusterTest, IDENT002_AGeneratedHeaderOfADependency) {
    write("build/rules/gen.rules", R"(host jolttest

rule gen {
  param header: path
  use host.jolttest
  job {
    inputs  = [header]
    outputs = ["gen/", "gen/gen.h"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", header, "${out}/gen/gen.h"]
  }
  export headers {
    files: list<path>     = outputs(".h")
    incpaths: list<path>  = outputs("gen/")
    defines: list<string> = []
  }
}
)");
    write("gen/jolt.build", "task gen {\n  use rule.gen\n  gen.header = \"gen.h.in\"\n}\n");
    write("gen/gen.h.in", "#pragma once\nconstexpr int generated = 7;\n");
    write("user/jolt.build", "task user {\n  use rule.cxx.executable\n  requires    = [gen]\n  cxx.sources = [\"u.cpp\"]\n}\n");
    write("user/u.cpp", "#include \"gen.h\"\nint main() { return generated - 7; }\n");
    // The candidate header "<job id>:gen/gen.h" names gen's job by the
    // client's job id, which JobDescription.producers maps.
    compare({"user"});
}

// DSL-031 S10: the listing job runs on a worker, and the client creates
// the jobs of the for each from the names of the files in its artifact;
// they run on the workers with their suite files staged, and count them by
// content, as the client does.
TEST_F(ClusterTest, DSL031_S10_OnAClusterTheClientCreatesTheJobsFromTheListingsFileNames) {
    write("build/rules/suites.rules", R"(host jolttest

rule suites.run {
  param listing: path
  use host.jolttest
  job {
    inputs  = [listing]
    outputs = ["suites/"]
    run     = ["${host.jolttest}", "__jolt-test", "split", listing, "${out}/suites"]
  }
  for each f in outputs("suites/*.txt") {
    job {
      inputs  = [f]
      outputs = ["${f.stem}.xml"]
      run     = ["${host.jolttest}", "__jolt-test", "copy", f, "${out}/${f.stem}.xml"]
    }
  }
  export report {
    files: list<path> = outputs(".xml")
  }
}
)");
    write("tests/suites.list", "Parser=parse_empty,parse_long\nLexer=lex_number\n");
    write("tests/jolt.build", "task unittests {\n  use rule.suites.run {\n    listing = \"suites.list\"\n  }\n}\n");
    compare({"unittests"}, 2);
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/report/Parser.xml")), "parse_empty\nparse_long\n");
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/report/Lexer.xml")), "lex_number\n");
}

TEST_F(ClusterTest, IDENT002_APlainJobWithCandidatesAndADepfile) {
    // The second job's candidates are workspace files and the first job's
    // output; it reads one of each, which its depfile names. The worker
    // computes its fingerprint from its depfile, as the client does.
    write("build/rules/proto.rules", R"(host sh

rule proto {
  param src: path
  param imports: list<path>
  use host.sh
  job {
    outputs = ["gen/x.proto"]
    run     = ["${host.sh}", "-c", "echo 'message X {}' > ${out}/gen/x.proto"]
  }
  job {
    inputs     = [src]
    candidates = imports + outputs(".proto")
    depfile    = "deps.d"
    outputs    = ["api.txt"]
    run        = ["${host.sh}", "-c", "c() { while read -r l; do echo $l; done < $1; }; { c $0; c proto/common.proto; c $1; } > ${out}/api.txt; echo api.txt: $0 proto/common.proto $1 > ${out}/deps.d", src] + outputs(".proto")
  }
  export out { files = outputs(".txt") }
}
)");
    write("api/jolt.build", "task api {\n  use rule.proto\n  proto.src     = \"api.proto\"\n  proto.imports = glob(\"proto/*.proto\")\n}\n");
    write("api/api.proto", "message Api {}\n");
    write("api/proto/common.proto", "message Common {}\n");
    write("api/proto/unused.proto", "message Unused {}\n");
    compare({"api"});
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/api/out/api.txt")), "message Api {}\nmessage Common {}\nmessage X {}\n");
}

TEST_F(ClusterTest, DSL008_AToolBuiltByATaskRunsInAnotherTasksJobs) {
    write("build/rules/test.rules", R"(rule greeting {
  param names: list<path>
  tool greet = task greeter@exec
  for each n in names {
    job {
      inputs  = [n]
      outputs = ["${n.stem}.txt"]
      run     = ["${greet}", n, "${out}/${n.stem}.txt"]
    }
  }
  export out { files = outputs(".txt") }
}
)");
    write("greeter/jolt.build", "task greeter {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("greeter/main.cpp", R"(#include <fstream>
#include <string>
int main(int, char** argv) {
    std::ifstream in(argv[1]);
    std::string name;
    in >> name;
    std::ofstream(argv[2]) << "hello, " << name << "\n";
}
)");
    write("api/jolt.build", "task api {\n  use rule.greeting { names = [\"names/a.txt\", \"names/b.txt\"] }\n}\n");
    write("api/names/a.txt", "alice\n");
    write("api/names/b.txt", "bob\n");
    compare({"api"});
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/api/out/a.txt")), "hello, alice\n");
}

TEST_F(ClusterTest, DSL016_ATaskProvidedToolchainAndItsExportedEnvironment) {
    // A fake gcc that a task builds: it writes its name to its output, and
    // whether the exported environment put the SDK's bin on PATH. (Its
    // arguments name the machine's paths of staged files, which differ
    // from one build to the next.)
    write("sdk/fake.c", R"(#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char** argv) {
    const char* out = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[i + 1];
        if (!strcmp(argv[i], "-MF") && i + 1 < argc) {
            FILE* d = fopen(argv[i + 1], "w");
            if (d) fclose(d);
        }
    }
    if (!out && argc > 2 && !strncmp(argv[1], "rcs", 3)) out = argv[2];
    if (!out) return 0;
    FILE* f = fopen(out, "w");
    if (!f) return 1;
    const char* path = getenv("PATH");
    fprintf(f, "FAKE %s\n", path && strstr(path, "/x_sdk/env/sdk/bin") ? "with sdk/bin on PATH" : "without sdk/bin");
    fclose(f);
    return 0;
}
)");
    write("build/rules/sdk.rules", R"(host sh

rule sdk {
  param src: path
  use host.sh
  job {
    inputs  = [src]
    outputs = ["sdk/bin/x-gcc", "sdk/bin/x-g++", "sdk/bin/x-ar", "sdk/sysroot/version.txt"]
    run     = ["${host.sh}", "-c", "for t in gcc g++ ar; do gcc -o ${out}/sdk/bin/x-$t \"$0\" || exit 1; done; echo 1 > ${out}/sdk/sysroot/version.txt", src]
  }
}
)");
    write("sdk/jolt.build", R"(task x_sdk {
  use rule.sdk
  sdk.src = "fake.c"

  export toolchain {
    kind    = "gcc"
    cc      = "sdk/bin/x-gcc"
    cxx     = "sdk/bin/x-g++"
    ar      = "sdk/bin/x-ar"
    sysroot = "sdk/sysroot"
  }
  export env {
    PATH += ["${root}/sdk/bin"]
  }
}
)");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [x_sdk]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "int main() { return 0; }\n");
    // A toolchain defined with task = x_sdk (DSL-023).
    write("build/rules/toolchains.rules", "toolchain x : gcc { task = x_sdk }\n");
    extraConfigs = R"(config yocto-arm64 {
  os        = "linux"
  arch      = "arm64"
  toolchain = "x"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";
    defaultConfig = "yocto-arm64";
    compare({"app"});
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/yocto-arm64/app/bin/app")), "FAKE with sdk/bin on PATH\n");
}

// DSL-016-S10: a job using an msvc toolchain from a task runs on a worker,
// which stages the toolchain task's artifact and resolves its cl, link,
// lib and directories there (DSL-016 rule 12). clang-cl, lld-link and
// llvm-lib with the msvc CRT and the Windows SDK that xwin downloads
// (shell.nix's JOLT_TEST_XWIN), as in msvc_test.cpp.
class MsvcClusterTest : public ClusterTest {
protected:
    void SetUp() override {
        for (const char* p : {"clang-cl", "lld-link", "llvm-lib"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH: run the tests in nix-shell (shell.nix)";
        }
        if (gopp::os::Getenv("JOLT_TEST_XWIN").view().empty()) GTEST_SKIP() << "JOLT_TEST_XWIN isn't set: run the tests in nix-shell (shell.nix)";
        // The scheduler names the worker each job succeeded on.
        schedulerVerbose = true;
        ClusterTest::SetUp();
    }
};

TEST_F(MsvcClusterTest, DSL016_S10_AJobUsingAnMsvcToolchainFromATaskRunsOnAWorker) {
    // The toolchain task's tree: xwin's CRT and SDK, and the programs.
    const std::string files = Join(ws, "sdk/files");
    const std::string xwin(gopp::os::Getenv("JOLT_TEST_XWIN").view());
    for (const auto& rel : WalkTree(xwin)) {
        const std::string src = Join(xwin, rel), dst = Join(files, rel);
        if (IsDir(src)) {
            MkdirAll(dst);
            continue;
        }
        ASSERT_TRUE(CopyFile(src, dst)) << src;
        Chmod(dst, 0644);
    }
    MkdirAll(Join(files, "bin"));
    for (const char* name : {"clang-cl", "lld-link", "llvm-lib"}) {
        ASSERT_TRUE(CopyFile(*jolt::testing::OnPath(name), Join(files, "bin", name))) << name;
        Chmod(Join(files, "bin", name), 0755);
    }
    auto crts = ReadDirNames(Join(files, "VC/Tools/MSVC"));
    auto sdks = ReadDirNames(Join(files, "Windows Kits/10/Include"));
    ASSERT_EQ(crts.size(), 1u);
    ASSERT_EQ(sdks.size(), 1u);
    const std::string crt = crts[0], sdk = sdks[0];
    write("sdk/jolt.build", "task msvc_sdk {\n  use rule.tree {\n    files = { \".\" = \"files\" }\n  }\n\n  export toolchain {\n    kind     = \"msvc\"\n"
                            "    cl       = \"tree/bin/clang-cl\"\n    link     = \"tree/bin/lld-link\"\n    lib      = \"tree/bin/llvm-lib\"\n"
                            "    incpaths = [\"tree/VC/Tools/MSVC/" + crt + "/include\", \"tree/Windows Kits/10/Include/" + sdk + "/ucrt\"]\n"
                            "    libpaths = [\"tree/VC/Tools/MSVC/" + crt + "/lib/x64\", \"tree/Windows Kits/10/Lib/" + sdk + "/ucrt/x64\", \"tree/Windows Kits/10/Lib/" +
                            sdk + "/um/x64\"]\n  }\n}\n");
    write("build/rules/toolchains.rules", "toolchain winsdk : msvc { task = msvc_sdk }\n");
    // A library and a program that links it.
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources  = [\"src/lib.c\"]\n  cxx.headers  = [\"include/lib.h\"]\n"
                            "  cxx.incpaths = [\"include\"]\n  cxx.flags    = [\"/MD\"]\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("lib/include/lib.h", "int lib_answer(void);\n");
    write("lib/src/lib.c", "#include <stdio.h>\n#include \"lib.h\"\nint lib_answer(void) { return 42; }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n  cxx.flags   = [\"/MD\", \"/EHsc\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\nextern \"C\" {\n#include \"lib.h\"\n}\nint main() {\n  std::printf(\"%d\\n\", lib_answer());\n  return 0;\n}\n");
    extraConfigs = R"(config windows-amd64-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "winsdk"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";
    defaultConfig = "windows-amd64-msvc";
    // -rr: no job runs on the client (DIST-007). The worker's artifacts
    // and fingerprints are the local build's.
    remoteOnly = true;
    // In another Jolt's job (jolt.verify), whose own directories are below
    // /jolt, the jobs see their directories at their real paths
    // (SANDBOX-009), which differ between the client and the worker:
    // lld-link's PDB records those of lld-link and of the objects, and the
    // executable the PDB's signature (/Brepro). There, only their presence
    // is compared.
    if (base == "/jolt" || base.starts_with("/jolt/")) volatileSuffixes = {".exe", ".pdb"};
    auto r = compare({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/windows-amd64-msvc/app/bin/app.exe"))) << "no app.exe";
    // The compile, archive and link jobs ran on the worker, with the
    // programs of the staged artifact of msvc_sdk.
    const std::string log = schedulerLog.str();
    for (const char* job : {"lib@windows-amd64-msvc cxx.compile", "lib@windows-amd64-msvc cxx.archive", "app@windows-amd64-msvc cxx.compile",
                            "app@windows-amd64-msvc cxx.link"}) {
        bool onW1 = false;
        std::istringstream lines(log);
        for (std::string line; std::getline(lines, line);) {
            if (contains(line, job) && contains(line, "succeeded on w1")) onW1 = true;
        }
        EXPECT_TRUE(onW1) << job << " didn't succeed on w1:\n" << log;
    }
}

// DSL-034 rule 11: a unit test built with a gcc toolchain from a task runs
// on a worker, which stages the toolchain artifact and finds the program's
// loader and its libraries there: libstdc++.so.6 in a directory the driver
// reports, and libhello.so in the one runtime_libpaths names. The SDK is
// the one of toolchain_runtime_test.cpp (gcc_sdk.hpp).
TEST_F(ClusterTest, DSL034_AUnitTestBuiltWithAToolchainFromATaskRunsOnAWorker) {
    namespace gccsdk = jolt::testing::gccsdk;
    std::string unavailable;
    gccsdk::LayOut(Join(ws, "sdk/files"), Join(base, "vendor"), Join(base, "vendor-cache"), unavailable);
    if (!unavailable.empty()) GTEST_SKIP() << unavailable;
    ASSERT_FALSE(HasFatalFailure());
    write("sdk/jolt.build", gccsdk::sdkBuild("tree/opt/hello/lib"));
    write("build/rules/toolchains.rules", "toolchain sdk : gcc { task = gcc_sdk }\n");
    write("app/jolt.build", gccsdk::appBuild("hello", ""));
    write("app/tests.cpp", gccsdk::testsSource("hello"));
    extraConfigs = gccsdk::configText;
    defaultConfig = "linux-amd64-sdk";
    // -rr: no job runs on the client (DIST-007).
    remoteOnly = true;
    // The report holds when the tests ran and how long they took.
    volatileSuffixes = {".xml"};
    auto r = compare({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    const std::string xml = readFile(Join(ws, ".jolt/out/linux-amd64-sdk/unittests/report/hello.tests.xml"));
    EXPECT_TRUE(contains(xml, "name=\"IsStartedByTheSdksLoader\"")) << xml;
    EXPECT_TRUE(contains(xml, "failures=\"0\"")) << xml;
}

// CXX-015 rule 9, DSL-016 rule 12: a link that splits with the objcopy of
// a toolchain from a task runs on a worker, which gets the objcopy as
// TaskToolchain.objcopy and resolves it in the toolchain artifact it
// staged; the files and fingerprints equal the local build's. The SDK
// is gcc_sdk.hpp's, with its own objcopy.
TEST_F(ClusterTest, CXX015_ALinkThatSplitsWithATaskToolchainsObjcopyRunsOnAWorker) {
    namespace gccsdk = jolt::testing::gccsdk;
    std::string unavailable;
    gccsdk::LayOut(Join(ws, "sdk/files"), Join(base, "vendor"), Join(base, "vendor-cache"), unavailable);
    if (!unavailable.empty()) GTEST_SKIP() << unavailable;
    ASSERT_FALSE(HasFatalFailure());
    write("sdk/jolt.build", gccsdk::sdkBuild("", true));
    write("build/rules/toolchains.rules", "toolchain sdk : gcc { task = gcc_sdk }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources     = [\"main.cpp\"]\n  cxx.split_debug = true\n}\n");
    write("app/main.cpp", "int main() { return 0; }\n");
    extraConfigs = gccsdk::configText;
    defaultConfig = "linux-amd64-sdk";
    // -rr: no job runs on the client (DIST-007).
    remoteOnly = true;
    auto r = compare({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_FALSE(readFile(Join(ws, ".jolt/out/linux-amd64-sdk/app/debug/app.debug")).empty());
}

// DSL-040 S08: a compile and a link that resolve a pkg-config module of a
// toolchain task's sysroot run on a worker, which resolves it in the
// toolchain artifact it staged, not on its machine; the files and
// fingerprints equal the local build's. The SDK is gcc_sdk.hpp's.
TEST_F(ClusterTest, DSL040_S08_AWorkerThatDoesntHaveTheLibraryLinksItFromTheToolchainArtifact) {
    namespace gccsdk = jolt::testing::gccsdk;
    std::string unavailable;
    gccsdk::LayOut(Join(ws, "sdk/files"), Join(base, "vendor"), Join(base, "vendor-cache"), unavailable);
    if (!unavailable.empty()) GTEST_SKIP() << unavailable;
    ASSERT_FALSE(HasFatalFailure());
    write("sdk/files/sysroot/usr/include/greet/greeting.h", "const char* greet(void);\n");
    write("sdk/files/sysroot/usr/lib/pkgconfig/greet.pc", "prefix=/usr\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\n\nName: greet\n"
                                                              "Description: greet\nVersion: 1\nCflags: -I${includedir}/greet\nLibs: -L${libdir} -lgreet\n");
    write("sdk/jolt.build", gccsdk::sdkBuild());
    write("build/rules/toolchains.rules", "toolchain sdk : gcc { task = gcc_sdk }\n");
    write("build/rules/system.rules", "syslib greet { pkgconfig = \"greet\" }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [syslib.greet]\n  cxx.sources = [\"main.cpp\"]\n"
                            "  cxx.libs    = [\"gcc_s\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\nextern \"C\" {\n#include \"greeting.h\"\n}\nint main() { std::puts(greet()); return 0; }\n");
    extraConfigs = gccsdk::configText;
    defaultConfig = "linux-amd64-sdk";
    // -rr: no job runs on the client (DIST-007).
    remoteOnly = true;
    auto r = compare({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_TRUE(contains(readFile(Join(ws, ".jolt/out/linux-amd64-sdk/app/bin/app")), "libgreet.so"));
}

TEST_F(ClusterTest, CMAKE001_RuleCmakeInPerEdgeMode) {
    for (const char* p : {"cmake", "ninja"}) {
        if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
    }
    if (!HasShell()) GTEST_SKIP() << "there is no /bin/sh";
    write("build/rules/.keep", "");
    write("mini/jolt.build", "task mini {\n  use rule.cmake\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    write("mini/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(mini C)
add_library(mini mini.c)
target_include_directories(mini PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}> $<INSTALL_INTERFACE:include>)
install(TARGETS mini EXPORT miniTargets ARCHIVE DESTINATION lib)
install(FILES mini.h DESTINATION include)
install(EXPORT miniTargets FILE miniConfig.cmake DESTINATION lib/cmake/mini)
)");
    write("mini/src/mini.h", "#pragma once\nconst char* mini_greeting(void);\n");
    write("mini/src/mini.c", "#include \"mini.h\"\nconst char* mini_greeting(void) { return \"hi\"; }\n");
    // A depfile edge's candidate summary hashes keys that name the
    // configure job by the client's job id (JobDescription.producers).
    compare({"mini"});
    EXPECT_TRUE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/mini/archive/install/lib/libmini.a")));
}

// NINJA-001 rule 9: a rule.ninja compile of project/build/build.ninja,
// which reads ../src/a.c, runs on a worker and includes ../inc/x.h, which
// no edge names: the worker gets the files of the tree the build file's
// relative paths reach, project/, with the job.
TEST_F(ClusterTest, NINJA001_ACompileOnAWorkerIncludesAHeaderNoEdgeNames) {
    if (!HasShell()) GTEST_SKIP() << "there is no /bin/sh";
    write("build/rules/.keep", "");
    write("project/build/jolt.build", "task app {\n  use rule.ninja\n}\n");
    write("project/build/build.ninja", "rule cc\n  command = gcc -MD -MF $out.d -c $in -o $out\n  deps = gcc\n  depfile = $out.d\n"
                                       "rule link\n  command = gcc $in -o $out\nbuild a.o: cc ../src/a.c\nbuild app: link a.o\n");
    write("project/src/a.c", "#include \"../inc/x.h\"\nint main(void) { return ANSWER; }\n");
    write("project/inc/x.h", "#define ANSWER 0\n");
    remoteOnly = true;  // every job on the worker
    compare({"app"});
    EXPECT_TRUE(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc/app/files/build/app")}).has_value());
}

// AUTOTOOLS-001-S08: rule.autotools's configure and build jobs run on
// two workers of a cluster, and the install tree is the local build's: the
// configured tree names the toolchain, Jolt's pkg-config and the
// dependencies by paths that are the same on every machine.
TEST_F(ClusterTest, AUTOTOOLS001_S08_TheJobsRunOnTwoWorkersWithTheSameResult) {
    if (!jolt::testing::OnPath("make")) GTEST_SKIP() << "make isn't on PATH";
    if (!HasShell()) GTEST_SKIP() << "there is no /bin/sh";
    write("build/rules/.keep", "");
    write("ffi/jolt.build", "task ffi {\n  use rule.autotools { libs = [\"ffi\"] }\n}\n");
    write("ffi/configure", "#!/bin/sh\nfor a in \"$@\"; do\n  case $a in\n    --*) ;;\n    *=*) eval \"${a%%=*}=\\${a#*=}\" ;;\n  esac\ndone\n"
                           "cat > Makefile <<EOF\nall: libffi.a\nlibffi.a: ffi.c ffi.h\n\t$CC $CPPFLAGS $CFLAGS -c ffi.c -o ffi.o\n\t$AR cr libffi.a ffi.o\n"
                           "\t$RANLIB libffi.a\ninstall: all\n\tmkdir -p \\$(DESTDIR)/lib \\$(DESTDIR)/include\n\tcp libffi.a \\$(DESTDIR)/lib/\n"
                           "\tcp ffi.h \\$(DESTDIR)/include/\nEOF\n");
    Chmod(Join(ws, "ffi/configure"), 0755);
    write("ffi/ffi.h", "#pragma once\nint ffi_answer(void);\n");
    write("ffi/ffi.c", "#include \"ffi.h\"\nint ffi_answer(void) { return 42; }\n");
    compare({"ffi"}, 2);
    EXPECT_TRUE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/ffi/archive/install/lib/libffi.a")));
}

TEST_F(ClusterTest, CXX007_RuleGoogletestRun) {
    write("build/rules/system.rules", "syslib googletest { libs = [\"gtest\"] }\n");
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = ["lib.cpp"]
  cxx.headers = ["lib.h"]
  export headers { incpaths = ["."] }
}

task lib.tests {
  use rule.cxx.executable
  requires    = [lib, syslib.googletest]
  cxx.sources = ["tests.cpp"]
}

task unittests {
  requires = [lib.tests]
  use rule.googletest.run
}
)");
    write("lib/lib.h", "#pragma once\nint lib();\n");
    write("lib/lib.cpp", "#include \"lib.h\"\nint lib() { return 1; }\n");
    write("lib/tests.cpp", R"(#include <gtest/gtest.h>
#include "lib.h"
TEST(Lib, One) { EXPECT_EQ(lib(), 1); }
int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
)");
    // The report has times in it, which differ from run to run.
    volatileSuffixes = {".xml"};
    compare({"unittests"});
    EXPECT_TRUE(contains(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/report/lib.tests.xml")), "tests=\"1\" failures=\"0\""));
}

TEST_F(ClusterTest, DOWNLOAD001_ADownloadRunsOnAWorker) {
    auto [url, sha] = serve("data-1.0.tar.gz", tarGzOf({{"a.txt", "alpha\n"}, {"sub/b.txt", "beta\n"}}, "data-1.0"));
    write("build/rules/.keep", "");
    write("data/jolt.build", "task data {\n  use rule.http.get\n  http.url    = \"" + url + "\"\n  http.sha256 = \"" + sha + "\"\n  http.strip  = 1\n}\n");
    compare({"data"});
}

TEST_F(ClusterTest, DSL046_AHostProgramAtAPathIsRunThereOnTheWorker) {
    // Outside the PATH of the client and of the worker.
    const std::string tool = Join(base, "fixed/tool");
    MkdirAll(Join(base, "fixed"));
    CopyFile(jolt::testing::HelperProgram(), tool);
    write("build/rules/tool.rules", "host tool { path = \"" + tool + "\" }\n\nrule tool {\n  param from: path\n  use host.tool\n  job {\n    inputs  = [from]\n    outputs = [\"msg.txt\"]\n"
                                    "    run     = [\"${host.tool}\", \"__jolt-test\", \"copy\", from, \"${out}/msg.txt\"]\n  }\n\n  export out { files = outputs(\".txt\") }\n}\n");
    write("hello/in.txt", "copied\n");
    write("hello/jolt.build", "task hello {\n  use rule.tool { from = \"in.txt\" }\n}\n");
    compare({"hello"});
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/hello/out/msg.txt")), "copied\n");
}

TEST_F(ClusterTest, DSL015_AHostProgramsDirsAreReadableOnTheWorker) {
    // A host program of the workspace with a data directory beside it
    // (DSL-015), on the PATH of both the client and the worker. The job
    // reads the data directory beside the program's path (a dirname
    // without ${...}, which the recipe language would read).
    std::string tool = Join(base, "tool");
    MkdirAll(Join(tool, "bin"));
    MkdirAll(Join(tool, "share", "greet"));
    WriteFile(Join(tool, "bin", "greet"), "#!/bin/sh\n");
    Chmod(Join(tool, "bin", "greet"), 0755);
    WriteFile(Join(tool, "share", "greet", "msg"), "from the data directory\n");
    std::string saved(gopp::os::Getenv("PATH").view());
    gopp::os::Setenv("PATH", Join(tool, "bin") + jolt::testing::PathSep + saved);
    struct Restore {
        std::string p;
        ~Restore() { gopp::os::Setenv("PATH", p); }
    } restore{saved};
    write("build/rules/greet.rules", R"(host sh
host greet {
  dirs = ["../share/greet"]
}

rule greet {
  use host.sh
  use host.greet
  job {
    outputs = ["msg.txt"]
    run     = ["${host.sh}", "-c", "IFS=/; set -- $0; d=; i=1; for p; do [ $i -lt $# ] && d=\"$d$p/\"; i=$((i+1)); done; IFS=' '; read l < \"$d../share/greet/msg\" && echo \"$l\" > ${out}/msg.txt", "${host.greet}"]
  }
  export out { files = outputs(".txt") }
}
)");
    write("hello/jolt.build", "task hello {\n  use rule.greet\n}\n");
    // Its dirs, as the client evaluated them, are in the description
    // (JobExecution.host_programs), and resolved beside the program the
    // worker finds on its PATH.
    compare({"hello"});
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/hello/out/msg.txt")), "from the data directory\n");
}

TEST_F(ClusterTest, DSL025_APythonJobGetsThePathsOfTheMachineThatRunsIt) {
    // A job written in Python (DSL-025), run by the worker with its python3:
    // its globals' paths are those of the worker's staging, where it reads
    // its input and a dependency's file and writes its output; the same
    // fingerprint and the same artifact as the local build (ADR-0006).
    if (!jolt::testing::OnPath("python3")) GTEST_SKIP() << "no python3 on PATH";
    write("build/rules/gen.rules", R"(rule gen.text {
  param words: list<string>
  param tpl: path

  job {
    inputs  = [tpl] + deps.data.files
    outputs = ["gen/text.txt"]
    run     = python {
        import jolt
        text = tpl.read_text().format(" ".join(words), deps.data.files[0].read_text().strip())
        (out / "gen/text.txt").write_text(text + str(out.is_absolute()))
    }
  }
  export out { files = outputs(".txt") }
}
rule gen.data {
  job {
    outputs = ["data.txt"]
    run     = python ["data.py", "from the dependency"]
  }
  export data { files = outputs(".txt") }
}
)");
    write("build/rules/data.py", "import sys\n(out / 'data.txt').write_text(sys.argv[1] + '\\n')\n");
    write("data/jolt.build", "task data {\n  use rule.gen.data\n}\n");
    write("app/tpl.txt", "{0}, {1}: ");
    write("app/jolt.build", "task app {\n  requires = [data]\n  use rule.gen.text {\n    words = [\"hello\", \"world\"]\n    tpl   = \"tpl.txt\"\n  }\n}\n");
    compare({"app"});
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/out/gen/text.txt")), "hello world, from the dependency: True");
}

TEST_F(ClusterTest, PKGCONFIG002_ACompileAndLinkWithAPkgConfigSyslib) {
    // A library of the machine described by a pkg-config module, found
    // through PKG_CONFIG_PATH by the client and by the worker (which share
    // this process's environment): the worker resolves the module itself
    // and gives the compile its cflags and the link its libs
    // (JobExecution.syslibs with pkgconfig).
    auto ar = jolt::testing::OnPath("ar");
    if (!ar) GTEST_SKIP() << "ar isn't on PATH";
    std::string machine = Join(base, "machine");
    MkdirAll(Join(machine, "include", "greet"));
    MkdirAll(Join(machine, "lib", "pkgconfig"));
    WriteFile(Join(machine, "include", "greet", "greet.h"), "#pragma once\nint greet_answer(void);\n");
    WriteFile(Join(machine, "greet.c"), "int greet_answer(void) { return 42; }\n");
    ASSERT_TRUE(jolt::ident::Output({gcc, "-c", "-o", Join(machine, "greet.o"), Join(machine, "greet.c")}));
    ASSERT_TRUE(jolt::ident::Output({*ar, "rcs", Join(machine, "lib", "libgreet.a"), Join(machine, "greet.o")}));
    WriteFile(Join(machine, "lib", "pkgconfig", "greet.pc"),
              "prefix=" + machine + "\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\n\nName: greet\nDescription: greet for tests\n" +
                  "Version: 1.2.3\nLibs: -L${libdir} -lgreet\nCflags: -I${includedir}/greet\n");
    auto [old, oldSet] = gopp::os::LookupEnv("PKG_CONFIG_PATH");
    struct Restore {
        std::optional<std::string> v;
        ~Restore() {
            if (v) gopp::os::Setenv("PKG_CONFIG_PATH", *v);
            else gopp::os::Unsetenv("PKG_CONFIG_PATH");
        }
    } restore{oldSet ? std::optional<std::string>(old.view()) : std::nullopt};
    gopp::os::Setenv("PKG_CONFIG_PATH", Join(machine, "lib", "pkgconfig"));
    write("build/rules/system.rules", "syslib greet {\n  pkgconfig = \"greet\"\n}\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [syslib.greet]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\nextern \"C\" {\n#include <greet.h>\n}\nint main() { std::printf(\"%d\\n\", greet_answer()); }\n");
    compare({"app"});
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")}).value_or(""), "42\n");
}

// ---- DIST-005: the build's Nix environment
//
// These tests run where the test program runs: in the Nix shell of
// shell.nix, with /nix/store and nix-store. Their jolt.workspace names a
// Nix shell, which the fake nix-shell dumps as this process's environment
// (nixShell), so the client's build has a Nix environment, and the
// workers, in this process, have Nix.
// Workers given a jolt::testing::FakeNixStore realise from a binary cache
// the test controls (the store paths are already in this machine's store,
// so their jobs run); the others use the machine's store through nix-store,
// where every store path of the shell is already valid, so realising it
// needs no binary cache. No test realises from a real Nix binary cache.

namespace {

// The store path, by name, that sh resolves to, if the test program runs
// in a Nix shell with Nix.
std::optional<std::string> nixShellSh() {
    if (!IsDir("/nix/store") || !jolt::testing::OnPath("nix-store")) return std::nullopt;
    auto sh = jolt::testing::OnPath("sh");
    if (!sh) return std::nullopt;
    std::string real = Canonical(*sh);
    if (!real.starts_with("/nix/store/")) return std::nullopt;
    return real.substr(11, real.find('/', 11) - 11);
}

}  // namespace

#define REQUIRE_NIX_SHELL()                                                                         \
    auto shStorePath = nixShellSh();                                                                \
    if (!shStorePath) GTEST_SKIP() << "the test program doesn't run in a Nix shell with sh from it"; \
    nixShell = true;                                                                                \
    (void)shStorePath

TEST_F(ClusterTest, DIST005_S01_AJobThatUsesHostProgramsRunsOnAWorkerWithoutAFingerprintMismatch) {
    REQUIRE_NIX_SHELL();
    for (const char* p : {"cmake", "ninja"}) {
        auto exe = jolt::testing::OnPath(p);
        if (!exe || !Canonical(*exe).starts_with("/nix/store/")) GTEST_SKIP() << p << " isn't on PATH from the Nix store";
    }
    if (!HasShell()) GTEST_SKIP() << "there is no /bin/sh";
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = std::make_shared<jolt::testing::FakeNixStore>()});
    write("build/rules/.keep", "");
    write("proj/jolt.build", "task proj {\n  use rule.cmake\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    write("proj/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(mini C)
add_library(mini mini.c)
install(TARGETS mini ARCHIVE DESTINATION lib)
)");
    write("proj/src/mini.c", "int mini(void) { return 1; }\n");
    // cmake, ninja and sh are identified by their store paths, which the
    // worker resolves through the exported PATH; the same fingerprints as
    // the local build, and no mismatch.
    compare({"proj"});
    EXPECT_TRUE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/proj/archive/install/lib/libmini.a")));
    EXPECT_TRUE(contains(worker("w1").log->str(), "prepared the Nix environment")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_S02_AnEnvironmentIsPreparedOncePerWorkerNotOncePerJob) {
    REQUIRE_NIX_SHELL();
    std::vector<std::shared_ptr<jolt::testing::FakeNixStore>> stores;
    for (int k = 1; k <= 4; ++k) {
        stores.push_back(std::make_shared<jolt::testing::FakeNixStore>());
        startWorker("w" + std::to_string(k), WorkerSetup{.has_nix = true, .nix_store = stores.back()});
    }
    write("build/rules/test.rules", plainRules);
    write("big/in.txt", "a\n");
    std::string recipe;
    std::vector<std::string> requests;
    for (int k = 0; k < 200; ++k) {
        recipe += std::format("task t{:03} {{\n  use rule.text.shout {{ src = \"in.txt\" }}\n}}\n", k);
        requests.push_back(std::format("t{:03}", k));
    }
    write("big/jolt.build", recipe);
    workspace(true);
    auto r = run(requests, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << workerLogs();
    int total = 0;
    for (std::size_t k = 0; k < stores.size(); ++k) {
        EXPECT_LE(stores[k]->Realisations(), 1) << "w" << k + 1;
        EXPECT_LE(count(workers[k]->log->str(), "prepared the Nix environment"), 1u) << workers[k]->log->str();
        total += stores[k]->Realisations();
    }
    EXPECT_GE(total, 1);
}

TEST_F(ClusterTest, DIST005_S04_AJobWhoseEnvironmentNoWorkerCanPrepareFailsAfterTheNoWorkerWait) {
    REQUIRE_NIX_SHELL();
    startWorker("w1", WorkerSetup{.has_nix = false, .nix_store = nullptr});
    // The client, in the environment it exports, could run it (DIST-001
    // rule 27): no worker can.
    remoteOnly = true;
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    workspace(true);
    auto r = run({"gen"}, true, Join(base, "remote-cache"));
    EXPECT_EQ(r.exit_code, 1);
    std::string err = errors(r);
    // The scheduler of these tests waits 5 s rather than 60 s.
    EXPECT_TRUE(contains(err, "gen")) << err;
    EXPECT_TRUE(contains(err, "linux/amd64")) << err;
    EXPECT_TRUE(contains(err, "the Nix environment")) << err;
    EXPECT_TRUE(contains(err, "has Nix")) << err;
}

TEST_F(ClusterTest, DIST005_S05_AWorkerThatCantRealiseAStorePathDoesntTakeTheJob) {
    REQUIRE_NIX_SHELL();
    // A return to ready that counted would fail the job.
    maxReturns = 0;
    stopScheduler.close();
    schedulerExit.recv();
    startScheduler();
    auto w1Store = std::make_shared<jolt::testing::FakeNixStore>();
    w1Store->unrealisable.insert(*shStorePath);
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = w1Store});
    startWorker("w2", WorkerSetup{.has_nix = true, .nix_store = std::make_shared<jolt::testing::FakeNixStore>()});
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\nb\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
    workspace(true);
    auto r = run({"gen"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
    // w1 was tried once, and got no other job that needs the environment.
    EXPECT_EQ(count(worker("w1").log->str(), "can't prepare the Nix environment"), 1u) << workerLogs();
    EXPECT_TRUE(contains(worker("w1").log->str(), "/nix/store/" + *shStorePath)) << workerLogs();
    EXPECT_TRUE(contains(worker("w2").log->str(), "prepared the Nix environment")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_S06_AStorePathNoWorkerCanRealiseFailsTheJobNamingIt) {
    REQUIRE_NIX_SHELL();
    auto store = std::make_shared<jolt::testing::FakeNixStore>();
    store->unrealisable.insert(*shStorePath);
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = store});
    remoteOnly = true;  // as in S04
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    workspace(true);
    auto r = run({"gen"}, true, Join(base, "remote-cache"));
    EXPECT_EQ(r.exit_code, 1);
    std::string err = errors(r);
    EXPECT_TRUE(contains(err, "linux/amd64")) << err;
    EXPECT_TRUE(contains(err, "the Nix environment")) << err;
    EXPECT_TRUE(contains(err, "/nix/store/" + *shStorePath)) << err;
}

TEST_F(ClusterTest, DIST005_S07_TheEnvironmentIsntExportedToAnotherPlatform) {
    REQUIRE_NIX_SHELL();
    auto store = std::make_shared<jolt::testing::FakeNixStore>();
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = store});
    extraConfigs = "config linux-arm64-gcc {\n  os        = \"linux\"\n  arch      = \"arm64\"\n  toolchain = \"gcc\"\n}\n";
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    workspace(true);
    auto r = run({"gen@linux-arm64-gcc"}, true, Join(base, "remote-cache"));
    EXPECT_EQ(r.exit_code, 1);
    std::string err = errors(r);
    EXPECT_TRUE(contains(err, "the Nix environment can't be exported to linux/arm64")) << err;
    EXPECT_TRUE(contains(err, "gen@linux-arm64-gcc")) << err;
    // It wasn't sent to the cluster.
    EXPECT_EQ(store->Realisations(), 0);
    EXPECT_FALSE(contains(worker("w1").log->str(), "Nix environment")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_S09_ALaterBuildReusesTheStorePathsAWorkerKept) {
    REQUIRE_NIX_SHELL();
    if (jolt::testing::NixStoreReadOnly()) GTEST_SKIP() << "the machine's Nix store is read-only here";
    // The machine's store, through nix-store: the worker roots the shell's
    // store paths in its cache directory.
    startWorker("w1");
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    workspace(true);
    auto first = run({"gen"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(first.exit_code, 0) << errors(first) << workerLogs();
    EXPECT_EQ(count(worker("w1").log->str(), "prepared the Nix environment"), 1u) << workerLogs();
    std::size_t roots = 0;
    for (const auto& name : ReadDirNames(Join(base, "w1", "cache", "worker", "nix-roots"))) {
        if (Readlink(Join(base, "w1", "cache", "worker", "nix-roots", name)) == "/nix/store/" + *shStorePath) ++roots;
    }
    EXPECT_EQ(roots, 1u) << "sh's store path is rooted";
    // The worker restarts, and a later build after an edit needs nothing
    // realised: it keeps the store paths.
    stopWorker("w1");
    startWorker("w1");
    write("gen/in.txt", "a\nb\n");
    auto later = run({"gen"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(later.exit_code, 0) << errors(later) << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/out.txt")), "a!\nb!\n");
    EXPECT_FALSE(contains(worker("w1").log->str(), "prepared the Nix environment")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_S11_AWorkerWithoutNixGetsOnlyJobsThatDontNeedTheEnvironment) {
    REQUIRE_NIX_SHELL();
    // docs: a download, which uses no host program, system program, system
    // library or toolchain.
    auto [url, sha] = serve("docs-1.0.tar.gz", tarGzOf({{"index.html", "<p>docs</p>\n"}}, "docs-1.0"));
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = std::make_shared<jolt::testing::FakeNixStore>()});
    startWorker("w3", WorkerSetup{.has_nix = false, .nix_store = nullptr});
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    write("docs/jolt.build", "task docs {\n  use rule.http.get\n  http.url    = \"" + url + "\"\n  http.sha256 = \"" + sha + "\"\n  http.strip  = 1\n}\n");
    workspace(true);
    auto r = run({"gen", "docs"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << workerLogs();
    EXPECT_FALSE(contains(worker("w3").log->str(), "can't prepare the Nix environment")) << "w3 was assigned a job that needs it\n" << workerLogs();
    EXPECT_TRUE(contains(worker("w1").log->str(), "prepared the Nix environment")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_S12_ANixToolchainsIdentityComesFromTheExportedEnvironment) {
    REQUIRE_NIX_SHELL();
    if (!Canonical(gcc).starts_with("/nix/store/")) GTEST_SKIP() << "gcc isn't a Nix toolchain here";
    // The only worker has Nix and offers no toolchain at all: the scheduler
    // could choose no identity for gcc.
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = std::make_shared<jolt::testing::FakeNixStore>(), .toolchain = false});
    write("build/rules/.keep", "");
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n  cxx.headers = [\"a.h\"]\n}\n");
    write("lib/a.h", "#pragma once\nint a();\n");
    write("lib/a.cpp", "#include \"a.h\"\nint a() { return 42; }\n");
    compare({"lib"});
    EXPECT_TRUE(contains(schedulerLog.str(), "toolchains none")) << schedulerLog.str();
    EXPECT_TRUE(contains(worker("w1").log->str(), "prepared the Nix environment")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_S13_ANixShellWithoutAWorkingNixStoreFailsTheBuildBeforeItStarts) {
    // jolt.workspace names the Nix shell "shell.nix" and the client's PATH
    // has no nix-store: only nix-instantiate and nix-shell.
    nixShell = true;
    auto env = jolt::ident::ProcessEnvironment();
    std::erase_if(env, [](const auto& kv) { return kv.first == "PATH"; });
    env.emplace_back("PATH", jolt::testing::FakeNixPrograms(Join(base, "no-nix-store")));
    clientEnv = env;
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = nullptr});
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\nb\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
    for (bool remote : {false, true}) {
        workspace(remote);
        auto r = run({"gen"}, remote, Join(base, remote ? "remote-cache" : "local-cache"));
        EXPECT_EQ(r.exit_code, 2) << (remote ? "remote: " : "local: ") << errors(r) << printed;
        EXPECT_TRUE(contains(errors(r), "nix-store")) << errors(r);
        EXPECT_TRUE(contains(errors(r), "wasn't found")) << errors(r);
        // No job is looked up or run, and nothing reaches the cluster: never
        // a build without its Nix environment.
        EXPECT_FALSE(contains(printed, "succeeded")) << printed;
        EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/gen"))) << printed;
    }
    EXPECT_FALSE(contains(schedulerLog.str(), "opened")) << schedulerLog.str();
    EXPECT_FALSE(contains(worker("w1").log->str(), "Nix environment")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_S14_AJobsDescriptionSaysItsToolchainIsTheEnvironmentsNixToolchain) {
    REQUIRE_NIX_SHELL();
    if (!Canonical(gcc).starts_with("/nix/store/")) GTEST_SKIP() << "gcc isn't a Nix toolchain here";
    // Worker w1 has Nix and offers a gcc, but not of the Nix toolchain's
    // identity: the same driver through links outside the store, which it
    // identifies by content (IDENT-001).
    std::string links = Join(base, "links");
    MkdirAll(links);
    Symlink(Canonical(gcc), Join(links, "gcc"));
    Symlink(Canonical(Join(Dir(gcc), "g++")), Join(links, "g++"));
    auto offered = jolt::dist::IdentifyToolchain(jolt::dist::ConfiguredToolchain{"gcc", Join(links, "gcc")}, Join(base, "id-cache"));
    ASSERT_TRUE(std::holds_alternative<jolt::dist::WorkerToolchain>(offered)) << std::get<std::string>(offered);
    auto spec = jolt::ident::DiscoverGnuToolchain("gcc", Join(Dir(gcc), "g++"));
    ASSERT_TRUE(std::holds_alternative<jolt::ident::ToolchainSpec>(spec));
    auto nix = jolt::ident::DiscoverNixToolchain(std::get<jolt::ident::ToolchainSpec>(spec));
    ASSERT_TRUE(std::holds_alternative<jolt::ident::NixToolchain>(nix));
    ASSERT_NE(std::get<jolt::dist::WorkerToolchain>(offered).identity,
              jolt::ident::NixToolchainIdentity(std::get<jolt::ident::ToolchainSpec>(spec), std::get<jolt::ident::NixToolchain>(nix)))
        << "w1 must offer no gcc of the Nix toolchain's identity";
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = std::make_shared<jolt::testing::FakeNixStore>(), .driver = Join(links, "gcc")});
    write("build/rules/.keep", "");
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n  cxx.headers = [\"a.h\"]\n}\n");
    write("lib/a.h", "#pragma once\nint a();\n");
    write("lib/a.cpp", "#include \"a.h\"\nint a() { return 42; }\n");
    // A job without nix_toolchain would need a worker that reports its
    // identity, which none does: the jobs run on w1 only because each is
    // described with nix_toolchain set, and w1 realises the toolchain from
    // the environment, with the client's fingerprints.
    compare({"lib"});
    EXPECT_TRUE(contains(schedulerLog.str(), "toolchains gcc " + std::get<jolt::dist::WorkerToolchain>(offered).version + " (" + Join(links, "gcc") + ")")) << schedulerLog.str();
    EXPECT_TRUE(contains(worker("w1").log->str(), "prepared the Nix environment")) << workerLogs();
    EXPECT_FALSE(contains(worker("w1").log->str(), "has no toolchain of identity")) << workerLogs();
}

// ---- DIST-005 rules 18-22: local store paths of the shell
//
// No Nix binary cache is asked: the test says which store paths of the
// shell no substituter offers (substituted). The smallest of them stand for
// a store path the shell builds from source; the client really dumps and
// uploads it, or exports its real derivation, and the workers' fake stores
// import or build it.

namespace {

// Of names, those Nix reports, by NAR size, smallest first; with a
// derivation in this machine's store if withDrv (its name in drvs).
std::vector<std::string> bySize(const std::vector<std::string>& names, bool withDrv = false, std::map<std::string, std::string>* drvs = nullptr) {
    std::vector<std::string> argv = {"nix-store", "--query", "--size"};
    for (const auto& n : names) argv.push_back("/nix/store/" + n);
    auto sizes = jolt::ident::Output(argv);
    std::vector<std::pair<std::uint64_t, std::string>> order;
    if (sizes) {
        std::stringstream ss(*sizes);
        for (std::size_t k = 0; k < names.size(); ++k) {
            std::uint64_t s = 0;
            if (!(ss >> s)) break;
            order.emplace_back(s, names[k]);
        }
    }
    std::sort(order.begin(), order.end());
    std::vector<std::string> out;
    for (const auto& [s, n] : order) {
        if (withDrv) {
            auto d = jolt::ident::Output({"nix-store", "--query", "--deriver", "/nix/store/" + n});
            std::string drv = d ? d->substr(0, d->find('\n')) : "";
            if (!drv.ends_with(".drv") || !IsRegular(drv)) continue;
            if (drvs) (*drvs)[n] = drv.substr(11);
            out.push_back(n);
            break;  // the smallest is enough
        }
        out.push_back(n);
    }
    return out;
}

}  // namespace

TEST_F(ClusterTest, DIST005_S18_ACiBuildUploadsTheShellsLocalStorePathsForTheWorkers) {
    REQUIRE_NIX_SHELL();
    auto local = std::make_shared<std::string>();
    substituted = [local](const std::vector<std::string>& names) {
        if (local->empty()) *local = bySize(names).at(0);
        std::set<std::string> out(names.begin(), names.end());
        out.erase(*local);
        return out;
    };
    auto store = std::make_shared<jolt::testing::FakeNixStore>();
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = store});
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    workspace(true);
    verbosity = 1;
    auto r = run({"gen"}, true, Join(base, "remote-cache"));  // with the ci token
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    ASSERT_FALSE(local->empty());
    // Uploaded before the build was submitted...
    EXPECT_TRUE(contains(printed, "uploaded 1 local Nix store paths of the build's Nix environment to the shared cache")) << printed;
    auto held = cache->Store().GetNixPaths({*local});
    ASSERT_TRUE(std::holds_alternative<std::vector<jolt::cache::NixPathRecord>>(held));
    EXPECT_EQ(std::get<std::vector<jolt::cache::NixPathRecord>>(held).size(), 1u);
    // ... and the worker, which didn't hold it, imported it from the shared
    // cache, its NAR as nix-store --dump writes it, and ran the job.
    EXPECT_EQ(store->imported.count(*local), 1u) << workerLogs();
    EXPECT_EQ(store->imported[*local], jolt::ident::Output({"nix-store", "--dump", "/nix/store/" + *local}).value_or("?"));
    EXPECT_TRUE(std::find(store->realised.begin(), store->realised.end(), *local) == store->realised.end());
    EXPECT_TRUE(contains(worker("w1").log->str(), "imported 1 from the shared cache")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_S19_AChangedShellUploadsOnlyWhatChanged) {
    REQUIRE_NIX_SHELL();
    auto locals = std::make_shared<std::vector<std::string>>();
    auto count = std::make_shared<std::size_t>(1);  // how many of the smallest are local
    substituted = [locals, count](const std::vector<std::string>& names) {
        if (locals->empty()) {
            auto s = bySize(names);
            locals->assign(s.begin(), s.begin() + 2);
        }
        std::set<std::string> out(names.begin(), names.end());
        for (std::size_t k = 0; k < *count; ++k) out.erase((*locals)[k]);
        return out;
    };
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = std::make_shared<jolt::testing::FakeNixStore>()});
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    workspace(true);
    verbosity = 1;
    auto first = run({"gen"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed << workerLogs();
    EXPECT_TRUE(contains(printed, "uploaded 1 local Nix store paths")) << printed;
    // The shell changes: one more store path is local. Only it is uploaded.
    *count = 2;
    write("gen/in.txt", "b\n");
    auto second = run({"gen"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed << workerLogs();
    EXPECT_TRUE(contains(printed, "uploaded 1 local Nix store paths")) << printed;
    auto held = cache->Store().GetNixPaths(*locals);
    ASSERT_TRUE(std::holds_alternative<std::vector<jolt::cache::NixPathRecord>>(held));
    EXPECT_EQ(std::get<std::vector<jolt::cache::NixPathRecord>>(held).size(), 2u);
    // Unchanged again: nothing is uploaded.
    write("gen/in.txt", "c\n");
    auto third = run({"gen"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(third.exit_code, 0) << errors(third) << printed << workerLogs();
    EXPECT_FALSE(contains(printed, "uploaded")) << printed;
}

TEST_F(ClusterTest, DIST005_S20_ADevelopersBuildHasTheWorkerBuildALocalStorePathFromItsDerivation) {
    REQUIRE_NIX_SHELL();
    auto store = std::make_shared<jolt::testing::FakeNixStore>();
    auto local = std::make_shared<std::string>();
    auto drvs = std::make_shared<std::map<std::string, std::string>>();
    // The smallest store path of the shell whose derivation this machine's
    // store has, as for one the shell built from source; the worker's fake
    // store builds it from that derivation.
    substituted = [local, drvs, store](const std::vector<std::string>& names) {
        if (local->empty()) {
            auto s = bySize(names, true, drvs.get());
            if (!s.empty()) {
                *local = s.front();
                std::lock_guard g(store->mu);
                store->outputs[drvs->at(*local)] = {*local};
            }
        }
        std::set<std::string> out(names.begin(), names.end());
        out.erase(*local);
        return out;
    };
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = store});
    clientToken = cache->Token(Role::developer);
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    workspace(true);
    auto r = run({"gen"}, true, Join(base, "remote-cache"));
    if (local->empty()) GTEST_SKIP() << "no store path of the shell has its derivation in this machine's store";
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    const std::string drv = drvs->at(*local);
    // Not uploaded: a developer token can't write.
    auto held = cache->Store().GetNixPaths({*local});
    ASSERT_TRUE(std::holds_alternative<std::vector<jolt::cache::NixPathRecord>>(held));
    EXPECT_TRUE(std::get<std::vector<jolt::cache::NixPathRecord>>(held).empty());
    // The worker got its derivation, with the closure of derivations it
    // needs, and built it with nix-store --realise.
    EXPECT_EQ(store->built, std::vector<std::string>{drv}) << workerLogs();
    EXPECT_TRUE(store->derivations.contains(drv));
    EXPECT_EQ(store->derivations[drv], ReadFile("/nix/store/" + drv));
    EXPECT_TRUE(contains(worker("w1").log->str(), "built 1 from their derivations")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_S24_ADeveloperBuildSendsAnInputSourceThatNoCacheHas) {
    REQUIRE_NIX_SHELL();
    auto store = std::make_shared<jolt::testing::FakeNixStore>();
    auto local = std::make_shared<std::string>();
    auto src = std::make_shared<std::string>();
    auto drvs = std::make_shared<std::map<std::string, std::string>>();
    // As in S20, the smallest store path of the shell whose derivation this
    // machine's store has is local; of the input sources of its
    // derivations, the smallest is one no cache has, as src = ./tools would
    // be.
    substituted = [local, src, drvs, store](const std::vector<std::string>& names) {
        std::set<std::string> out(names.begin(), names.end());
        if (local->empty()) {
            auto s = bySize(names, true, drvs.get());
            if (!s.empty()) {
                *local = s.front();
                std::lock_guard g(store->mu);
                store->outputs[drvs->at(*local)] = {*local};
            }
        } else if (src->empty() && !names.empty()) {
            *src = bySize(names).at(0);
        }
        out.erase(*local);
        out.erase(*src);
        return out;
    };
    startWorker("w1", WorkerSetup{.has_nix = true, .nix_store = store});
    clientToken = cache->Token(Role::developer);
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    workspace(true);
    verbosity = 1;
    auto r = run({"gen"}, true, Join(base, "remote-cache"));
    if (local->empty() || src->empty()) GTEST_SKIP() << "no store path of the shell has its derivation, with input sources, in this machine's store";
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    // The client pushed its NAR to the object store and sent its record
    // with the build; the shared cache doesn't hold it.
    EXPECT_TRUE(contains(printed, "pushed 1 local input sources of the build's Nix environment's derivations to the object store")) << printed;
    auto held = cache->Store().GetNixPaths({*src});
    ASSERT_TRUE(std::holds_alternative<std::vector<jolt::cache::NixPathRecord>>(held));
    EXPECT_TRUE(std::get<std::vector<jolt::cache::NixPathRecord>>(held).empty());
    // The worker, whose store didn't hold it, imported it from that NAR,
    // built the local store path from its derivation and ran the job.
    EXPECT_EQ(store->imported.count(*src), 1u) << workerLogs();
    EXPECT_EQ(store->imported[*src], jolt::ident::Output({"nix-store", "--dump", "/nix/store/" + *src}).value_or("?"));
    EXPECT_EQ(store->built, std::vector<std::string>{drvs->at(*local)}) << workerLogs();
    EXPECT_TRUE(contains(worker("w1").log->str(), "built 1 from their derivations")) << workerLogs();
}

TEST_F(ClusterTest, DIST005_ADeploymentWithoutNixKeepsTodaysBehaviour) {
    REQUIRE_NIX_SHELL();
    // A jolt.workspace that names no Nix shell, though the client runs in
    // one: its build has no Nix environment, sh is identified by its
    // contents as DIST-001 says, and a worker without Nix runs the jobs.
    nixShell = false;
    startWorker("w1", WorkerSetup{.has_nix = false, .nix_store = nullptr});
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\nb\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
    compare({"gen"});
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
    EXPECT_FALSE(contains(worker("w1").log->str(), "Nix environment")) << workerLogs();
}

// DIST-006: app.push, whose task may have local = true, reads the artifact
// of app.image.
namespace {

const char* pushRules = R"(rule collect {
  use host.sh
  job {
    inputs  = deps.out.files
    outputs = ["pushed.txt"]
    run     = ["${host.sh}", "-c", "while read l; do echo \"$l\"; done < \"$0\" > ${out}/pushed.txt"] + deps.out.files
  }
  export out { files = outputs(".txt") }
}
)";

std::string pushRecipe(const std::string& local) {
    return "task app.image {\n  use rule.text.shout { src = \"in.txt\" }\n}\n\ntask app.push {\n" + local + "  requires = [app.image]\n  use rule.collect\n}\n";
}

// The fingerprints of a task instance's jobs.
std::vector<std::string> fingerprintsOf(const SessionResult& r, const std::string& instance) {
    for (const auto& i : r.instances) {
        if (i.name == instance) return i.fingerprints;
    }
    ADD_FAILURE() << "no task instance " << instance;
    return {};
}

// Whether the local cache in dir holds the artifact of a fingerprint.
bool cached(const std::string& dir, const std::string& fp) {
    return fp.size() > 2 && IsDir(Join(dir, "artifacts", fp.substr(0, 2), fp));
}

// The jobs that executed (their lookups missed), by name.
std::vector<std::string> executed(const SessionResult& r) {
    std::vector<std::string> out;
    for (const auto& j : r.jobs) {
        if (j.kind == "job") out.push_back(j.name);
    }
    return out;
}

}  // namespace

TEST_F(ClusterTest, DIST006_S01_ALocalTasksJobsRunOnTheClientInARemoteBuild) {
    write("build/rules/test.rules", std::string(plainRules) + "\n" + pushRules);
    write("app/in.txt", "a\n");
    write("app/jolt.build", pushRecipe("  local    = true\n"));
    startWorker("w1");
    workspace(true);
    auto r = run({"app.push"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app.push/out/pushed.txt")), "a!\n");
    auto image = fingerprintsOf(r, "app.image@linux-amd64-gcc");
    auto push = fingerprintsOf(r, "app.push@linux-amd64-gcc");
    ASSERT_EQ(image.size(), 1u);
    ASSERT_EQ(push.size(), 1u);
    EXPECT_EQ(executed(r).size(), 2u) << printed;
    // app.image's job ran on the worker, which keeps the artifact it
    // produced; app.push's job ran on the client and was never submitted.
    EXPECT_TRUE(cached(Join(base, "w1", "cache"), image[0])) << workerLogs();
    EXPECT_FALSE(cached(Join(base, "w1", "cache"), push[0])) << workerLogs();
    EXPECT_TRUE(cached(Join(base, "remote-cache"), push[0]));
}

TEST_F(ClusterTest, DIST006_S02_LocalDoesntChangeFingerprints) {
    write("build/rules/test.rules", std::string(plainRules) + "\n" + pushRules);
    write("app/in.txt", "a\n");
    startWorker("w1");
    workspace(true);
    // Without --remote, local changes nothing: the same jobs and
    // fingerprints.
    write("app/jolt.build", pushRecipe("  local    = true\n"));
    auto plain = run({"app.push"}, false, Join(base, "plain-cache"));
    ASSERT_EQ(plain.exit_code, 0) << errors(plain) << printed;
    RemoveAll(Join(ws, ".jolt"));
    write("app/jolt.build", pushRecipe(""));
    auto plainNotLocal = run({"app.push"}, false, Join(base, "plain-cache-2"));
    ASSERT_EQ(plainNotLocal.exit_code, 0) << errors(plainNotLocal) << printed;
    EXPECT_EQ(executed(plain), executed(plainNotLocal));
    EXPECT_EQ(fingerprintsOf(plain, "app.push@linux-amd64-gcc"), fingerprintsOf(plainNotLocal, "app.push@linux-amd64-gcc"));
    EXPECT_EQ(fingerprintsOf(plain, "app.image@linux-amd64-gcc"), fingerprintsOf(plainNotLocal, "app.image@linux-amd64-gcc"));
    RemoveAll(Join(ws, ".jolt"));

    // jolt build --remote app.push with local = true leaves both artifacts
    // in the shared cache.
    write("app/jolt.build", pushRecipe("  local    = true\n"));
    auto first = run({"app.push"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed << workerLogs();
    EXPECT_EQ(executed(first).size(), 2u) << printed;
    EXPECT_EQ(fingerprintsOf(first, "app.push@linux-amd64-gcc"), fingerprintsOf(plain, "app.push@linux-amd64-gcc"));
    RemoveAll(Join(ws, ".jolt"));

    // With local removed, every job of app.image, and of app.push, is found
    // in the shared cache: none executes.
    write("app/jolt.build", pushRecipe(""));
    auto image = run({"app.image"}, true, Join(base, "remote-cache-2"));
    ASSERT_EQ(image.exit_code, 0) << errors(image) << printed << workerLogs();
    EXPECT_TRUE(executed(image).empty()) << printed;
    auto push = run({"app.push"}, true, Join(base, "remote-cache-3"));
    ASSERT_EQ(push.exit_code, 0) << errors(push) << printed << workerLogs();
    EXPECT_TRUE(executed(push).empty()) << printed;
    EXPECT_EQ(fingerprintsOf(push, "app.push@linux-amd64-gcc"), fingerprintsOf(first, "app.push@linux-amd64-gcc"));
}

TEST_F(ClusterTest, DIST006_S03_ALocalValueThatIsntABoolIsAnEvaluationError) {
    write("build/rules/test.rules", std::string(plainRules) + "\n" + pushRules);
    write("app/in.txt", "a\n");
    write("app/jolt.build", pushRecipe("  local    = \"yes\"\n"));
    for (bool remote : {false, true}) {
        if (remote) startWorker("w1");
        workspace(remote);
        auto r = run({"app.push"}, remote, Join(base, "cache"));
        EXPECT_EQ(r.exit_code, 1) << printed;
        std::string err = errors(r);
        EXPECT_TRUE(contains(err, "app/jolt.build:6:")) << err;
        EXPECT_TRUE(contains(err, "\"local\"")) << err;
        EXPECT_TRUE(contains(err, "\"yes\"")) << err;
    }
}

namespace {

// report isn't local, requires app.push and reads its artifact.
std::string reportRecipe() {
    return pushRecipe("  local    = true\n") + "\ntask report {\n  requires = [app.push]\n  use rule.collect\n}\n";
}

}  // namespace

TEST_F(ClusterTest, DIST006_S04_AClusterJobThatReadsALocalJobsArtifactWaitsForItsUpload) {
    write("build/rules/test.rules", std::string(plainRules) + "\n" + pushRules);
    write("app/in.txt", "a\n");
    write("app/jolt.build", reportRecipe());
    startWorker("w1");
    workspace(true);
    auto r = run({"report"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/report/out/pushed.txt")), "a!\n");
    auto push = fingerprintsOf(r, "app.push@linux-amd64-gcc");
    auto report = fingerprintsOf(r, "report@linux-amd64-gcc");
    ASSERT_EQ(push.size(), 1u);
    ASSERT_EQ(report.size(), 1u);
    // app.push ran on the client; report on the worker, which staged
    // app.push's artifact from the shared cache.
    EXPECT_TRUE(cached(Join(base, "w1", "cache"), report[0])) << workerLogs();
    EXPECT_TRUE(cached(Join(base, "remote-cache"), push[0]));
}

TEST_F(ClusterTest, DIST006_S04_AFailedUploadFailsTheDependentNamingTheLocalJobTheArtifactAndTheReason) {
    write("build/rules/test.rules", std::string(plainRules) + "\n" + pushRules);
    write("app/in.txt", "a\n");
    write("app/jolt.build", reportRecipe());
    startWorker("w1");
    workspace(true);
    // A developer's token may build on the cluster but not write to the
    // shared cache: app.push's artifact can't be uploaded.
    clientToken = cache->Token(Role::developer);
    auto r = run({"report"}, true, Join(base, "remote-cache"));
    EXPECT_EQ(r.exit_code, 1) << printed;
    auto push = fingerprintsOf(r, "app.push@linux-amd64-gcc");
    ASSERT_EQ(push.size(), 1u) << errors(r);
    std::string err = errors(r);
    EXPECT_TRUE(contains(err, "report@linux-amd64-gcc")) << err;
    EXPECT_TRUE(contains(err, "of app.push@linux-amd64-gcc")) << err;
    EXPECT_TRUE(contains(err, push[0])) << err;
    EXPECT_TRUE(contains(err, "can't be uploaded to the shared cache")) << err;
    EXPECT_TRUE(contains(err, "may not write")) << err;
    // The local job itself succeeded.
    EXPECT_TRUE(cached(Join(base, "remote-cache"), push[0]));
}

TEST_F(ClusterTest, DIST006_S05_ALocalJobIsFingerprintedWithTheClientsOwnToolchain) {
    REQUIRE_NIX_SHELL();
    if (!Canonical(gcc).starts_with("/nix/store/")) GTEST_SKIP() << "gcc isn't a Nix toolchain here";
    // A client whose build has the Nix environment of the workspace's Nix
    // shell, so its gcc from the store is identified as a Nix toolchain
    // ("C"); w1 offers the same driver through links outside the store,
    // identified by content ("W"), which the scheduler chooses.
    std::string links = Join(base, "links");
    MkdirAll(links);
    Symlink(Canonical(gcc), Join(links, "gcc"));
    Symlink(Canonical(Join(Dir(gcc), "g++")), Join(links, "g++"));
    auto offered = jolt::dist::IdentifyToolchain(jolt::dist::ConfiguredToolchain{"gcc", Join(links, "gcc")}, Join(base, "id-cache"));
    ASSERT_TRUE(std::holds_alternative<jolt::dist::WorkerToolchain>(offered)) << std::get<std::string>(offered);
    auto spec = jolt::ident::DiscoverGnuToolchain("gcc", Join(Dir(gcc), "g++"));
    ASSERT_TRUE(std::holds_alternative<jolt::ident::ToolchainSpec>(spec));
    auto nix = jolt::ident::DiscoverNixToolchain(std::get<jolt::ident::ToolchainSpec>(spec));
    ASSERT_TRUE(std::holds_alternative<jolt::ident::NixToolchain>(nix));
    ASSERT_NE(std::get<jolt::dist::WorkerToolchain>(offered).identity,
              jolt::ident::NixToolchainIdentity(std::get<jolt::ident::ToolchainSpec>(spec), std::get<jolt::ident::NixToolchain>(nix)))
        << "w1 must offer a gcc of another identity than the client's";
    startWorker("w1", WorkerSetup{.has_nix = false, .nix_store = nullptr, .driver = Join(links, "gcc")});
    write("build/rules/.keep", "");
    write("tool/jolt.build", "task tool.sign {\n  use rule.cxx.library\n  local       = true\n  cxx.sources = [\"a.cpp\"]\n  cxx.headers = [\"a.h\"]\n}\n");
    write("tool/a.h", "#pragma once\nint a();\n");
    write("tool/a.cpp", "#include \"a.h\"\nint a() { return 42; }\n");

    // A local build: the client's own toolchain.
    workspace(false);
    auto plain = run({"tool.sign"}, false, Join(base, "plain-cache"));
    ASSERT_EQ(plain.exit_code, 0) << errors(plain) << printed;
    RemoveAll(Join(ws, ".jolt"));

    // With --remote, the compiles run on the client with the same
    // fingerprints: its own toolchain's identity, not w1's.
    workspace(true);
    auto r = run({"tool.sign"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    auto fps = fingerprintsOf(r, "tool.sign@linux-amd64-gcc");
    EXPECT_FALSE(fps.empty());
    EXPECT_EQ(fps, fingerprintsOf(plain, "tool.sign@linux-amd64-gcc"));
    for (const auto& fp : fps) EXPECT_FALSE(cached(Join(base, "w1", "cache"), fp)) << workerLogs();
    EXPECT_TRUE(contains(schedulerLog.str(), "toolchains gcc " + std::get<jolt::dist::WorkerToolchain>(offered).version)) << schedulerLog.str();
}

// ---------------------------------------------------------------- capabilities
// A remote build places a job with caps.kvm, caps.device.<name> or
// caps.secret.<name> on the worker that offers it (SANDBOX-005-S03,
// SANDBOX-006-S04, SANDBOX-007-S05).

namespace {

class CapsClusterTest : public ClusterTest {
protected:
    void SetUp() override {
        schedulerVerbose = true;
        ClusterTest::SetUp();
    }
    // The job ran on w1, and on no other worker.
    void ranOnW1(const std::string& job) {
        std::string log = schedulerLog.str();
        EXPECT_TRUE(contains(log, job + " succeeded on w1")) << log;
        EXPECT_FALSE(contains(log, "on w2")) << log;
    }
    static std::string helperJob(const std::string& output, const std::vector<std::string>& args) {
        std::string run = "[\"${host.jolttest}\", \"__jolt-test\"";
        for (const auto& a : args) run += ", \"" + a + "\"";
        return "  job {\n    outputs = [\"" + output + "\"]\n    run     = " + run + "]\n  }\n";
    }
};

}  // namespace

TEST_F(CapsClusterTest, SANDBOX005_S03_ARemoteBuildPlacesTheJobOnAWorkerWithKvm) {
    MkdirAll(Join(base, "w1"));
    WriteFile(Join(base, "w1", "kvm"), "");
    Chmod(Join(base, "w1", "kvm"), 0600);
    startWorker("w2");
    startWorker("w1", WorkerSetup{.has_nix = std::nullopt, .nix_store = nullptr, .kvm = Join(base, "w1", "kvm")});
    workspace(true);
    write("build/rules/vm.rules", "host jolttest\nrule vm.test {\n  use host.jolttest\n  use caps.kvm\n" +
                                      helperJob("boot.txt", {"write", "${out}/boot.txt", "booted"}) + "  export out { files = outputs(\"\") }\n}\n");
    write("img/jolt.build", "task img.test {\n  use rule.vm.test\n}\n");
    auto r = run({"img.test"}, true, Join(base, "client-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/img.test/out/boot.txt")), "booted\n");
    ranOnW1("img.test@linux-amd64-gcc job boot.txt");
}

// w2's binfmt_misc directory (the test's) has an enabled registration: it
// offers caps.emulation, and w1, which has none, doesn't.
TEST_F(CapsClusterTest, SANDBOX010_S08_ARemoteBuildPlacesTheJobOnAWorkerThatOffersEmulation) {
    const std::string binfmt = Join(base, "w2", "binfmt_misc");
    MkdirAll(binfmt);
    WriteFile(Join(base, "w2", "qemu-fake"), "", 0755);
    WriteFile(Join(binfmt, "status"), "enabled\n");
    WriteFile(Join(binfmt, "qemu-fake"), "enabled\ninterpreter " + Join(base, "w2", "qemu-fake") + "\nflags: \noffset 0\nmagic 4a4f4c5446414b45\n");
    startWorker("w1");
    startWorker("w2", WorkerSetup{.has_nix = std::nullopt, .nix_store = nullptr, .binfmt_dir = binfmt});
    workspace(true);
    write("build/rules/arm.rules", "host jolttest\nrule arm.test {\n  use host.jolttest\n  use caps.emulation\n" +
                                       helperJob("ran.txt", {"write", "${out}/ran.txt", "emulated"}) + "  export out { files = outputs(\"\") }\n}\n");
    write("armtest/jolt.build", "task armtest {\n  use rule.arm.test\n}\n");
    auto r = run({"armtest"}, true, Join(base, "client-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/armtest/out/ran.txt")), "emulated\n");
    std::string log = schedulerLog.str();
    EXPECT_TRUE(contains(log, "armtest@linux-amd64-gcc job ran.txt succeeded on w2")) << log;
    EXPECT_FALSE(contains(log, "on w1")) << log;
}

TEST_F(CapsClusterTest, SANDBOX006_S04_ARemoteBuildPlacesTheJobOnTheWorkerThatHasTheDevice) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: devices (docs/windows-port.md)";
#else
    MkdirAll(Join(base, "w1"));
    ASSERT_FALSE(gopp::syscall::Mkfifo(Join(base, "w1", "ttyUSB0"), 0600));
    startWorker("w2");
    startWorker("w1", WorkerSetup{.has_nix = std::nullopt, .nix_store = nullptr, .conf = "  devices {\n    board1 = \"" + Join(base, "w1", "ttyUSB0") + "\"\n  }\n"});
    workspace(true);
    write("build/rules/hil.rules", "host jolttest\nrule hil.flash {\n  use host.jolttest\n  use caps.device.board1\n" +
                                       helperJob("flash.txt", {"open", Join(base, "w1", "ttyUSB0"), "${out}/flash.txt"}) +
                                       "  export out { files = outputs(\"\") }\n}\n");
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\n");
    auto r = run({"fw.test"}, true, Join(base, "client-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    // It opened w1's device (a FIFO, opened without waiting for a reader).
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/fw.test/out/flash.txt")), "opened\n");
    ranOnW1("fw.test@linux-amd64-gcc job flash.txt");
#endif
}

TEST_F(CapsClusterTest, SANDBOX007_S05_ARemoteBuildPlacesTheJobOnAWorkerThatHasTheSecret) {
    startWorker("w2");
    startWorker("w1", WorkerSetup{.has_nix = std::nullopt, .nix_store = nullptr, .secrets = {{"JOLT_SECRET_SIGNING_KEY", "s3cr3t-key"}}});
    workspace(true);
    write("build/rules/sign.rules", "host jolttest\nrule sign.binary {\n  use host.jolttest\n  use caps.secret.signing_key\n" +
                                        helperJob("env.txt", {"env", "${out}/env.txt"}) + "  export out { files = outputs(\"\") }\n}\n");
    write("app/jolt.build", "task app.signed {\n  use rule.sign.binary\n}\n");
    // The client has no such secret: the job runs on a worker.
    auto env = jolt::testing::EnvironmentWithPath(Join(base, "none"));
    std::erase_if(env, [](const auto& kv) { return kv.first.starts_with("JOLT_SECRET_"); });
    clientEnv = env;
    auto r = run({"app.signed"}, true, Join(base, "client-cache"));
    std::string log = schedulerLog.str();
    EXPECT_TRUE(contains(log, "app.signed@linux-amd64-gcc job env.txt") && contains(log, "on w1")) << log << errors(r) << printed << workerLogs();
    EXPECT_FALSE(contains(log, "on w2")) << log;
    // The job's output reached the client with the value redacted; the value
    // never reached the scheduler or the client, nor the shared cache.
    EXPECT_NE(printed.find("JOLT_SECRET_SIGNING_KEY=****"), std::string::npos) << printed << workerLogs();
    EXPECT_FALSE(contains(printed + errors(r) + log, "s3cr3t-key"));
    for (const std::string& dir : {Join(base, "server"), Join(base, "client-cache")}) {
        for (const auto& rel : WalkTree(dir)) {
            std::string p = Join(dir, rel);
            if (IsRegular(p)) {
                EXPECT_FALSE(contains(readFile(p), "s3cr3t-key")) << p;
            }
        }
    }
}

// A worker whose secret is removed from its secrets directory while it runs
// a job registers again with the capability kvm only: the job keeps running
// and succeeds, and a job that needs caps.secret.deploy is no longer placed
// on it (DIST-002 rule 13, DIST-002-S14).
TEST_F(CapsClusterTest, DIST002_S14_AWorkerWhoseCapabilitiesChangeRegistersAgain) {
    std::string dir = Join(base, "w1");
    MkdirAll(Join(dir, "secrets"));
    Chmod(Join(dir, "secrets"), 0700);
    WriteFile(Join(dir, "secrets", "deploy"), "deploy-value");
    Chmod(Join(dir, "secrets", "deploy"), 0600);
    WriteFile(Join(dir, "kvm"), "");
    Chmod(Join(dir, "kvm"), 0600);
    startWorker("w1", WorkerSetup{.has_nix = std::nullopt,
                                  .nix_store = nullptr,
                                  .conf = "  secrets_dir = \"" + Join(dir, "secrets") + "\"\n",
                                  .kvm = Join(dir, "kvm")});
    ASSERT_TRUE(contains(schedulerLog.str(), "capabilities kvm, secret.deploy")) << schedulerLog.str();
    workspace(true);
    // The first job takes 5 s, long enough for the change to be noticed
    // while it runs (heartbeats every second).
    auto rule = [](const std::string& name, const std::string& output) {
        return "rule " + name + " {\n  use host.jolttest\n  use caps.secret.deploy\n" + helperJob(output, {"write", "--sleep", "5", "${out}/" + output, "done"}) +
               "  export out { files = outputs(\"\") }\n}\n";
    };
    write("build/rules/deploy.rules", "host jolttest\n" + rule("deploy.run", "deployed.txt") + rule("deploy.again", "again.txt"));
    write("app/jolt.build", "task app.deploy {\n  use rule.deploy.run\n}\ntask app.again {\n  use rule.deploy.again\n}\n");
    // The client has no such secret: the jobs run on a worker.
    auto env = jolt::testing::EnvironmentWithPath(Join(base, "none"));
    std::erase_if(env, [](const auto& kv) { return kv.first.starts_with("JOLT_SECRET_"); });
    clientEnv = env;
    // The first job runs on w1; meanwhile, its secret is removed.
    auto result = std::make_shared<SessionResult>();
    auto done = make_chan<bool>(1);
    gopp::go([this, result, done] {
        *result = run({"app.deploy"}, true, Join(base, "client-cache"));
        done.send(true);
    });
    ASSERT_TRUE(eventually([&] { return contains(schedulerLog.str(), "job deployed.txt running on w1"); })) << schedulerLog.str() << workerLogs();
    Remove(Join(dir, "secrets", "deploy"));
    // It registers again with kvm only.
    bool registered = eventually([&] { return contains(schedulerLog.str(), "worker w1 re-registered"); });
    std::string log = schedulerLog.str();
    std::size_t again = log.find("worker w1 re-registered");
    EXPECT_TRUE(registered) << log << workerLogs();
    if (registered) {
        std::string line = log.substr(again, log.find('\n', again) - again);
        EXPECT_TRUE(line.ends_with("capabilities kvm")) << line;
    }
    EXPECT_TRUE(contains(worker("w1").log->str(), "the capabilities of worker w1 changed to kvm: registering again")) << workerLogs();
    // The job it was running keeps running, and succeeds.
    done.recv();
    ASSERT_EQ(result->exit_code, 0) << errors(*result) << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app.deploy/out/deployed.txt")), "done\n");
    log = schedulerLog.str();
    std::size_t succeeded = log.find("job deployed.txt succeeded on w1");
    ASSERT_NE(succeeded, std::string::npos) << log;
    EXPECT_LT(again, succeeded) << log;
    EXPECT_FALSE(contains(log, "ready again")) << log;
    // A job that needs caps.secret.deploy is no longer placed on it.
    auto r = run({"app.again"}, true, Join(base, "client-cache"));
    EXPECT_NE(r.exit_code, 0);
    EXPECT_TRUE(contains(errors(r), "no registered worker offers caps.secret.deploy")) << errors(r) << printed;
    EXPECT_FALSE(contains(schedulerLog.str(), "job again.txt staging on w1")) << schedulerLog.str();
    EXPECT_FALSE(contains(printed + errors(r) + schedulerLog.str(), "deploy-value"));
}

// In a remote build, an http.put job runs on the worker that offers its
// secret, not on the client, which hasn't it; the worker sends the request
// with its own value, publishes nothing, and the client's line names the
// URL and the status; it runs again in the next build (PUBLISH-001 rules 2,
// 4 and 8, SANDBOX-007 rule 5).
TEST_F(CapsClusterTest, PUBLISH001_Rule8_AnUploadRunsOnAWorkerThatOffersItsSecret) {
    struct Put {
        std::string path, authorization, body;
    };
    auto mu = std::make_shared<gopp::sync::Mutex>();
    auto puts = std::make_shared<std::vector<Put>>();
    server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([mu, puts](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        auto [b, err] = gopp::io::ReadAll(*r.Body);
        {
            std::lock_guard g(*mu);
            if (r.Method.str() == "PUT") puts->push_back(Put{r.URL.Path.str(), r.Header.Get("Authorization").str(), std::string(gopp::asStringView(b))});
        }
        w.WriteHeader(201);
    }));
    startWorker("w2");
    startWorker("w1", WorkerSetup{.has_nix = std::nullopt, .nix_store = nullptr, .secrets = {{"JOLT_SECRET_FILES_TOKEN", "s3cr3t-files"}}});
    workspace(true);
    write("build/rules/pkg.rules", "host jolttest\nrule pkg {\n  use host.jolttest\n" + helperJob("app-1.0.zip", {"write", "${out}/app-1.0.zip", "zip bytes"}) +
                                       "  export dist { files = outputs(\"\") }\n}\n");
    write("app/jolt.build", "task app.pkg {\n  use rule.pkg\n}\n");
    const std::string dir = server->URL.str() + "/app/1.0/";
    write("release/jolt.build", "task release.upload {\n  requires = [app.pkg]\n  use rule.http.put {\n    files  = app.pkg.dist.files\n    url    = \"" + dir +
                                    "\"\n    secret = \"files_token\"\n  }\n}\n");
    // The client has no such secret: the job runs on w1.
    auto env = jolt::testing::EnvironmentWithPath(Join(base, "none"));
    std::erase_if(env, [](const auto& kv) { return kv.first.starts_with("JOLT_SECRET_"); });
    clientEnv = env;
    auto r = run({"release.upload"}, true, Join(base, "client-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    std::string log = schedulerLog.str();
    EXPECT_TRUE(contains(log, "release.upload@linux-amd64-gcc http.put app-1.0.zip succeeded on w1")) << log;
    EXPECT_FALSE(contains(log, "http.put app-1.0.zip succeeded on w2")) << log;
    {
        std::lock_guard g(*mu);
        ASSERT_EQ(puts->size(), 1u);
        EXPECT_EQ((*puts)[0].path, "/app/1.0/app-1.0.zip");
        EXPECT_EQ((*puts)[0].authorization, "Bearer s3cr3t-files");
        EXPECT_EQ((*puts)[0].body, "zip bytes\n");
    }
    // The client's line names the URL and the status, once: from the
    // worker's AttemptResult.detail, relayed in JobFinished.detail; the
    // job's output, which the client prints too, holds no line of the
    // worker's.
    const std::string line = "succeeded release.upload@linux-amd64-gcc http.put app-1.0.zip " + dir + "app-1.0.zip 201 (";
    EXPECT_TRUE(contains(printed, line)) << printed;
    EXPECT_EQ(printed.find("http.put app-1.0.zip " + dir), printed.rfind("http.put app-1.0.zip " + dir)) << printed;
    // It runs again in the next build, on w1.
    auto again = run({"release.upload"}, true, Join(base, "client-cache"));
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed << workerLogs();
    {
        std::lock_guard g(*mu);
        EXPECT_EQ(puts->size(), 2u);
    }
    // The value never reached the scheduler or the client, nor the shared cache.
    EXPECT_FALSE(contains(printed + errors(r) + schedulerLog.str(), "s3cr3t-files"));
    for (const std::string& d : {Join(base, "server"), Join(base, "client-cache")}) {
        for (const auto& rel : WalkTree(d)) {
            std::string p = Join(d, rel);
            if (IsRegular(p)) {
                EXPECT_FALSE(contains(readFile(p), "s3cr3t-files")) << p;
            }
        }
    }
}

// DSL-026's Background: jolt.workspace names only a shared cache that isn't
// the cluster's, and no ca and no scheduler; the user's client.conf names
// the cluster's scheduler and shared cache and, relative to its directory,
// the CA that signed their certificates.
TEST_F(ClusterTest, DSL026_S01_ClientConfsSettingsReplaceTheWorkspaces) {
    write("build/rules/test.rules", plainRules);
    write("gen/in.txt", "a\nb\n");
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"build/rules\"\n"
                            "  cache { url = \"https://cache.example:9190\" }\n}\n"
                            "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    std::string conf = Join(base, "xdg", "jolt", "client.conf");
    MkdirAll(Join(Dir(conf), "certs"));
    WriteFile(Join(Dir(conf), "certs", "jolt-test-ca.pem"), jolt::testing::certs::Ca1);
    WriteFile(conf, std::format("ca = \"certs/jolt-test-ca.pem\"\ncache     {{ url = \"{}\" }}\nscheduler {{ url = \"https://{}\" }}\n",
                                cache->Url(), schedulerAddr));
    clientConfig = conf;
    startWorker("w1");
    auto r = run({"gen"}, true, Join(base, "remote-cache"));
    // It reached the scheduler and the shared cache of client.conf, whose
    // certificates verify only with client.conf's CA: the jobs ran on the
    // worker and their artifacts are in the shared cache.
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
    auto fps = fingerprintsOf(r, "gen@linux-amd64-gcc");
    ASSERT_EQ(fps.size(), 2u);
    for (const auto& fp : fps) EXPECT_TRUE(cached(Join(base, "w1", "cache"), fp)) << fp << workerLogs();
    EXPECT_FALSE(contains(printed, "warning")) << printed;
    EXPECT_FALSE(contains(printed + errors(r), "cache.example")) << printed;
}

// ---------------------------------------------------------------- images
// A job of a configuration with a root runs on a worker inside the image,
// which the worker fetches from the shared cache and unpacks; the scheduler
// places it by its execution platform only, and its fingerprint is the
// local build's (SANDBOX-008 rule 6).
TEST_F(ClusterTest, SANDBOX008_ARemoteJobRunsInsideTheImageOnAWorker) {
    if (OnMacOS) GTEST_SKIP() << "an image's root file system is Linux's (SANDBOX-008)";
    // The image's program, built first, outside any image.
    workspace(false);
    // Its configuration names a toolchain no worker offers.
    write("build/rules/toolchains.rules", "toolchain gcc13 : gcc { version = \"13\" }\n");
    write("fake/jolt.build", "task fake {\n  use rule.cxx.executable\n  cxx.sources = [\"fake.c\"]\n  cxx.ldflags = [\"-static\"]\n}\n");
    write("fake/fake.c", jolt::testing::ImageProgramSource);
    auto built = run({"fake"}, false, Join(base, "fake-cache"));
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    MkdirAll(Join(ws, "image"));
    ASSERT_TRUE(CopyFile(Join(ws, ".jolt/out/linux-amd64-gcc/fake/bin/fake"), Join(ws, "image/fake")));
    RemoveAll(Join(ws, "fake"));
    // Built on the worker too, without a platform: the worker fetches the
    // image from the shared cache.
    write("image/jolt.build", "task py.env {\n  use rule.oci.build\n}\n");
    write("image/Dockerfile", "FROM scratch\nCOPY --chmod=755 fake /usr/bin/python3\nENV PATH=/usr/bin IMAGE_VAR=one\n");
    write("build/rules/py.rules", R"(host python3

rule py.test {
  use host.python3
  job {
    outputs = ["report.txt"]
    run     = ["${host.python3}", "-m", "pytest", "/usr/bin/python3", "${out}/report.txt", "/nonexistent"]
  }
  export report { files = outputs(".txt") }
}
)");
    write("tests/jolt.build", "task test {\n  use config.py-env\n  use rule.py.test\n}\n");
    extraConfigs = "config py-env {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc13\"\n  root      = task py.env\n}\n";
    workspace(false);
    auto local = run({"test"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    const std::string report = readFile(Join(ws, ".jolt/out/py-env/test/report/report.txt"));
    const auto localFps = fingerprintsOf(local, "test@py-env");

    startWorker("w1");
    workspace(true);
    auto r = run({"test"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    // It ran on the worker, in the image: the image's python3, with the
    // image's environment, and the same fingerprint as locally.
    const std::string remote = readFile(Join(ws, ".jolt/out/py-env/test/report/report.txt"));
    EXPECT_NE(remote.find("run: /usr/bin/python3 -m pytest /usr/bin/python3"), std::string::npos) << remote;
    EXPECT_NE(remote.find("root: read-only\n"), std::string::npos) << remote;
    EXPECT_NE(remote.find("IMAGE_VAR: one\n"), std::string::npos) << remote;
    EXPECT_EQ(remote, report);
    EXPECT_EQ(fingerprintsOf(r, "test@py-env"), localFps);
    auto fps = fingerprintsOf(r, "test@py-env");
    ASSERT_EQ(fps.size(), 1u);
    EXPECT_TRUE(cached(Join(base, "w1", "cache"), fps[0])) << workerLogs();
    // The worker unpacked the image into its own local cache.
    EXPECT_EQ(ReadDirNames(Join(base, "w1", "cache", "roots")).size(), 1u) << workerLogs();
}

// A toolchain definition that names other drivers than its kind's
// (DSL-023): the client finds them inside the image and sends their paths
// with the job (JobDescription.root_toolchain), so that the worker runs the
// same drivers inside the image and computes the local build's fingerprints
// (SANDBOX-008 rules 3 and 6).
TEST_F(ClusterTest, SANDBOX008_S11_AWorkerUsesTheDriversTheClientFoundInsideTheImage) {
    if (OnMacOS) GTEST_SKIP() << "an image's root file system is Linux's (SANDBOX-008)";
    workspace(false);
    write("build/rules/toolchains.rules", "toolchain gcc13 : gcc {\n  version = \"13\"\n  cc      = \"/opt/gcc13/bin/gcc\"\n"
                                          "  cxx     = \"/opt/gcc13/bin/g++\"\n}\n");
    write("fake/jolt.build", "task fake {\n  use rule.cxx.executable\n  cxx.sources = [\"fake.c\"]\n  cxx.ldflags = [\"-static\"]\n}\n");
    write("fake/fake.c", jolt::testing::ImageProgramSource);
    auto built = run({"fake"}, false, Join(base, "fake-cache"));
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    MkdirAll(Join(ws, "image"));
    ASSERT_TRUE(CopyFile(Join(ws, ".jolt/out/linux-amd64-gcc/fake/bin/fake"), Join(ws, "image/fake")));
    RemoveAll(Join(ws, "fake"));
    // The drivers aren't on the image's PATH, where the kind's g++ would be.
    write("image/jolt.build", "task py.env {\n  use rule.oci.build\n}\n");
    write("image/Dockerfile", "FROM scratch\nCOPY --chmod=755 fake /opt/gcc13/bin/gcc\nCOPY --chmod=755 fake /opt/gcc13/bin/g++\n"
                              "COPY --chmod=755 fake /usr/bin/ar\nENV PATH=/usr/bin\n");
    write("ext/jolt.build", "task ext {\n  use rule.cxx.executable\n  cxx.sources = [\"ext.c\"]\n}\n");
    write("ext/ext.c", "int main(void) { return 0; }\n");
    extraConfigs = "config py-env {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc13\"\n  root      = task py.env\n}\n";
    workspace(false);
    auto local = run({"ext@py-env"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    const std::string program = readFile(Join(ws, ".jolt/out/py-env/ext/bin/ext"));
    EXPECT_TRUE(program.starts_with("built by /opt/gcc13/bin/gcc 13.2.0 from ")) << program;
    const auto localFps = fingerprintsOf(local, "ext@py-env");
    ASSERT_FALSE(localFps.empty());
    RemoveAll(Join(ws, ".jolt"));

    startWorker("w1");
    workspace(true);
    auto r = run({"ext@py-env"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    // Compiled and linked on the worker by the definition's drivers in the
    // image, with the local build's fingerprints.
    EXPECT_EQ(fingerprintsOf(r, "ext@py-env"), localFps);
    for (const auto& fp : localFps) EXPECT_TRUE(cached(Join(base, "w1", "cache"), fp)) << fp << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/py-env/ext/bin/ext")), program);
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

// A go job of a configuration with a root runs on a worker with the image's
// go, which the worker finds on the image's PATH as the client does, with
// the local build's fingerprints; the worker has no go toolchain of its
// own to offer (SANDBOX-008 rules 3 and 6, GO-001).
TEST_F(ClusterTest, SANDBOX008_AGoJobRunsWithTheImagesGoOnAWorker) {
    if (OnMacOS) GTEST_SKIP() << "an image's root file system is Linux's (SANDBOX-008)";
    workspace(false);
    write("build/rules/toolchains.rules", "toolchain go122 : go { version = \"1.22\" }\n");
    write("fake/jolt.build", "task fake {\n  use rule.cxx.executable\n  cxx.sources = [\"fake.c\"]\n  cxx.ldflags = [\"-static\"]\n}\n");
    write("fake/fake.c", jolt::testing::ImageProgramSource);
    auto built = run({"fake"}, false, Join(base, "fake-cache"));
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    MkdirAll(Join(ws, "image"));
    ASSERT_TRUE(CopyFile(Join(ws, ".jolt/out/linux-amd64-gcc/fake/bin/fake"), Join(ws, "image/fake")));
    RemoveAll(Join(ws, "fake"));
    write("image/jolt.build", "task go.env {\n  use rule.oci.build\n}\n");
    write("image/Dockerfile", "FROM scratch\nCOPY --chmod=755 fake /usr/bin/go\nENV PATH=/usr/bin\n");
    write("svc/jolt.build", "task svc {\n  use rule.go.executable\n}\n");
    write("svc/go.mod", "module example.com/svc\n\ngo 1.22\n");
    write("svc/go.sum", "");
    write("svc/main.go", "package main\n\nfunc main() {}\n");
    extraConfigs = "config img-go {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"go122\"]\n  root      = task go.env\n}\n";
    workspace(false);
    auto local = run({"svc@img-go"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    const std::string program = readFile(Join(ws, ".jolt/out/img-go/svc/bin/svc"));
    EXPECT_EQ(program, "built by /usr/bin/go 1.22.5 for linux/amd64\n");
    const auto localFps = fingerprintsOf(local, "svc@img-go");
    ASSERT_FALSE(localFps.empty());
    RemoveAll(Join(ws, ".jolt"));

    startWorker("w1");
    workspace(true);
    auto r = run({"svc@img-go"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(fingerprintsOf(r, "svc@img-go"), localFps);
    // Its go.build job ran on the worker, which keeps its artifact.
    EXPECT_TRUE(std::any_of(localFps.begin(), localFps.end(), [&](const std::string& fp) { return cached(Join(base, "w1", "cache"), fp); }))
        << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/img-go/svc/bin/svc")), program);
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

// A rust job of a configuration with a root runs on a worker with the
// image's rustc and cargo, and links with the image's C/C++ toolchain that
// the client found there, with the local build's fingerprints (SANDBOX-008
// rules 3 and 6, RUST-001).
TEST_F(ClusterTest, SANDBOX008_ARustJobRunsWithTheImagesRustOnAWorker) {
    if (OnMacOS) GTEST_SKIP() << "an image's root file system is Linux's (SANDBOX-008)";
    workspace(false);
    write("build/rules/toolchains.rules", "toolchain gcc13 : gcc { version = \"13\" }\n");
    write("fake/jolt.build", "task fake {\n  use rule.cxx.executable\n  cxx.sources = [\"fake.c\"]\n  cxx.ldflags = [\"-static\"]\n}\n");
    write("fake/fake.c", jolt::testing::ImageProgramSource);
    auto built = run({"fake"}, false, Join(base, "fake-cache"));
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    MkdirAll(Join(ws, "image"));
    ASSERT_TRUE(CopyFile(Join(ws, ".jolt/out/linux-amd64-gcc/fake/bin/fake"), Join(ws, "image/fake")));
    RemoveAll(Join(ws, "fake"));
    write("image/jolt.build", "task rust.env {\n  use rule.oci.build\n}\n");
    write("image/marker", "\n");
    write("image/Dockerfile", "FROM scratch\nCOPY --chmod=755 fake /usr/bin/gcc\nCOPY --chmod=755 fake /usr/bin/g++\nCOPY --chmod=755 fake /usr/bin/ar\n"
                              "COPY --chmod=755 fake /usr/bin/rustc\nCOPY --chmod=755 fake /usr/bin/cargo\n"
                              "COPY marker /usr/lib/rustlib/x86_64-unknown-linux-gnu/lib/marker\nENV PATH=/usr/bin\n");
    write("tool/jolt.build", "task tool {\n  use rule.rust.executable\n}\n");
    write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write("tool/Cargo.lock", "version = 4\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
    write("tool/src/main.rs", "fn main() {}\n");
    extraConfigs = "config img-rust {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc13\", \"rust\"]\n  root      = task rust.env\n}\n";
    workspace(false);
    auto local = run({"tool@img-rust"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    const std::string program = readFile(Join(ws, ".jolt/out/img-rust/tool/bin/tool"));
    EXPECT_EQ(program, "built by /usr/bin/cargo 1.80.0 with /usr/bin/rustc, linked by /usr/bin/gcc\n");
    const auto localFps = fingerprintsOf(local, "tool@img-rust");
    ASSERT_FALSE(localFps.empty());
    RemoveAll(Join(ws, ".jolt"));

    startWorker("w1");
    workspace(true);
    auto r = run({"tool@img-rust"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(fingerprintsOf(r, "tool@img-rust"), localFps);
    EXPECT_TRUE(std::any_of(localFps.begin(), localFps.end(), [&](const std::string& fp) { return cached(Join(base, "w1", "cache"), fp); }))
        << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/img-rust/tool/bin/tool")), program);
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

namespace {

// The fingerprints of the jobs of these kinds, of every task instance.
std::vector<std::string> fingerprintsOfKinds(const SessionResult& r, const std::set<std::string>& kinds) {
    std::vector<std::string> out;
    for (const auto& i : r.instances) {
        for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
            if (kinds.contains(i.jobs[k].kind)) out.push_back(i.fingerprints[k]);
        }
    }
    return out;
}

}  // namespace

// The go.test job of rule.go.test, and with parallel = true its go.list job
// and the go.test jobs that creates, run on a worker with the image's go,
// which lists and tests the packages there, with the local build's
// fingerprints and reports (SANDBOX-008 rules 3 and 6, GO-002, ADR-0004).
TEST_F(ClusterTest, SANDBOX008_GoTestAndListJobsRunWithTheImagesGoOnAWorker) {
    if (OnMacOS) GTEST_SKIP() << "an image's root file system is Linux's (SANDBOX-008)";
    write("build/rules/toolchains.rules", "toolchain go122 : go { version = \"1.22\" }\n");
    imageProgram();
    if (HasFatalFailure()) return;
    write("image/jolt.build", "task go.env {\n  use rule.oci.build\n}\n");
    write("image/Dockerfile", "FROM scratch\nCOPY --chmod=755 fake /usr/bin/go\nENV PATH=/usr/bin\n");
    write("svc/jolt.build", "task svc.test {\n  param parallel: bool = false\n  use rule.go.test { parallel = parallel }\n}\n");
    write("svc/go.mod", "module example.com/svc\n\ngo 1.22\n");
    write("svc/go.sum", "");
    write("svc/parse/parse.go", "package parse\n\nfunc Escape(s string) string { return s }\n");
    write("svc/parse/parse_test.go", "package parse\n\nimport \"testing\"\n\nfunc TestEscape(t *testing.T) {}\n");
    write("svc/store/store.go", "package store\n\nfunc Put(k string) string { return k }\n");
    write("svc/store/store_test.go", "package store\n\nimport \"testing\"\n\nfunc TestPut(t *testing.T) {}\n");
    extraConfigs = "config img-go {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"go122\"]\n  root      = task go.env\n}\n";
    auto r = compare({"svc.test@img-go", "svc.test:parallel=true@img-go"});
    if (HasFailure() || IsSkipped()) return;
    // The go.test and go.list jobs ran on the worker, which keeps their
    // artifacts.
    const auto fps = fingerprintsOfKinds(r, {"go.test", "go.list"});
    EXPECT_EQ(fps.size(), 4u);  // go.test ./..., go.list ./... and a go.test per package
    for (const auto& fp : fps) EXPECT_TRUE(cached(Join(base, "w1", "cache"), fp)) << fp << workerLogs();
    for (const char* instance : {"svc.test", "svc.test+parallel=true"}) {
        const std::string xml = readFile(Join(ws, ".jolt/out/img-go", instance, "report/svc.test.xml"));
        for (const char* s : {"TestEscape", "TestPut", "/usr/bin/go for linux/amd64, CGO_ENABLED=0"}) EXPECT_TRUE(contains(xml, s)) << instance << ": " << s << "\n" << xml;
    }
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

// A go.build job with cgo runs on a worker with the image's go, and with
// CC and CXX the drivers that the client found in the image and sent with
// the job (JobDescription.root_toolchain), with the local build's
// fingerprint (SANDBOX-008 rules 3 and 6, GO-001 rule 4).
TEST_F(ClusterTest, SANDBOX008_ACgoJobRunsWithTheImagesGoAndCToolchainOnAWorker) {
    if (OnMacOS) GTEST_SKIP() << "an image's root file system is Linux's (SANDBOX-008)";
    write("build/rules/toolchains.rules", "toolchain gcc13 : gcc { version = \"13\" }\ntoolchain go122 : go { version = \"1.22\" }\n");
    imageProgram();
    if (HasFatalFailure()) return;
    write("image/jolt.build", "task cgo.env {\n  use rule.oci.build\n}\n");
    write("image/Dockerfile", "FROM scratch\nCOPY --chmod=755 fake /usr/bin/go\nCOPY --chmod=755 fake /usr/bin/gcc\nCOPY --chmod=755 fake /usr/bin/g++\n"
                              "COPY --chmod=755 fake /usr/bin/ar\nENV PATH=/usr/bin\n");
    write("svc/jolt.build", "task svc {\n  use rule.go.executable\n  go.cgo = true\n}\n");
    write("svc/go.mod", "module example.com/svc\n\ngo 1.22\n");
    write("svc/go.sum", "");
    write("svc/main.go", "package main\n\n// int answer(void) { return 42; }\nimport \"C\"\n\nfunc main() { println(C.answer()) }\n");
    extraConfigs = "config img-cgo {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc13\", \"go122\"]\n  root      = task cgo.env\n}\n";
    auto r = compare({"svc@img-cgo"});
    if (HasFailure() || IsSkipped()) return;
    const auto fps = fingerprintsOfKinds(r, {"go.build"});
    ASSERT_EQ(fps.size(), 1u);
    EXPECT_TRUE(cached(Join(base, "w1", "cache"), fps[0])) << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/img-cgo/svc/bin/svc")), "built by /usr/bin/go 1.22.5 for linux/amd64 with cgo, CC=/usr/bin/gcc 13.2.0, CXX=/usr/bin/g++\n");
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

// The rust.test job of rule.rust.test, and with parallel = true its
// rust.list job and the rust.test jobs that creates, run on a worker with
// the image's cargo and rustc and the C/C++ toolchain the client found in
// the image, with the local build's fingerprints and reports (SANDBOX-008
// rules 3 and 6, RUST-002, ADR-0004).
TEST_F(ClusterTest, SANDBOX008_RustTestAndListJobsRunWithTheImagesRustOnAWorker) {
    if (OnMacOS) GTEST_SKIP() << "an image's root file system is Linux's (SANDBOX-008)";
    write("build/rules/toolchains.rules", "toolchain gcc13 : gcc { version = \"13\" }\n");
    imageProgram();
    if (HasFatalFailure()) return;
    write("image/jolt.build", "task rust.env {\n  use rule.oci.build\n}\n");
    write("image/marker", "\n");
    write("image/Dockerfile", "FROM scratch\nCOPY --chmod=755 fake /usr/bin/gcc\nCOPY --chmod=755 fake /usr/bin/g++\nCOPY --chmod=755 fake /usr/bin/ar\n"
                              "COPY --chmod=755 fake /usr/bin/rustc\nCOPY --chmod=755 fake /usr/bin/cargo\n"
                              "COPY marker /usr/lib/rustlib/x86_64-unknown-linux-gnu/lib/marker\nENV PATH=/usr/bin\n");
    write("tool/jolt.build", "task tool.test {\n  param parallel: bool = false\n  use rule.rust.test { parallel = parallel }\n}\n");
    write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write("tool/Cargo.lock", "version = 4\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
    write("tool/src/main.rs", "fn main() {}\n\n#[cfg(test)]\nmod tests {\n    #[test]\n    fn it_works() {}\n}\n");
    extraConfigs = "config img-rust {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc13\", \"rust\"]\n  root      = task rust.env\n}\n";
    auto r = compare({"tool.test@img-rust", "tool.test:parallel=true@img-rust"});
    if (HasFailure() || IsSkipped()) return;
    // The rust.test and rust.list jobs ran on the worker, which keeps their
    // artifacts.
    const auto fps = fingerprintsOfKinds(r, {"rust.test", "rust.list"});
    EXPECT_EQ(fps.size(), 3u);  // rust.test, rust.list and the rust.test of tool
    for (const auto& fp : fps) EXPECT_TRUE(cached(Join(base, "w1", "cache"), fp)) << fp << workerLogs();
    for (const char* instance : {"tool.test", "tool.test+parallel=true"}) {
        const std::string xml = readFile(Join(ws, ".jolt/out/img-rust", instance, "report/tool.test.xml"));
        for (const char* s : {"tool::tests::it_works", "/usr/bin/cargo 1.80.0 with /usr/bin/rustc, linked by /usr/bin/gcc"}) {
            EXPECT_TRUE(contains(xml, s)) << instance << ": " << s << "\n" << xml;
        }
    }
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

// An oci.build job runs on a worker as on the client (DOCKER-001, DIST-001):
// the task sets neither oci.platform nor oci.tags, whose defaults come from
// the configuration and the task's name, which the client resolved when it
// declared the job. Its stages run there, with the local build's
// fingerprints, and its artifact holds the same files.
TEST_F(ClusterTest, DOCKER001_AnImageWithoutPlatformIsBuiltOnAWorker) {
    write("build/rules/none.rules", "# The builtin rule.oci.build only.\n");
    write("app/jolt.build", "task app.image {\n  use rule.oci.build\n}\n");
    write("app/hello.txt", "hello\n");
    write("app/Dockerfile", "FROM scratch AS builder\nCOPY hello.txt /hello.txt\n\nFROM scratch\nCOPY --from=builder /hello.txt /srv/hello.txt\n");
    workspace(false);
    auto local = run({"app.image"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    const std::string out = ".jolt/out/linux-amd64-gcc/app.image/image/";
    const std::string archive = readFile(Join(ws, out + "app.image.oci.tar"));
    const std::string digest = readFile(Join(ws, out + "app.image.digest"));
    ASSERT_FALSE(archive.empty());
    ASSERT_TRUE(digest.starts_with("sha256:")) << digest;
    const auto localFps = fingerprintsOf(local, "app.image@linux-amd64-gcc");
    ASSERT_EQ(localFps.size(), 2u);
    RemoveAll(Join(ws, ".jolt"));

    startWorker("w1");
    workspace(true);
    auto r = run({"app.image"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(fingerprintsOf(r, "app.image@linux-amd64-gcc"), localFps);
    // Both stages ran on the worker, which keeps their artifacts.
    for (const auto& fp : localFps) EXPECT_TRUE(cached(Join(base, "w1", "cache"), fp)) << fp << workerLogs();
    // The image the worker built, under the task's name: the same bytes,
    // tagged with the task's name, for the configuration's platform.
    EXPECT_EQ(readFile(Join(ws, out + "app.image.oci.tar")), archive);
    EXPECT_EQ(readFile(Join(ws, out + "app.image.digest")), digest);
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "isn't of the form")) << errors(r) << printed << workerLogs();
}

// ---- go and rust toolchains of workers (DIST-001 rule 10, DIST-002)

// DIST-002 rules 5 to 7: without a toolchain list, a worker detects the go
// on its PATH, and rustc with cargo, besides gcc; it identifies them as the
// client does, prints each one's kind, version and path, and registers
// with them.
TEST_F(ClusterTest, DIST002_S15_AWorkerReportsItsGoAndRustToolchains) {
    fakeGoAndRust();
    const std::string bin = Join(base, "s15-bin");
    MkdirAll(bin);
    auto gxx = OnPath("g++");
    ASSERT_TRUE(gxx);
    ASSERT_TRUE(Symlink(gcc, Join(bin, "gcc")));
    ASSERT_TRUE(Symlink(*gxx, Join(bin, "g++")));
    const std::string path = bin + ":" + Join(base, "fake-go/bin") + ":" + Join(base, "fake-rust/bin");
    const std::string go = Join(base, "fake-go/bin/go"), rustc = Join(base, "fake-rust/bin/rustc");
    auto found = jolt::dist::DetectToolchains(path);
    ASSERT_EQ(found.size(), 3u);
    EXPECT_EQ(found[0].kind, "gcc");
    EXPECT_EQ(found[1].kind, "go");
    EXPECT_EQ(found[1].driver, go);
    EXPECT_EQ(found[2].kind, "rust");
    EXPECT_EQ(found[2].driver, rustc);
    // Identified as the client's executor identifies them (IDENT-001,
    // RUST-001): GOROOT's files, and the sysroot's.
    auto g = jolt::dist::IdentifyToolchain(found[1], Join(base, "identify-cache"), path);
    ASSERT_TRUE(std::holds_alternative<jolt::dist::WorkerToolchain>(g)) << std::get<std::string>(g);
    const auto& gt = std::get<jolt::dist::WorkerToolchain>(g);
    EXPECT_EQ(gt.version, "1.22.5");
    ASSERT_TRUE(gt.go);
    EXPECT_EQ(gt.go->goroot, Join(base, "fake-go"));
    jolt::ident::WorkspaceIndex index(Join(base, "index-ws"), Join(base, "index"));
    auto goId = jolt::ident::GoIdentity("1.22.5", Join(base, "fake-go"), index);
    ASSERT_TRUE(std::holds_alternative<jolt::ident::Digest>(goId));
    EXPECT_EQ(gt.identity, std::get<jolt::ident::Digest>(goId));
    auto r = jolt::dist::IdentifyToolchain(found[2], Join(base, "identify-cache"), path);
    ASSERT_TRUE(std::holds_alternative<jolt::dist::WorkerToolchain>(r)) << std::get<std::string>(r);
    const auto& rt = std::get<jolt::dist::WorkerToolchain>(r);
    EXPECT_EQ(rt.version, "1.80.0");
    ASSERT_TRUE(rt.rust);
    EXPECT_EQ(rt.rust->cargo, Join(base, "fake-rust/bin/cargo"));
    auto rustId = jolt::ident::RustIdentity("1.80.0", rustHost, Join(base, "fake-rust"), Join(base, "fake-rust/bin/cargo"), index);
    ASSERT_TRUE(std::holds_alternative<jolt::ident::Digest>(rustId));
    EXPECT_EQ(rt.identity, std::get<jolt::ident::Digest>(rustId));

    auto& w = startWorker("w1", {.path = path});
    const std::string log = w.log->str();
    EXPECT_TRUE(contains(log, "toolchain gcc ")) << log;
    EXPECT_TRUE(contains(log, "toolchain go 1.22.5 " + go)) << log;
    EXPECT_TRUE(contains(log, "toolchain rust 1.80.0 " + rustc)) << log;
    // The scheduler has them, with their kinds, versions and paths.
    EXPECT_TRUE(eventually([&] { return contains(schedulerLog.str(), "go 1.22.5 (" + go + ")"); })) << schedulerLog.str();
    EXPECT_TRUE(contains(schedulerLog.str(), "rust 1.80.0 (" + rustc + ")")) << schedulerLog.str();
}

// DIST-002 rule 7 and S16: a worker reports each toolchain's triple: gcc's
// target, as gcc -v reports it, and rustc's host triple; go's is empty.
TEST_F(ClusterTest, DIST002_S16_AWorkerReportsTheTripleOfEachToolchain) {
    fakeGoAndRust();
    const std::string bin = Join(base, "s16-bin");
    MkdirAll(bin);
    auto gxx = OnPath("g++");
    ASSERT_TRUE(gxx);
    ASSERT_TRUE(Symlink(gcc, Join(bin, "gcc")));
    ASSERT_TRUE(Symlink(*gxx, Join(bin, "g++")));
    auto machine = jolt::ident::Output({gcc, "-dumpmachine"});
    ASSERT_TRUE(machine);
    std::string target = *machine;
    while (!target.empty() && (target.back() == '\n' || target.back() == ' ')) target.pop_back();
    const std::string path = bin + ":" + Join(base, "fake-go/bin") + ":" + Join(base, "fake-rust/bin");
    const std::string go = Join(base, "fake-go/bin/go"), rustc = Join(base, "fake-rust/bin/rustc");
    startWorker("w1", {.path = path});
    EXPECT_TRUE(eventually([&] { return contains(schedulerLog.str(), "rust 1.80.0 (" + rustc + ") for " + rustHost); }))
        << schedulerLog.str();
    EXPECT_TRUE(contains(schedulerLog.str(), ") for " + target)) << schedulerLog.str();
    EXPECT_TRUE(contains(schedulerLog.str(), "go 1.22.5 (" + go + ")")) << schedulerLog.str();
    EXPECT_FALSE(contains(schedulerLog.str(), "go 1.22.5 (" + go + ") for")) << schedulerLog.str();
}

// DIST-001 rule 10 and S26: the scheduler chooses the go identity that a
// worker reports, and the go.build job goes only to a worker that reports
// it, where it runs with that go, with the local build's fingerprints.
TEST_F(ClusterTest, DIST001_S26_AGoJobGoesOnlyToWorkersWithTheChosenGoToolchain) {
    fakeGoAndRust();
    write("svc/jolt.build", "task svc {\n  use rule.go.executable\n}\n");
    write("svc/go.mod", "module example.com/svc\n\ngo 1.22\n");
    write("svc/go.sum", "");
    write("svc/main.go", "package main\n\nfunc main() {}\n");
    extraConfigs = "config linux-amd64-go {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"go\"]\n}\n";
    workspace(false);
    auto local = run({"svc@linux-amd64-go"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    const std::string program = readFile(Join(ws, ".jolt/out/linux-amd64-go/svc/bin/svc"));
    EXPECT_EQ(program, "built by " + Join(base, "fake-go/bin/go") + " 1.22.5 for " + (OnMacOS ? "darwin/arm64" : "linux/amd64") + "\n");
    const auto builds = fingerprintsOfKinds(local, {"go.build"});
    ASSERT_EQ(builds.size(), 1u);
    RemoveAll(Join(ws, ".jolt"));

    // w2 has gcc and no go; w1 has gcc and the go.
    startWorker("w2");
    startWorker("w1", {.conf = toolchainBlock("go", Join(base, "fake-go/bin/go"))});
    workspace(true);
    auto r = run({"svc@linux-amd64-go"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(fingerprintsOfKinds(r, {"go.build"}), builds);
    EXPECT_TRUE(cached(Join(base, "w1", "cache"), builds[0])) << workerLogs();
    EXPECT_FALSE(cached(Join(base, "w2", "cache"), builds[0])) << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-go/svc/bin/svc")), program);
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

// DIST-001 rule 10 and S27: a rust job that links with the configuration's
// C/C++ toolchain needs a worker that reports the chosen identities of
// both, its rust toolchain's and its C/C++ toolchain's; a worker with the
// rust toolchain only doesn't get it.
TEST_F(ClusterTest, DIST001_S27_ARustJobThatLinksWithTheCToolchainNeedsBothIdentities) {
    fakeGoAndRust();
    write("tool/jolt.build", "task tool {\n  use rule.rust.executable\n}\n");
    write("tool/Cargo.toml", "[package]\nname = \"tool\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write("tool/Cargo.lock", "version = 4\n\n[[package]]\nname = \"tool\"\nversion = \"0.1.0\"\n");
    write("tool/src/main.rs", "fn main() {}\n");
    extraConfigs = "config linux-amd64-rust {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"rust\"]\n}\n";
    workspace(false);
    auto local = run({"tool@linux-amd64-rust"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    const std::string program = readFile(Join(ws, ".jolt/out/linux-amd64-rust/tool/bin/tool"));
    EXPECT_TRUE(program.starts_with("built by " + Join(base, "fake-rust/bin/cargo") + " 1.80.0 with " + Join(base, "fake-rust/bin/rustc") +
                                    ", linked by "))
        << program;
    const auto builds = fingerprintsOfKinds(local, {"rust.build"});
    ASSERT_EQ(builds.size(), 1u);
    RemoveAll(Join(ws, ".jolt"));

    // w2 has the rust toolchain only; w1 has gcc and the rust toolchain.
    const std::string rust = toolchainBlock("rust", Join(base, "fake-rust/bin/rustc"));
    startWorker("w2", {.toolchain = false, .conf = rust});
    startWorker("w1", {.conf = rust});
    workspace(true);
    auto r = run({"tool@linux-amd64-rust"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(fingerprintsOfKinds(r, {"rust.build"}), builds);
    EXPECT_TRUE(cached(Join(base, "w1", "cache"), builds[0])) << workerLogs();
    EXPECT_FALSE(cached(Join(base, "w2", "cache"), builds[0])) << workerLogs();
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-rust/tool/bin/tool")), program);
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

// DIST-001 rule 10 and S42 (PYTHON-001 rules 1, 5 and 8, PYTHON-002): a
// worker detects the python3 on its PATH and reports it as a toolchain of
// kind python; the scheduler chooses the identity of the interpreter that
// w1 reports, and the python.wheels, python.venv and pytest.test jobs of
// rule.pytest go only to w1, where they run with that python3 with the
// local build's fingerprints. python.wheels fetches on w1 from the job's
// index, the client's PIP_INDEX_URL, not from the worker's own.
TEST_F(ClusterTest, DIST001_S42_APythonJobGoesOnlyToWorkersWithTheChosenPythonToolchain) {
    auto python3 = OnPath("python3");
    if (!python3) GTEST_SKIP() << "no python3 on PATH";
    const std::string pytestWheels(gopp::os::Getenv("JOLT_TEST_PYTHON_PYTEST").view());
    if (pytestWheels.empty()) GTEST_SKIP() << "JOLT_TEST_PYTHON_PYTEST isn't set: run the tests in nix-shell (shell.nix)";

    // Detected on PATH and identified as the client's executor identifies
    // it (DIST-002 rules 5 and 6).
    const std::string pyDir = python3->substr(0, python3->rfind('/'));
    std::optional<jolt::dist::ConfiguredToolchain> detected;
    for (const auto& t : jolt::dist::DetectToolchains(pyDir)) {
        if (t.kind == "python") detected = t;
    }
    ASSERT_TRUE(detected);
    EXPECT_EQ(detected->driver, *python3);
    auto identified = jolt::dist::IdentifyToolchain(*detected, Join(base, "identify-cache"), pyDir);
    ASSERT_TRUE(std::holds_alternative<jolt::dist::WorkerToolchain>(identified)) << std::get<std::string>(identified);
    const auto& wt = std::get<jolt::dist::WorkerToolchain>(identified);
    ASSERT_TRUE(wt.python);
    EXPECT_FALSE(wt.version.empty());
    EXPECT_EQ(wt.identity, wt.python->identity);

    // The index: pytest's wheels and those it requires, with their hashes,
    // which the packages file pins (PYTHON-001).
    auto pages = std::make_shared<std::map<std::string, std::string>>();
    std::map<std::string, std::string> links;  // by package
    std::string lock;
    for (const auto& rel : WalkTree(pytestWheels)) {
        if (!rel.ends_with(".whl")) continue;
        const std::string name = rel.substr(0, rel.find('-'));
        std::string v = rel.substr(name.size() + 1);
        v = v.substr(0, v.find('-'));
        const std::string bytes = readFile(Join(pytestWheels, rel));
        std::string sum;
        for (auto c : gopp::sha256::Sum256(bytes)) sum += std::format("{:02x}", c);
        (*pages)["/files/" + rel] = bytes;
        links[name] += std::format("<a href=\"/files/{}#sha256={}\">{}</a><br/>\n", rel, sum, rel);
        lock += std::format("{}=={} --hash=sha256:{}\n", name, v, sum);
    }
    ASSERT_FALSE(lock.empty()) << pytestWheels;
    for (const auto& [name, l] : links) (*pages)["/simple/" + name + "/"] = "<!DOCTYPE html><html><body>\n" + l + "</body></html>\n";
    auto fetched = std::make_shared<std::atomic<int>>(0);
    server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([pages, fetched](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        auto it = pages->find(r.URL.Path.str());
        if (it == pages->end()) {
            w.WriteHeader(404);
            gopp::io::WriteString(w, "not found");
            return;
        }
        if (it->first.starts_with("/files/")) ++*fetched;
        gopp::io::WriteString(w, it->second);
    }));
    pipIndex = server->URL.str() + "/simple";
    // A worker's own PIP_INDEX_URL, which it ignores (PYTHON-001 rule 5):
    // the workers run in this process.
    setEnv("PIP_INDEX_URL", "https://pip.invalid/simple");

    write("build/rules/toolchains.rules", "toolchain py : python {\n  packages = \"requirements.lock\"\n}\n");
    write("build/rules/requirements.lock", lock);
    write("calc/calc.py", "def add(a, b):\n    return a + b\n");
    write("calc/tests/test_add.py", "from calc import add\n\n\ndef test_one():\n    assert add(1, 0) == 1\n");
    write("calc/jolt.build", "task calc.test {\n  use rule.pytest {\n    sources = glob(\"**/*.py\")\n  }\n}\n");
    extraConfigs = "config linux-amd64-py {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"py\"]\n}\n";
    const std::set<std::string> kinds = {"python.wheels", "python.venv", "pytest.test"};
    workspace(false);
    auto local = run({"calc.test@linux-amd64-py"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    const auto fps = fingerprintsOfKinds(local, kinds);
    ASSERT_EQ(fps.size(), 3u) << printed;
    const std::string report = ".jolt/out/linux-amd64-py/calc.test/report/calc.test.xml";
    EXPECT_TRUE(contains(readFile(Join(ws, report)), "name=\"test_one\"")) << readFile(Join(ws, report));
    RemoveAll(Join(ws, ".jolt"));

    // w2 has gcc and no python; w1 has gcc and the python3.
    startWorker("w2");
    auto& w1 = startWorker("w1", {.conf = toolchainBlock("python", *python3)});
    EXPECT_TRUE(contains(w1.log->str(), std::format("toolchain python {} {}", wt.version, *python3))) << w1.log->str();
    workspace(true);
    fetched->store(0);
    auto r = run({"calc.test@linux-amd64-py"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(fingerprintsOfKinds(r, kinds), fps);
    for (const auto& fp : fps) {
        EXPECT_TRUE(cached(Join(base, "w1", "cache"), fp)) << fp << workerLogs();
        EXPECT_FALSE(cached(Join(base, "w2", "cache"), fp)) << fp << workerLogs();
    }
    // w1 fetched the wheels from the job's index.
    EXPECT_GT(fetched->load(), 0);
    EXPECT_TRUE(contains(readFile(Join(ws, report)), "name=\"test_one\"")) << readFile(Join(ws, report));
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

// ZIG-001-S09, DIST-001 rule 10, DIST-002 rules 5 and 6: w1 and w2 detect
// the zig on PATH and report it with the same identity, w3 has gcc only;
// the scheduler chooses that identity for the zig toolchain zig014, and the
// zig.build job goes only to w1 or w2, where it runs with that zig with the
// local build's fingerprint.
TEST_F(ClusterTest, ZIG001_S09_WorkersReportTheirZigToolchainAndTheSchedulerChoosesItsIdentity) {
    auto zig = OnPath("zig");
    if (!zig) GTEST_SKIP() << "no zig on PATH: the Zig rules aren't tested (ZIG-001)";
    const std::string zigDir = zig->substr(0, zig->rfind('/'));
    std::optional<jolt::dist::ConfiguredToolchain> detected;
    for (const auto& t : jolt::dist::DetectToolchains(zigDir)) {
        if (t.kind == "zig") detected = t;
    }
    ASSERT_TRUE(detected);
    EXPECT_EQ(detected->driver, *zig);
    auto identified = jolt::dist::IdentifyToolchain(*detected, Join(base, "identify-cache"), zigDir);
    ASSERT_TRUE(std::holds_alternative<jolt::dist::WorkerToolchain>(identified)) << std::get<std::string>(identified);
    const auto& wt = std::get<jolt::dist::WorkerToolchain>(identified);
    ASSERT_TRUE(wt.zig);
    EXPECT_EQ(wt.identity, wt.zig->identity);
    const std::string minor = wt.version.substr(0, wt.version.find('.', wt.version.find('.') + 1));

    write("build/rules/toolchains.rules", "toolchain zig014 : zig { version = \"" + minor + "\" }\n");
    write("hello/main.zig", "const std = @import(\"std\");\n\npub fn main() void {\n    std.debug.print(\"hello\\n\", .{});\n}\n");
    write("hello/jolt.build", "task hello {\n  use rule.zig.executable { name = \"hello\" }\n}\n");
    extraConfigs = "config linux-amd64-zig {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"zig014\"]\n}\n";
    workspace(false);
    auto local = run({"hello@linux-amd64-zig"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    const auto fps = fingerprintsOfKinds(local, {"zig.build"});
    ASSERT_EQ(fps.size(), 1u) << printed;
    RemoveAll(Join(ws, ".jolt"));

    startWorker("w3");
    auto& w1 = startWorker("w1", {.conf = toolchainBlock("zig", *zig)});
    auto& w2 = startWorker("w2", {.conf = toolchainBlock("zig", *zig)});
    for (auto* w : {&w1, &w2}) EXPECT_TRUE(contains(w->log->str(), std::format("toolchain zig {} {}", wt.version, *zig))) << w->log->str();
    workspace(true);
    auto r = run({"hello@linux-amd64-zig"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(fingerprintsOfKinds(r, {"zig.build"}), fps);
    EXPECT_TRUE(cached(Join(base, "w1", "cache"), fps[0]) || cached(Join(base, "w2", "cache"), fps[0])) << workerLogs();
    EXPECT_FALSE(cached(Join(base, "w3", "cache"), fps[0])) << workerLogs();
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-zig/hello/bin/hello")}).value_or("(failed)"), "hello\n");
    EXPECT_FALSE(contains(errors(r) + printed + workerLogs(), "mismatch")) << workerLogs();
}

// DSL-003-S12: the client reads the values of a task's env list, and a job
// on a worker gets them, never the worker's own.
TEST_F(ClusterTest, DSL003_S12_AJobOnAWorkerGetsTheClientsValueOfAListedVariable) {
    write("build/rules/test.rules", std::string(plainRules) + R"(
rule showenv {
  use host.sh
  job {
    outputs = ["env.txt"]
    run     = ["${host.sh}", "-c", "echo \"\${CC_LAUNCHER-unset}\" > \"$0\"/env.txt", "${out}"]
  }
  export out { files = outputs(".txt") }
}
)");
    write("lib/jolt.build", "task lib {\n  use rule.showenv\n  env = [\"CC_LAUNCHER\"]\n}\n");
    // The workers run in this process: its environment is theirs.
    auto [was, wasSet] = gopp::os::LookupEnv("CC_LAUNCHER");
    const std::string previous = was.str();
    ASSERT_FALSE(gopp::os::Setenv("CC_LAUNCHER", "sccache"));
    auto env = jolt::ident::ProcessEnvironment();
    std::erase_if(env, [](const auto& kv) { return kv.first == "CC_LAUNCHER"; });
    env.emplace_back("CC_LAUNCHER", "ccache");
    clientEnv = env;
    compare({"lib"});
    if (wasSet) (void)gopp::os::Setenv("CC_LAUNCHER", previous);
    else (void)gopp::os::Unsetenv("CC_LAUNCHER");
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/lib/out/env.txt")), "ccache\n");
}

// ---------------------------------------------------------------------------
// CXX-010 rule 12: in a remote build, clang-tidy's identity is chosen from
// what the workers report, as a toolchain's, and the client needs none.
// ---------------------------------------------------------------------------

namespace {

class TidyClusterTest : public ClusterTest {
protected:
    std::string tidy;
    void SetUp() override {
        schedulerVerbose = true;  // the scheduler names the worker of each job
        ClusterTest::SetUp();
        if (IsSkipped()) return;
        auto t = jolt::testing::OnPath("clang-tidy");
        if (!t) GTEST_SKIP() << "no clang-tidy on PATH";
        tidy = *t;
        write("build/rules/.keep", "");
        write(".clang-tidy", "Checks: '-*,bugprone-*'\n");
        write("lib/jolt.build", "task lib {\n  cxx.sources = [\"src/a.cpp\", \"src/b.cpp\"]\n  cxx.headers = [\"include/lib.h\"]\n"
                                "  use rule.cxx.library\n  use rule.cxx.tidy\n  export headers { incpaths = [\"include\"] }\n}\n");
        write("lib/include/lib.h", "#pragma once\nint a();\nint b();\n");
        write("lib/src/a.cpp", "#include \"lib.h\"\nint a() { return 1; }\n");
        write("lib/src/b.cpp", "#include \"lib.h\"\nint b() { return 2; }\n");
    }
    // This process's PATH without the directories that hold a clang-tidy:
    // the client's machine has none (S16); a worker started meanwhile
    // finds none either (S17).
    void noClangTidyOnPath() {
        const std::string old(gopp::os::Getenv("PATH").view());
        std::string path;
        std::size_t k = 0;
        while (k <= old.size()) {
            std::size_t c = old.find(':', k);
            std::string d = old.substr(k, c == std::string::npos ? std::string::npos : c - k);
            if (!d.empty() && !IsRegular(Join(d, "clang-tidy"))) path += (path.empty() ? "" : ":") + d;
            if (c == std::string::npos) break;
            k = c + 1;
        }
        setEnv("PATH", path);
    }
    // The workers the scheduler's log says ran a cxx.tidy job.
    std::set<std::string> tidyWorkers() {
        std::set<std::string> out;
        std::istringstream in(schedulerLog.str());
        for (std::string l; std::getline(in, l);) {
            if (!contains(l, " cxx.tidy ") || !contains(l, " running on ")) continue;
            out.insert(l.substr(l.rfind(' ') + 1));
        }
        return out;
    }
    std::map<std::string, std::string> tidyFingerprints(const SessionResult& r) {
        std::map<std::string, std::string> out;
        for (const auto& [name, fp] : outcome(r).fingerprints) {
            if (contains(name, "cxx.tidy")) out[name] = fp;
        }
        return out;
    }
};

}  // namespace

// S16: the workers report the machine's clang-tidy with its gcc; the client
// has none on its PATH, and none beside its gcc. The cxx.tidy jobs run on
// the workers, with the fingerprints a local build with that clang-tidy
// gives them (IDENT-INV-001).
TEST_F(TidyClusterTest, CXX010_S16_ARemoteBuildChecksWithTheClangTidyTheWorkersReport) {
    workspace(false);
    auto local = run({"lib"}, false, Join(base, "local-cache"));
    ASSERT_EQ(local.exit_code, 0) << errors(local) << printed;
    auto want = tidyFingerprints(local);
    ASSERT_EQ(want.size(), 2u);
    RemoveAll(Join(ws, ".jolt"));
    startWorker("w1");
    startWorker("w2");
    EXPECT_TRUE(contains(worker("w1").log->str(), " with clang-tidy ")) << worker("w1").log->str();
    noClangTidyOnPath();
    workspace(true);
    remoteOnly = true;
    auto remote = run({"lib"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(remote.exit_code, 0) << errors(remote) << printed << workerLogs();
    EXPECT_EQ(tidyFingerprints(remote), want);
    auto ran = tidyWorkers();
    EXPECT_FALSE(ran.empty()) << schedulerLog.str();
    for (const auto& w : ran) EXPECT_TRUE(w == "w1" || w == "w2") << w;
}

// S17: w2 starts without a clang-tidy on its PATH or beside its gcc: every
// cxx.tidy job runs on w1, and the compiles on either worker.
TEST_F(TidyClusterTest, CXX010_S17_AWorkerWithoutAClangTidyGetsNoCxxTidyJob) {
    startWorker("w1");
    noClangTidyOnPath();
    startWorker("w2");
    EXPECT_FALSE(contains(worker("w2").log->str(), " with clang-tidy ")) << worker("w2").log->str();
    workspace(true);
    remoteOnly = true;
    auto remote = run({"lib"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(remote.exit_code, 0) << errors(remote) << printed << workerLogs();
    EXPECT_EQ(tidyWorkers(), (std::set<std::string>{"w1"})) << schedulerLog.str();
}

// ---------------------------------------------------------------- ENGINE-016
// A test job that fails on a worker leaves its session artifact junit on the
// client: the worker uploads it with PutSessionArtifact before it reports
// its result, and the client downloads it with GetSessionArtifact (rule 5).

class SessionClusterTest : public ClusterTest {
protected:
    void SetUp() override {
        ClusterTest::SetUp();
        if (IsSkipped()) return;
        // The client takes none of the cluster's jobs: they run on the
        // worker.
        remoteOnly = true;
        // The report has times in it.
        volatileSuffixes = {".xml"};
    }
    // lib.tests, a googletest program with Parser.Empty, Parser.Nested and
    // Lexer.Numbers, and unittests, which runs it (the Background of
    // ENGINE-016); extra goes into its use block.
    void googletest(bool nestedPasses, const std::string& extra = "") {
        write("build/rules/system.rules", "syslib googletest { libs = [\"gtest\"] }\n");
        write("lib/jolt.build", "task lib.tests {\n  use rule.cxx.executable\n  requires    = [syslib.googletest]\n  cxx.sources = [\"tests.cpp\"]\n}\n");
        write("lib/tests.cpp", std::string("#include <gtest/gtest.h>\nTEST(Parser, Empty) {}\nTEST(Parser, Nested) { EXPECT_TRUE(") +
                                   (nestedPasses ? "true" : "false") +
                                   "); }\nTEST(Lexer, Numbers) {}\nint main(int argc, char** argv) {\n  ::testing::InitGoogleTest(&argc, argv);\n"
                                   "  return RUN_ALL_TESTS();\n}\n");
        write("tests/jolt.build", "task unittests {\n  requires = [lib.tests]\n  use rule.googletest.run" + (extra.empty() ? std::string() : " {\n" + extra + "  }") +
                                      "\n}\n");
        workspace(true);
    }
    std::string junit() { return readFile(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/junit/lib.tests.xml")); }
};

TEST_F(SessionClusterTest, ENGINE016_S04_S05_AFailedRunOnAWorkerLeavesItsReportOnTheClientAndTheEmailReportNamesItsFailedTest) {
    googletest(false);
    // client.conf's email block (ENGINE-015): the build gives the email
    // report's data.
    std::string conf = Join(base, "xdg", "jolt", "client.conf");
    MkdirAll(Dir(conf));
    WriteFile(conf, "email {\n  server = \"smtps://mail.example.com\"\n  from   = \"ci@example.com\"\n  to     = [\"team@example.com\"]\n}\n");
    clientConfig = conf;
    email = jolt::engine::EmailRequest{};
    startWorker("w1");
    auto r = run({"unittests"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 1) << errors(r) << printed << workerLogs();
    EXPECT_TRUE(contains(errors(r), "googletest.run")) << errors(r);
    const std::string xml = junit();
    EXPECT_TRUE(contains(xml, "name=\"Nested\"")) << xml << printed << workerLogs();
    EXPECT_TRUE(contains(xml, "<failure")) << xml;
    EXPECT_FALSE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/report/lib.tests.xml"))) << "no report artifact";
    EXPECT_FALSE(contains(printed + workerLogs(), "warning")) << printed << workerLogs();
    // The worker uploaded it under the build's id (cache.proto).
    EXPECT_TRUE(cache->Logged("of the session artifact junit of unittests@linux-amd64-gcc")) << cache->Log();
    // S05: the email report names the failed test of the remote build.
    ASSERT_TRUE(r.email);
    auto failed = jolt::engine::FailedTestsOf(r.email->placed, r.email->failed_reports);
    ASSERT_EQ(failed.size(), 1u);
    EXPECT_EQ(failed[0].instance, "unittests@linux-amd64-gcc");
    EXPECT_EQ(failed[0].tests, std::vector<std::string>{"Parser.Nested"});
}

TEST_F(SessionClusterTest, ENGINE016_Rule5_ASucceededRunOnAWorkerPlacesItsSessionArtifactFromTheSharedCache) {
    googletest(true);
    startWorker("w1");
    auto r = run({"unittests"}, true, Join(base, "remote-cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << workerLogs();
    EXPECT_EQ(junit(), readFile(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/report/lib.tests.xml")));
}

TEST_F(SessionClusterTest, ENGINE016_Rule6_ARestartOfTheSharedCacheDropsTheSessionArtifactsAndTheClientWarns) {
    googletest(false);
    startWorker("w1");
    // The shared cache restarts after the worker uploaded the report, before
    // the client downloads it.
    bool restarted = false;
    beforeSessionDownload = [&](const std::string& job) {
        if (restarted || !contains(job, "googletest.run")) return;
        restarted = true;
        const std::string addr = cache->Addr();
        cache->Stop();
        cache->Config().listen = addr;
        cache->Start();
    };
    auto r = run({"unittests"}, true, Join(base, "remote-cache"));
    ASSERT_TRUE(restarted) << printed;
    EXPECT_EQ(r.exit_code, 1) << errors(r) << printed << workerLogs();
    EXPECT_TRUE(contains(printed, "warning: unittests@linux-amd64-gcc googletest.run lib.tests.xml: its part of the session artifact junit can't be "
                                  "downloaded from the shared cache"))
        << printed;
    EXPECT_FALSE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/junit/lib.tests.xml")));
}

// ---------------------------------------------------------------- ENGINE-018
// keep_going and after_failure on a cluster (rule 11): the scheduler spares
// the failed shard's task instance's shards and merge job, and the merge job
// runs on a worker after the failure, with the failed shard's report staged
// from the session part its worker uploaded to the shared cache (rule 5,
// ENGINE-016 rule 5).

class KeepGoingClusterTest : public ClusterTest {
protected:
    void SetUp() override {
        // A line per job state change, naming the worker (DIST-004).
        schedulerVerbose = true;
        ClusterTest::SetUp();
        if (IsSkipped()) return;
        // The client takes none of the cluster's jobs: they run on the
        // workers.
        remoteOnly = true;
        // The Background of ENGINE-018: rule.shard.test, as
        // tests/acceptance/keep_going_test.cpp has it, and unittests, whose
        // shard 1 fails.
        write("build/rules/hosts.rules", "host jolttest\n");
        write("build/rules/shard.rules", R"(rule shard.test {
  param fail_fast: bool = false
  param failing: string = "1"
  use host.jolttest

  for each i in ["0", "1", "2"] {
    job {
      keep_going = !fail_fast
      outputs    = ["shard${i}.xml"]
      run        = ["${host.jolttest}", "__jolt-test", "write", "--exit", i == failing ? "1" : "0", "${out}/shard${i}.xml", "case${i}"]
    }
  }
  job {
    after_failure = true
    inputs        = outputs(".xml")
    outputs       = ["merged.xml"]
    run           = ["${host.jolttest}", "__jolt-test", "merge", "${out}/merged.xml"] + outputs(".xml")
  }

  export junit session {
    files: list<path> = outputs(".xml")
  }
}
)");
        write("tests/jolt.build", "task unittests {\n  use rule.shard.test\n}\n");
        workspace(true);
    }
    // The job's line, from its state to its end; "" if it has none.
    std::string line(const std::string& output) const {
        const std::string name = " unittests@linux-amd64-gcc job " + output + " (";
        std::size_t at = printed.find(name);
        if (at == std::string::npos) return "";
        std::size_t start = printed.rfind('\n', at);
        start = start == std::string::npos ? 0 : start + 1;
        return printed.substr(start, printed.find('\n', at) - start);
    }
};

TEST_F(KeepGoingClusterTest, ENGINE018_S08_OnAClusterTheMergeGetsTheFailedShardsReportFromTheSharedCache) {
    startWorker("w1");
    startWorker("w2");
    auto r = run({"unittests"}, true, Join(base, "remote-cache"));
    EXPECT_EQ(r.exit_code, 1) << errors(r) << printed << workerLogs();
    const std::string log = schedulerLog.str();
    // Shard 1 fails on a worker; the others still run there (rule 2).
    EXPECT_TRUE(contains(errors(r), "shard1.xml")) << errors(r);
    EXPECT_TRUE(contains(log, "job unittests@linux-amd64-gcc job shard1.xml failed on w")) << log;
    for (const char* s : {"shard0.xml", "shard2.xml"}) {
        EXPECT_EQ(line(s).rfind("succeeded ", 0), 0u) << s << "\n" << printed;
        EXPECT_TRUE(contains(log, std::string("job unittests@linux-amd64-gcc job ") + s + " succeeded on w")) << s << "\n" << log;
    }
    // The merge runs on a worker after the failure, and says so (rules 5
    // and 11).
    const std::string merge = line("merged.xml");
    EXPECT_EQ(merge.rfind("succeeded ", 0), 0u) << printed << workerLogs();
    EXPECT_TRUE(contains(merge, "after a failure")) << merge;
    EXPECT_TRUE(contains(log, "job unittests@linux-amd64-gcc job merged.xml succeeded on w")) << log;
    // It had shard1.xml, staged from the failed shard's session part: the
    // merged report on the client holds the 3 shards' test cases.
    const std::string merged = readFile(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/junit/merged.xml"));
    for (const char* c : {"case0", "case1", "case2"}) EXPECT_TRUE(contains(merged, c)) << c << "\n" << merged << printed << workerLogs();
    EXPECT_FALSE(contains(merged, "absent")) << merged;
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/junit/shard1.xml")));
    EXPECT_FALSE(contains(printed + workerLogs(), "warning")) << printed << workerLogs();

    // A merge after a failure is never cached (S04): the next build runs it
    // again, with shard 1, and finds shards 0 and 2 in the cache.
    auto again = run({"unittests"}, true, Join(base, "remote-cache"));
    EXPECT_EQ(again.exit_code, 1) << errors(again) << printed << workerLogs();
    EXPECT_TRUE(contains(errors(again), "shard1.xml")) << errors(again);
    EXPECT_TRUE(contains(line("merged.xml"), "after a failure")) << printed;
    EXPECT_EQ(line("shard0.xml"), "") << printed;
    EXPECT_EQ(line("shard2.xml"), "") << printed;
    const std::string mergedAgain = readFile(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/junit/merged.xml"));
    for (const char* c : {"case0", "case1", "case2"}) EXPECT_TRUE(contains(mergedAgain, c)) << c << "\n" << mergedAgain << printed;
}
