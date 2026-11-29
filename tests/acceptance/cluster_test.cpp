// End-to-end tests of jolt build --remote with real workers (DIST-001,
// DIST-002, DIST-003, ADR-0006): a real jolt scheduler, a real jolt cache
// serve and real jolt workers (cli::Worker, from their worker.conf) in
// process, over TLS 1.3 with one token store, and real builds of
// representative workspaces. Each workspace is built locally first, without
// a scheduler or a shared cache, and then with --remote: the artifacts in
// the output directory and every job's fingerprint must be the same, as the
// worker recomputes each fingerprint from what it staged and runs a job only
// if it equals the client's (ADR-0006, CACHE-INV-004).
#include "cache/testserver.hpp"
#include "cli/worker.hpp"
#include "dist/serve.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"
#include "sec/testcert.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <sstream>

#include <sys/stat.h>
#include <unistd.h>

using namespace jolt::engine;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using gopp::make_chan;
using jolt::sec::Role;
using jolt::testing::TestCacheServer;

namespace {

bool contains(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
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
    auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        gopp::time::Sleep(20ms);
    }
    return pred();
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
)";

class ClusterTest : public ::testing::Test {
protected:
    fs::path base, ws;
    std::unique_ptr<TestCacheServer> cache;
    std::string schedulerAddr;
    Log schedulerLog;
    gopp::chan<bool> stopScheduler;
    gopp::chan<int> schedulerExit;
    bool schedulerRunning = false;
    std::string ciToken, workerToken;
    fs::path gcc;
    std::vector<std::shared_ptr<RunningWorker>> workers;
    std::string printed;
    std::string extraConfigs;  // more configurations in jolt.workspace
    std::string defaultConfig = "linux-amd64-gcc";
    // Files whose contents differ from run to run, such as reports with
    // times, by suffix: only their presence is compared.
    std::vector<std::string> volatileSuffixes;
    // Serves downloads (DOWNLOAD-001), if a test starts it.
    gopp::ptr<gopp::httptest::Server> server;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        auto g = jolt::testing::OnPath("gcc");
        if (!g) GTEST_SKIP() << "no gcc on PATH";
        gcc = *g;
        jolt::testing::HelperOnPath();
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("cluster-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        fs::create_directories(ws);
        cache = std::make_unique<TestCacheServer>(base / "server");
        cache->Start();
        ciToken = cache->Token(Role::ci);
        workerToken = cache->Token(Role::worker);
        std::ofstream(base / "ca.pem") << jolt::testing::certs::Ca1;
        std::ofstream(base / "worker-token") << workerToken << "\n";
        ::chmod((base / "worker-token").c_str(), 0600);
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
        std::error_code ec;
        if (!base.empty()) fs::remove_all(base, ec);
    }

    // jolt scheduler, with the cache's certificate and token store.
    void startScheduler() {
        jolt::dist::ServeSettings s;
        s.listen = jolt::testing::FreeAddr();
        s.cert = (base / "server" / "tls" / "cache.pem").string();
        s.key = (base / "server" / "tls" / "cache.key").string();
        s.token_store = cache->Config().TokenStore().string();
        s.cluster.no_worker_wait = 5s;
        s.cluster.heartbeat_interval = 1s;
        s.cluster.jolt_version = "0.0.0-dev";
        s.version = "0.0.0-dev";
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
    RunningWorker& startWorker(const std::string& id) {
        auto w = std::make_shared<RunningWorker>();
        w->id = id;
        fs::path dir = base / id;
        fs::create_directories(dir);
        std::ofstream(dir / "worker.conf") << std::format(
            "worker {{\n  scheduler  = \"https://{}\"\n  cache      = \"{}\"\n  ca         = \"{}\"\n  token_file = \"{}\"\n"
            "  cache_dir  = \"cache\"\n  cpus       = 4\n  id         = \"{}\"\n  toolchain {{\n    kind   = \"gcc\"\n    driver = \"{}\"\n  }}\n}}\n",
            schedulerAddr, cache->Url(), (base / "ca.pem").string(), (base / "worker-token").string(), id, gcc.string());
        jolt::cli::WorkerCliOptions o;
        o.config = dir / "worker.conf";
        o.signals = w->signals;
        o.env_token = std::optional<std::string>{};
        o.backoff = {100ms};
        if (server) o.http.transport = server->Client().Transport;
        auto log = w->log;
        auto code = w->code;
        gopp::go([o, log, code] { code.send(jolt::cli::Worker(o, *log)); });
        workers.push_back(w);
        EXPECT_TRUE(eventually([&] { return contains(w->log->str(), "registered with the scheduler"); })) << w->log->str();
        return *w;
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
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
        w += "}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n" + extraConfigs;
        write("jolt.workspace", w);
    }

    SessionResult run(std::vector<std::string> requests, bool remote, const fs::path& localCache) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = localCache;
        o.remote = remote;
        o.run_jobs = true;
        if (std::getenv("JOLT_TEST_DIFF")) o.verbosity = 2;
        o.print = [this](const std::string& s) { printed += s; };
        o.token = SessionOptions::TokenSource{remote ? std::optional<std::string>(ciToken) : std::nullopt, base / "no-token-file"};
        o.shared_timeout = 5000ms;
        o.remote_backoff = std::vector<std::chrono::milliseconds>{50ms, 100ms, 200ms};
        o.remote_timeout = 5000ms;
        if (server) o.http.transport = server->Client().Transport;
        auto res = RunSession(o);
        if (const char* dd = std::getenv("JOLT_TEST_DIFF")) {
            fs::path d = fs::path(dd) / ::testing::UnitTest::GetInstance()->current_test_info()->name();
            fs::create_directories(d);
            std::ofstream(d / (remote ? "remote.log" : "local.log"), std::ios::app) << printed << workerLogs();
        }
        return res;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }

    Outcome outcome(const SessionResult& r) {
        Outcome o;
        fs::path out = ws / ".jolt" / "out";
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(out, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file()) o.files[fs::relative(it->path(), out).generic_string()] = readFile(it->path());
        }
        for (const auto& i : r.instances) {
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
                std::string name = i.name + " " + i.jobs[k].kind;
                if (!i.jobs[k].outputs.empty()) name += " " + i.jobs[k].outputs.front();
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
        auto local = run(requests, false, base / "local-cache");
        EXPECT_EQ(local.exit_code, 0) << errors(local) << printed;
        Outcome l = outcome(local);
        EXPECT_FALSE(l.files.empty());
        fs::remove_all(ws / ".jolt");

        for (std::size_t k = workers.size(); k < nworkers; ++k) startWorker("w" + std::to_string(k + 1));
        workspace(true);
        auto remote = run(requests, true, base / "remote-cache");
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
            if (const char* dd = std::getenv("JOLT_TEST_DIFF")) {
                fs::path d = fs::path(dd) / ::testing::UnitTest::GetInstance()->current_test_info()->name();
                fs::create_directories(d);
                std::string flat = path;
                std::replace(flat.begin(), flat.end(), '/', '_');
                std::ofstream(d / (flat + ".local"), std::ios::binary) << content;
                std::ofstream(d / (flat + ".remote"), std::ios::binary) << it->second;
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

    std::string workerLogs() {
        std::string s;
        for (const auto& w : workers) s += "--- worker " + w->id + "\n" + w->log->str();
        return s;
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
    write("gen/jolt.build", "task gen {\n  use rule.shout { src = \"in.txt\" }\n  use rule.count\n}\n");
    compare({"gen"});
    EXPECT_EQ(readFile(ws / ".jolt/out/linux-amd64-gcc/gen/out/count.txt"), "2\n");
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
    EXPECT_EQ(jolt::ident::Output({(ws / ".jolt/out/linux-amd64-gcc/app/bin/app").string()}).value_or(""), "42\n");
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
    write("gen/jolt.build", "task gen {\n  use rule.gen\n  header = \"gen.h.in\"\n}\n");
    write("gen/gen.h.in", "#pragma once\nconstexpr int generated = 7;\n");
    write("user/jolt.build", "task user {\n  use rule.cxx.executable\n  requires    = [gen]\n  cxx.sources = [\"u.cpp\"]\n}\n");
    write("user/u.cpp", "#include \"gen.h\"\nint main() { return generated - 7; }\n");
    // The candidate header "<job id>:gen/gen.h" names gen's job by the
    // client's job id, which JobDescription.producers maps.
    compare({"user"});
}

TEST_F(ClusterTest, DSL008_AToolBuiltByATaskRunsInAnotherTasksJobs) {
    write("build/rules/test.rules", R"(rule greeting {
  param names: list<path>
  tool greet = task greeter [config = exec]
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
    EXPECT_EQ(readFile(ws / ".jolt/out/linux-amd64-gcc/api/out/a.txt"), "hello, alice\n");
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
    if (!out && argc > 2 && !strcmp(argv[1], "rcsD")) out = argv[2];
    if (!out) return 0;
    FILE* f = fopen(out, "w");
    if (!f) return 1;
    const char* path = getenv("PATH");
    fprintf(f, "FAKE %s\n", path && strstr(path, "/x-sdk/env/sdk/bin") ? "with sdk/bin on PATH" : "without sdk/bin");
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
    write("sdk/jolt.build", R"(task x-sdk {
  use rule.sdk
  src = "fake.c"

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
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [x-sdk]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "int main() { return 0; }\n");
    extraConfigs = R"(config yocto-arm64 {
  os             = "linux"
  arch           = "arm64"
  toolchain      = "gcc"
  toolchain.task = "x-sdk"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";
    defaultConfig = "yocto-arm64";
    compare({"app"});
    EXPECT_EQ(readFile(ws / ".jolt/out/yocto-arm64/app/bin/app"), "FAKE with sdk/bin on PATH\n");
}

TEST_F(ClusterTest, CMAKE001_RuleCmakeInPerEdgeMode) {
    for (const char* p : {"cmake", "ninja"}) {
        if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
    }
    if (!fs::exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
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
    EXPECT_TRUE(fs::exists(ws / ".jolt/out/linux-amd64-gcc/mini/archive/install/lib/libmini.a"));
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
    EXPECT_TRUE(contains(readFile(ws / ".jolt/out/linux-amd64-gcc/unittests/report/lib.tests.xml"), "tests=\"1\" failures=\"0\""));
}

TEST_F(ClusterTest, DOWNLOAD001_ADownloadRunsOnAWorker) {
    auto [url, sha] = serve("data-1.0.tar.gz", tarGzOf({{"a.txt", "alpha\n"}, {"sub/b.txt", "beta\n"}}, "data-1.0"));
    write("build/rules/.keep", "");
    write("data/jolt.build", "task data {\n  use rule.http.get\n  http.url    = \"" + url + "\"\n  http.sha256 = \"" + sha + "\"\n  http.strip  = 1\n}\n");
    compare({"data"});
}

TEST_F(ClusterTest, DSL015_AHostProgramsDirsAreReadableOnTheWorker) {
    // A host program of the workspace with a data directory beside it
    // (DSL-015), on the PATH of both the client and the worker. The job
    // reads the data directory beside the program's path (a dirname
    // without ${...}, which the recipe language would read).
    fs::path tool = base / "tool";
    fs::create_directories(tool / "bin");
    fs::create_directories(tool / "share" / "greet");
    std::ofstream(tool / "bin" / "greet") << "#!/bin/sh\n";
    ::chmod((tool / "bin" / "greet").c_str(), 0755);
    std::ofstream(tool / "share" / "greet" / "msg") << "from the data directory\n";
    const char* path = std::getenv("PATH");
    std::string saved = path ? path : "";
    ::setenv("PATH", ((tool / "bin").string() + ":" + saved).c_str(), 1);
    struct Restore {
        std::string p;
        ~Restore() { ::setenv("PATH", p.c_str(), 1); }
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
    EXPECT_EQ(readFile(ws / ".jolt/out/linux-amd64-gcc/hello/out/msg.txt"), "from the data directory\n");
}

TEST_F(ClusterTest, PKGCONFIG002_ACompileAndLinkWithAPkgConfigSyslib) {
    // A library of the machine described by a pkg-config module, found
    // through PKG_CONFIG_PATH by the client and by the worker (which share
    // this process's environment): the worker resolves the module itself
    // and gives the compile its cflags and the link its libs
    // (JobExecution.syslibs with pkgconfig).
    auto ar = jolt::testing::OnPath("ar");
    if (!ar) GTEST_SKIP() << "ar isn't on PATH";
    fs::path machine = base / "machine";
    fs::create_directories(machine / "include" / "greet");
    fs::create_directories(machine / "lib" / "pkgconfig");
    std::ofstream(machine / "include" / "greet" / "greet.h") << "#pragma once\nint greet_answer(void);\n";
    std::ofstream(machine / "greet.c") << "int greet_answer(void) { return 42; }\n";
    ASSERT_TRUE(jolt::ident::Output({gcc.string(), "-c", "-o", (machine / "greet.o").string(), (machine / "greet.c").string()}));
    ASSERT_TRUE(jolt::ident::Output({ar->string(), "rcs", (machine / "lib" / "libgreet.a").string(), (machine / "greet.o").string()}));
    std::ofstream(machine / "lib" / "pkgconfig" / "greet.pc")
        << "prefix=" << machine.string() << "\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\n\nName: greet\nDescription: greet for tests\n"
        << "Version: 1.2.3\nLibs: -L${libdir} -lgreet\nCflags: -I${includedir}/greet\n";
    const char* old = std::getenv("PKG_CONFIG_PATH");
    struct Restore {
        std::optional<std::string> v;
        ~Restore() {
            if (v) ::setenv("PKG_CONFIG_PATH", v->c_str(), 1);
            else ::unsetenv("PKG_CONFIG_PATH");
        }
    } restore{old ? std::optional<std::string>(old) : std::nullopt};
    ::setenv("PKG_CONFIG_PATH", (machine / "lib" / "pkgconfig").string().c_str(), 1);
    write("build/rules/system.rules", "syslib greet {\n  pkgconfig = \"greet\"\n}\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [syslib.greet]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\nextern \"C\" {\n#include <greet.h>\n}\nint main() { std::printf(\"%d\\n\", greet_answer()); }\n");
    compare({"app"});
    EXPECT_EQ(jolt::ident::Output({(ws / ".jolt/out/linux-amd64-gcc/app/bin/app").string()}).value_or(""), "42\n");
}
