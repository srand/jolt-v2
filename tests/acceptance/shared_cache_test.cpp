// End-to-end tests of jolt build with the shared cache (CACHE-002,
// ENGINE-004, SEC-001): real builds in two workspaces with their own local
// caches, as on two machines, against a real jolt cache serve in process
// over TLS 1.3, with the workspace's ca and tokens of its token store.
#include "cache/client.hpp"
#include "cache/testserver.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"
#include "sandbox/sandbox.hpp"
#include "sec/testcert.hpp"
#include "util/clock.hpp"

#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;
using jolt::sec::Role;
using jolt::testing::TestCacheServer;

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
    run     = ["${host.sh}", "-c", "n=0; while read l; do n=$((n+1)); done < \"$0\"; echo $n > ${out}/count.txt; echo counted"] + texts
  }
  export out { files = outputs(".txt") }
}

rule fail {
  use host.sh
  job {
    outputs = ["x"]
    run     = ["${host.sh}", "-c", "env; echo broken >&2; exit 3"]
  }
  export out { files = outputs("") }
}
)";

// A workspace as on its own machine: its directory and its local cache.
struct Machine {
    std::string ws, cache;
    std::string printed;
};

class SharedCacheTest : public ::testing::Test {
protected:
    std::string base;
    std::unique_ptr<TestCacheServer> server;
    Machine ci, dev;
    // The user's client.conf (DSL-026); none if unset.
    std::optional<std::string> clientConfig;
    int verbosity = 0;
    // CACHE-002's timeout: its default, 10 s, so that a loaded machine's
    // slow answer isn't taken for an unreachable cache. A test of an
    // unreachable cache shortens it.
    std::chrono::milliseconds sharedTimeout{10000};

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "shared-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        JOLT_SKIP_WITHOUT_SHARED_CACHE();
        server = std::make_unique<TestCacheServer>(Join(base, "server"));
        ci = Machine{Join(base, "ci", "ws"), Join(base, "ci", "cache"), ""};
        dev = Machine{Join(base, "dev", "ws"), Join(base, "dev", "cache"), ""};
    }
    void TearDown() override {
        server.reset();
        RemoveAll(base);
    }

    static void write(const std::string& p, const std::string& text) {
        WriteFile(p, text);
    }
    static std::string read(const std::string& p) {
        return ReadFile(p);
    }

    // The same workspace on a machine, naming the shared cache at url and
    // trusting the test CA unless ca is false.
    void workspace(Machine& m, const std::string& url, bool ca = true) {
        std::string w = "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"build/rules\"\n";
        if (ca) w += "  ca             = \"certs/ca.pem\"\n";
        w += "  cache { url = \"" + url + "\" }\n}\n";
        w += "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n";
        write(Join(m.ws, "jolt.workspace"), OfThisMachine(w));
        write(Join(m.ws, "certs", "ca.pem"), std::string(jolt::testing::certs::Ca1));
        write(Join(m.ws, "build/rules/test.rules"), rules);
        write(Join(m.ws, "gen/in.txt"), "a\nb\n");
        write(Join(m.ws, "gen/jolt.build"), "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
        write(Join(m.ws, "bad/jolt.build"), "task bad {\n  use rule.fail\n}\n");
    }

    SessionResult build(Machine& m, std::vector<std::string> requests, std::optional<std::string> token, bool force = false,
                        std::string tokenFile = {}) {
        m.printed.clear();
        SessionOptions o;
        o.cwd = m.ws;
        o.requests = std::move(requests);
        o.cache_dir = m.cache;
        o.force = force;
        o.print = [&m](const std::string& s) { m.printed += s; };
        o.token = SessionOptions::TokenSource{token, tokenFile.empty() ? Join(Dir(m.ws), "no-token-file") : tokenFile};
        o.shared_timeout = sharedTimeout;
        o.client_config = clientConfig;
        o.verbosity = verbosity;
        o.cpu_slots_dir = Join(base, "cpus");  // not the machine's (ENGINE-005)
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::size_t count(const std::string& text, const std::string& part) {
        std::size_t n = 0;
        for (auto p = text.find(part); p != std::string::npos; p = text.find(part, p + 1)) ++n;
        return n;
    }
    // Whether the shared cache holds an artifact of this many, asked with a
    // ci token.
    bool holds(const std::string& hexFingerprint) {
        auto c = jolt::cache::Client::Dial({server->Url(), std::string(jolt::testing::certs::Ca1), server->Token(Role::ci)});
        auto& client = std::get<std::unique_ptr<jolt::cache::Client>>(c);
        jolt::ident::Digest d{};
        for (std::size_t k = 0; k < 32; ++k) d[k] = static_cast<std::uint8_t>(std::stoi(hexFingerprint.substr(2 * k, 2), nullptr, 16));
        auto r = client->Lookup(jolt::cache::NewBuildId(), {{d, std::nullopt}});
        return std::holds_alternative<std::vector<bool>>(r) && std::get<std::vector<bool>>(r).front();
    }
    static std::vector<std::string> fingerprints(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) {
            for (const auto& f : i.fingerprints) {
                if (!f.empty()) out.push_back(f);
            }
        }
        return out;
    }
};

}  // namespace

TEST_F(SharedCacheTest, CACHE002_S01_AnArtifactUploadedByCIIsAHitForADeveloper) {
    server->Start();
    workspace(ci, server->Url());
    workspace(dev, server->Url());
    auto r1 = build(ci, {"gen"}, server->Token(Role::ci));
    ASSERT_EQ(r1.exit_code, 0) << errors(r1) << ci.printed;
    EXPECT_EQ(count(ci.printed, "succeeded gen@linux-amd64-gcc"), 2u) << ci.printed;
    EXPECT_EQ(ci.printed.find("warning"), std::string::npos) << ci.printed;
    // Both uploads finished before the build returned (S04).
    for (const auto& f : fingerprints(r1)) EXPECT_TRUE(holds(f)) << f;

    auto r2 = build(dev, {"gen"}, server->Token(Role::developer));
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << dev.printed;
    EXPECT_EQ(WithoutClientWork(dev.printed).find("succeeded"), std::string::npos) << "no job executes:\n" << dev.printed;
    EXPECT_EQ(dev.printed.find("warning"), std::string::npos) << dev.printed;
    // The requested artifact (count.txt; out.txt isn't needed once its
    // reader hits, ENGINE-004), into the developer's local cache too.
    EXPECT_EQ(read(Join(dev.ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
    std::string countFp = fingerprints(r2).back();
    EXPECT_TRUE(Exists(Join(dev.cache, "artifacts", countFp.substr(0, 2), countFp, "manifest"))) << countFp;
}

TEST_F(SharedCacheTest, CACHE004_S02_ALinkSurvivesTheSharedCache) {
    jolt::testing::HelperOnPath();  // host jolttest
    server->Start();
    for (Machine* m : {&ci, &dev}) {
        workspace(*m, server->Url());
        write(Join(m->ws, "build/rules/links.rules"), R"(host jolttest

rule rootfs {
  use host.jolttest
  job {
    outputs = ["bin/"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}", "bin/busybox=busybox", "bin/sh->busybox"]
  }
  export fs { files = outputs("") }
}
)");
        write(Join(m->ws, "rootfs/jolt.build"), "task rootfs {\n  use rule.rootfs\n}\n");
    }
    auto r1 = build(ci, {"rootfs"}, server->Token(Role::ci));
    ASSERT_EQ(r1.exit_code, 0) << errors(r1) << ci.printed;
    EXPECT_EQ(ci.printed.find("warning"), std::string::npos) << ci.printed;

    auto r2 = build(dev, {"rootfs"}, server->Token(Role::developer));
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << dev.printed;
    EXPECT_EQ(WithoutClientWork(dev.printed).find("succeeded"), std::string::npos) << "downloaded, not run:\n" << dev.printed;
    std::string sh = Join(dev.ws, ".jolt/out/linux-amd64-gcc/rootfs/fs/bin/sh");
    ASSERT_TRUE(IsSymlink(sh)) << sh;
    EXPECT_EQ(Readlink(sh), std::string("busybox"));
    EXPECT_EQ(read(sh), "busybox");
    // In the developer's local cache, as a link too.
    std::string fp = fingerprints(r2).back();
    EXPECT_TRUE(IsSymlink(Join(dev.cache, "artifacts", fp.substr(0, 2), fp, "files/bin/sh"))) << fp;
}

TEST_F(SharedCacheTest, CACHE005_S02_EmptyDirectoriesSurviveTheSharedCache) {
    jolt::testing::HelperOnPath();  // host jolttest
    server->Start();
    for (Machine* m : {&ci, &dev}) {
        workspace(*m, server->Url());
        write(Join(m->ws, "build/rules/dirs.rules"), R"(host jolttest

rule rootfs {
  use host.jolttest
  job {
    outputs = ["bin/", "tmp/", "usr/"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}", "bin/busybox=busybox", "tmp/", "usr/lib/"]
  }
  export fs { files = outputs("") }
}
)");
        write(Join(m->ws, "rootfs/jolt.build"), "task rootfs {\n  use rule.rootfs\n}\n");
    }
    auto r1 = build(ci, {"rootfs"}, server->Token(Role::ci));
    ASSERT_EQ(r1.exit_code, 0) << errors(r1) << ci.printed;
    EXPECT_EQ(ci.printed.find("warning"), std::string::npos) << ci.printed;

    auto r2 = build(dev, {"rootfs"}, server->Token(Role::developer));
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << dev.printed;
    EXPECT_EQ(WithoutClientWork(dev.printed).find("succeeded"), std::string::npos) << "downloaded, not run:\n" << dev.printed;
    std::string fsDir = Join(dev.ws, ".jolt/out/linux-amd64-gcc/rootfs/fs");
    for (const char* d : {"tmp", "usr/lib"}) {
        EXPECT_TRUE(LstatIsDir(Join(fsDir, d))) << d;
        EXPECT_TRUE(IsEmptyDir(Join(fsDir, d))) << d;
    }
    EXPECT_EQ(read(Join(fsDir, "bin/busybox")), "busybox");
    // In the developer's local cache, by their paths.
    std::string fp = fingerprints(r2).back();
    std::string manifest = read(Join(dev.cache, "artifacts", fp.substr(0, 2), fp, "manifest"));
    EXPECT_NE(manifest.find("d tmp\n"), std::string::npos) << manifest;
    EXPECT_NE(manifest.find("d usr/lib\n"), std::string::npos) << manifest;
}

TEST_F(SharedCacheTest, CACHE002_S02_ADevelopersBuildIsNeverUploaded) {
    server->Start();
    workspace(dev, server->Url());
    auto r = build(dev, {"gen"}, server->Token(Role::developer));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << dev.printed;
    EXPECT_EQ(count(dev.printed, "succeeded gen@linux-amd64-gcc"), 2u) << dev.printed;
    EXPECT_EQ(dev.printed.find("warning"), std::string::npos) << dev.printed;
    for (const auto& f : fingerprints(r)) {
        EXPECT_TRUE(Exists(Join(dev.cache, "artifacts", f.substr(0, 2), f, "manifest"))) << f;
        EXPECT_FALSE(holds(f)) << f;
    }
    EXPECT_FALSE(server->Logged("published")) << server->Log();
}

TEST_F(SharedCacheTest, ENGINE007_AForcedBuildIsNeverUploaded) {
    server->Start();
    workspace(ci, server->Url());
    auto r = build(ci, {"gen"}, server->Token(Role::ci), /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << ci.printed;
    EXPECT_FALSE(server->Logged("published")) << server->Log();
}

TEST_F(SharedCacheTest, CACHE002_S10_AnUnreachableSharedCacheCostsSpeedNotTheBuild) {
    // A server that never answers: the timeout is what makes it
    // unreachable, and a short one keeps the test short.
    sharedTimeout = std::chrono::milliseconds(1000);
    jolt::testing::SilentServer silent;
    workspace(ci, silent.Url());
    auto r = build(ci, {"gen"}, "jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampleE");
    ASSERT_EQ(r.exit_code, 0) << errors(r) << ci.printed;
    EXPECT_EQ(count(ci.printed, "warning"), 1u) << ci.printed;
    EXPECT_EQ(count(ci.printed, silent.Url()), 1u) << ci.printed;
    EXPECT_EQ(count(ci.printed, "succeeded gen@linux-amd64-gcc"), 2u) << ci.printed;
}

TEST_F(SharedCacheTest, CACHE002_S12_ARefusedTokenMakesTheSharedCacheUnreachable) {
    std::string token = server->Token(Role::ci);
    server->RevokeAll();
    server->Start();
    workspace(ci, server->Url());
    auto r = build(ci, {"gen"}, token);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << ci.printed;
    EXPECT_EQ(count(ci.printed, "warning"), 1u) << ci.printed;
    EXPECT_EQ(count(ci.printed, server->Url()), 1u) << ci.printed;
    EXPECT_NE(ci.printed.find("refused the token"), std::string::npos) << ci.printed;
    EXPECT_EQ(ci.printed.find(token.substr(5)), std::string::npos) << ci.printed;
    EXPECT_FALSE(server->Logged("published")) << server->Log();
}

TEST_F(SharedCacheTest, CACHE002_S13_AFileCorruptedInTheSharedCachesStorageIsRebuilt) {
    server->Start();
    workspace(ci, server->Url());
    workspace(dev, server->Url());
    auto r1 = build(ci, {"gen"}, server->Token(Role::ci));
    ASSERT_EQ(r1.exit_code, 0) << errors(r1) << ci.printed;
    // Tamper with the stored object of count.txt on the server's disk.
    std::string hex = jolt::ident::Hex(jolt::ident::HashBytes("2\n"));
    std::string obj = Join(base, "server", "storage", "objects", hex.substr(0, 2), hex);
    ASSERT_TRUE(Exists(obj)) << obj;
    Chmod(obj, 0600);
    write(obj, "tampered");
    auto r2 = build(dev, {"gen"}, server->Token(Role::developer));
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << dev.printed;
    // count.txt is built again, from out.txt, which is intact and a hit.
    EXPECT_NE(dev.printed.find("succeeded gen@linux-amd64-gcc job count.txt"), std::string::npos) << dev.printed;
    EXPECT_EQ(WithoutClientWork(dev.printed).find("job out.txt"), std::string::npos) << dev.printed;
    EXPECT_EQ(read(Join(dev.ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
    EXPECT_EQ(dev.printed.find("warning"), std::string::npos) << dev.printed;
}

TEST_F(SharedCacheTest, SEC001_S10_WithoutATokenBuildsStillWorkWithoutTheSharedCache) {
    server->Start();
    workspace(ci, server->Url());
    auto r = build(ci, {"gen"}, std::nullopt);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << ci.printed;
    EXPECT_EQ(count(ci.printed, "warning"), 1u) << ci.printed;
    EXPECT_NE(ci.printed.find("no token is configured"), std::string::npos) << ci.printed;
    EXPECT_EQ(count(ci.printed, "succeeded gen@linux-amd64-gcc"), 2u) << ci.printed;
}

TEST_F(SharedCacheTest, SEC001_S07_JoltTokenWinsOverTheTokenFile) {
    std::string revoked = server->Token(Role::ci);
    server->RevokeAll();
    std::string valid = server->Token(Role::ci);
    server->Start();
    workspace(ci, server->Url());
    std::string file = Join(base, "ci", "config", "jolt", "token");
    write(file, revoked + "\n");
    Chmod(file, 0600);
    auto r = build(ci, {"gen"}, valid, false, file);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << ci.printed;
    EXPECT_EQ(ci.printed.find("warning"), std::string::npos) << ci.printed;
    for (const auto& f : fingerprints(r)) EXPECT_TRUE(holds(f)) << f;
}

TEST_F(SharedCacheTest, SEC001_S08_ATokenFileOthersCanReadIsRefusedNamingTheFile) {
    if (gopp::os::Geteuid() == 0) GTEST_SKIP() << "permissions don't bind root";
    server->Start();
    workspace(ci, server->Url());
    std::string file = Join(base, "ci", "config", "jolt", "token");
    write(file, server->Token(Role::ci) + "\n");
    Chmod(file, 0644);
    auto r = build(ci, {"gen"}, std::nullopt, false, file);
    // Without --remote, only the shared cache goes (open question in
    // traceability.yaml): the build runs without it.
    ASSERT_EQ(r.exit_code, 0) << errors(r) << ci.printed;
    EXPECT_EQ(count(ci.printed, "warning"), 1u) << ci.printed;
    EXPECT_NE(ci.printed.find(file), std::string::npos) << ci.printed;
    EXPECT_NE(ci.printed.find("chmod 600"), std::string::npos) << ci.printed;
    EXPECT_FALSE(server->Logged("published")) << server->Log();
}

TEST_F(SharedCacheTest, SEC001_S04_AServerCertificateOutsideTheOsRootsAndTheWorkspaceCaIsRefused) {
    server->Start();
    workspace(ci, server->Url(), /*ca=*/false);
    auto r = build(ci, {"gen"}, server->Token(Role::ci));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << ci.printed;
    EXPECT_EQ(count(ci.printed, "warning"), 1u) << ci.printed;
    EXPECT_NE(ci.printed.find(server->Url()), std::string::npos) << ci.printed;
    // The handshake failed before any request, so no token was sent.
    EXPECT_FALSE(server->Logged("refused")) << server->Log();
    EXPECT_FALSE(server->Logged("published")) << server->Log();
}

TEST_F(SharedCacheTest, SEC001_S11_ATokenNeverLeaks) {
    const std::string token = "jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampleE";
    server->Start();
    workspace(ci, server->Url());
    auto r = build(ci, {"gen", "bad"}, token);
    EXPECT_EQ(r.exit_code, 1);
    std::string all = ci.printed + errors(r);
    for (const auto& j : r.jobs) all += j.name + j.error;
    for (const auto& f : fingerprints(r)) all += f;
    EXPECT_NE(ci.printed.find("broken"), std::string::npos) << ci.printed;  // the job's output was shown
    EXPECT_EQ(all.find(token), std::string::npos) << all;
    // Nor in any file the build wrote: logs, .jolt/out, the local cache.
    for (const std::string& d : {Join(ci.ws, ".jolt"), ci.cache}) {
        for (const auto& rel : WalkTree(d)) {
            std::string p = Join(d, rel);
            if (!IsRegular(p)) continue;
            EXPECT_EQ(read(p).find(token.substr(5)), std::string::npos) << p;
        }
    }
}

TEST_F(SharedCacheTest, CACHE002_S01_CompilesHitThroughTheSharedCachesIncludeRecords) {
    // IDENT-002: a compile's fingerprint comes from an include record, which
    // the developer's machine finds only in the shared cache.
    server->Start();
    for (Machine* m : {&ci, &dev}) {
        workspace(*m, server->Url());
        write(Join(m->ws, "base/jolt.build"),
              "task base {\n  use rule.cxx.library\n  cxx.sources = [\"base.cpp\"]\n  cxx.headers = [\"base.h\"]\n"
              "  export headers { incpaths = [\".\"] }\n}\n");
        write(Join(m->ws, "base/base.h"), "#pragma once\nint base();\n");
        write(Join(m->ws, "base/base.cpp"), "#include \"base.h\"\nint base() { return 40; }\n");
    }
    auto r1 = build(ci, {"base"}, server->Token(Role::ci));
    ASSERT_EQ(r1.exit_code, 0) << errors(r1) << ci.printed;
    EXPECT_NE(ci.printed.find("cxx.compile"), std::string::npos) << ci.printed;
    auto r2 = build(dev, {"base"}, server->Token(Role::developer));
    ASSERT_EQ(r2.exit_code, 0) << errors(r2) << dev.printed;
    EXPECT_EQ(WithoutClientWork(dev.printed).find("succeeded"), std::string::npos) << "no job executes:\n" << dev.printed;
    EXPECT_EQ(dev.printed.find("warning"), std::string::npos) << dev.printed;
}

// ---- the user's client.conf (DSL-026)

TEST_F(SharedCacheTest, DSL026_S02_ASettingClientConfLeavesOutComesFromJoltWorkspace) {
    server->Start();
    workspace(ci, server->Url());  // its cache and its ca
    std::string conf = Join(base, "xdg", "jolt", "client.conf");
    write(conf, "scheduler { url = \"https://10.200.0.100:9191\" }\n");
    clientConfig = conf;
    verbosity = 1;
    auto r = build(ci, {"gen"}, server->Token(Role::ci));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << ci.printed;
    // The shared cache of jolt.workspace, verified with its ca: the
    // artifacts were uploaded, without a warning.
    EXPECT_EQ(ci.printed.find("warning"), std::string::npos) << ci.printed;
    for (const auto& f : fingerprints(r)) EXPECT_TRUE(holds(f)) << f;
    EXPECT_NE(ci.printed.find("cache " + server->Url() + " from jolt.workspace\n"), std::string::npos) << ci.printed;
    EXPECT_NE(ci.printed.find("ca certs/ca.pem from jolt.workspace\n"), std::string::npos) << ci.printed;
    EXPECT_NE(ci.printed.find("scheduler https://10.200.0.100:9191 from " + conf + "\n"), std::string::npos) << ci.printed;
}

TEST_F(SharedCacheTest, DSL026_S01_ClientConfsCacheAndCaReplaceTheWorkspaces) {
    server->Start();
    // jolt.workspace names another shared cache and no ca: only client.conf's
    // cache, verified with client.conf's CA, can be reached.
    workspace(ci, "https://cache.example:9190", false);
    std::string conf = Join(base, "xdg", "jolt", "client.conf");
    write(Join(Dir(conf), "certs", "jolt-test-ca.pem"), std::string(jolt::testing::certs::Ca1));
    write(conf, "ca = \"certs/jolt-test-ca.pem\"\ncache { url = \"" + server->Url() + "\" }\n");
    clientConfig = conf;
    auto r = build(ci, {"gen"}, server->Token(Role::ci));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << ci.printed;
    EXPECT_EQ(ci.printed.find("warning"), std::string::npos) << ci.printed;
    for (const auto& f : fingerprints(r)) EXPECT_TRUE(holds(f)) << f;
}

// ---- the shared cache when the build stops (ENGINE-003 rule 14)

namespace {

// A TCP proxy in front of the shared cache, which can hold what passes
// through it, or let it through at a rate, as a cache far away would.
class Gate {
public:
    explicit Gate(std::string backend) : st_(std::make_shared<State>()) {
        st_->backend = std::move(backend);
        auto [ln, err] = gopp::net::Listen("tcp", "127.0.0.1:0");
        EXPECT_FALSE(err) << err;
        st_->ln = ln;
        gopp::go([st = st_] {
            for (;;) {
                auto [c, aerr] = st->ln->Accept();
                if (aerr) return;
                auto [b, derr] = gopp::net::Dial("tcp", st->backend);
                if (derr) {
                    c->Close();
                    continue;
                }
                {
                    std::lock_guard g(st->mu);
                    st->conns.push_back(c);
                    st->conns.push_back(b);
                }
                forward(st, c, b);
                forward(st, b, c);
            }
        });
    }
    ~Gate() {
        st_->closed = true;
        st_->ln->Close();
        std::lock_guard g(st_->mu);
        for (auto& c : st_->conns) c->Close();
    }
    Gate(const Gate&) = delete;
    Gate& operator=(const Gate&) = delete;

    std::string Url() const { return "https://" + std::string(st_->ln->Addr()->String().view()); }
    // Nothing passes until Release.
    void Hold() { st_->held = true; }
    void Release() { st_->held = false; }
    // At most this many bytes a second pass, each way; 0 for no limit.
    void Rate(std::size_t bytes) { st_->rate = bytes; }

private:
    struct State {
        std::string backend;
        gopp::ptr<gopp::net::Listener> ln;
        gopp::sync::Mutex mu;
        std::vector<gopp::ptr<gopp::net::Conn>> conns;
        std::atomic<bool> held{false};
        std::atomic<bool> closed{false};
        std::atomic<std::size_t> rate{0};
    };
    static void forward(std::shared_ptr<State> st, gopp::ptr<gopp::net::Conn> from, gopp::ptr<gopp::net::Conn> to) {
        gopp::go([st, from, to] {
            std::vector<gopp::byte> buf(4096);
            for (;;) {
                auto [n, err] = from->Read(buf);
                if (n > 0) {
                    while (st->held && !st->closed) gopp::time::Sleep(10 * gopp::time::Millisecond);
                    if (std::size_t r = st->rate; r > 0) gopp::time::Sleep(gopp::time::Duration(static_cast<std::int64_t>(n) * 1'000'000'000 / static_cast<std::int64_t>(r)));
                    if (to->Write(std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n))).second) break;
                }
                if (err) break;
            }
            to->Close();
            from->Close();
        });
    }
    std::shared_ptr<State> st_;
};

// 1.5 MB that doesn't compress.
std::string bigFile() {
    std::string s(1'500'000, '\0');
    std::uint32_t x = 2463534242u;
    for (auto& c : s) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        c = static_cast<char>(x);
    }
    return s;
}

const char* stopRules = R"(host jolttest

rule slow {
  param seconds: string
  use host.jolttest
  job {
    outputs = ["a.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "--sleep", seconds, "${out}/a.txt", "a"]
  }
  export out { files = outputs(".txt") }
}
rule big {
  param src: path
  use host.jolttest
  job {
    inputs  = [src]
    outputs = ["t.bin"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", src, "${out}/t.bin"]
  }
  export out { files = outputs(".bin") }
}
rule failing {
  use host.jolttest
  job {
    outputs = ["f.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "--sleep", "1", "/nonexistent/f.txt", "f"]
  }
  export out { files = outputs(".txt") }
}
)";

const std::string libJob = "lib@linux-amd64-gcc job a.txt";
const std::string toolJob = "tool@linux-amd64-gcc job t.bin";

}  // namespace

class SharedCacheStopTest : public SharedCacheTest {
protected:
    // lib, whose job writes after seconds, unless it fails; tool, whose
    // job's artifact is 1.5 MB.
    void stopWorkspace(Machine& m, const std::string& url, const std::string& seconds, bool failing = false) {
        workspace(m, url);
        write(Join(m.ws, "build/rules/stop.rules"), stopRules);
        write(Join(m.ws, "lib/jolt.build"), failing ? "task lib {\n  use rule.failing\n}\n" : "task lib {\n  use rule.slow { seconds = \"" + seconds + "\" }\n}\n");
        write(Join(m.ws, "tool/big.bin"), bigFile());
        write(Join(m.ws, "tool/jolt.build"), "task tool {\n  use rule.big { src = \"big.bin\" }\n}\n");
    }
    SessionOptions options(Machine& m, std::vector<std::string> requests, const std::string& token) {
        m.printed.clear();
        SessionOptions o;
        o.cwd = m.ws;
        o.requests = std::move(requests);
        o.cache_dir = m.cache;
        o.token = SessionOptions::TokenSource{token, Join(Dir(m.ws), "no-token-file")};
        o.shared_timeout = sharedTimeout;
        o.stage_after = std::chrono::hours(1);
        // Not the machine's CPUs (ENGINE-005): the timings of these tests
        // mustn't depend on the jobs other processes run meanwhile, which
        // could hold every CPU while lib's job waits for one.
        o.cpu_slots_dir = Join(base, "cpus");
        return o;
    }
    static std::optional<State> stateOf(const SessionResult& r, const std::string& kind, const std::string& name) {
        for (const auto& j : r.jobs) {
            if (j.kind == kind && j.name == name) return j.state;
        }
        return std::nullopt;
    }
    // The build's jobs with their states, for a failure's message.
    static std::string jobsOf(const SessionResult& r) {
        std::string out = "jobs:\n";
        for (const auto& j : r.jobs) out += "  " + j.kind + " " + j.name + ": " + std::string(Name(j.state)) + "\n";
        return out;
    }
    void SetUp() override {
        SharedCacheTest::SetUp();
        if (IsSkipped()) return;
        jolt::testing::HelperOnPath();  // host jolttest
    }
};

TEST_F(SharedCacheStopTest, ENGINE003_S15_AnInterruptCancelsARunningLookupAtOnce) {
    // tool's lookup in the shared cache gets no answer, for the 10 s of
    // CACHE-002's timeout, while lib's command runs: the first interrupt
    // cancels it at once, and lib's job finishes. With --force, which
    // uploads nothing (ENGINE-007), the build ends once lib's job has.
    server->Start();
    Gate gate(server->Addr());
    stopWorkspace(dev, gate.Url(), "2");
    SessionOptions o = options(dev, {"lib", "tool"}, server->Token(Role::ci));
    o.force = true;
    auto interrupts = gopp::make_chan<int>(4);
    o.interrupts = interrupts;
    o.print = [&](const std::string& s) { dev.printed += s; };
    auto libRunning = std::make_shared<std::atomic<bool>>(false);
    auto held = std::make_shared<std::atomic<bool>>(false);
    std::optional<jolt::util::SteadyClock::time_point> sent;
    o.before_lookup = [&, libRunning, held](const std::string& name) {
        if (name != toolJob) return;
        for (int k = 0; k < 200 && !*libRunning; ++k) gopp::time::Sleep(50 * gopp::time::Millisecond);
        gate.Hold();
        *held = true;
    };
    o.status = [&, libRunning, held](const BuildStatus& s) {
        if (s.longest == libJob) *libRunning = true;
        if (sent || !*held) return;
        // Once tool's lookup is waiting for the shared cache.
        gopp::time::Sleep(200 * gopp::time::Millisecond);
        sent = jolt::util::SteadyClock::now();
        interrupts.trySend(1);
    };
    auto r = RunSession(o);
    auto end = jolt::util::SteadyClock::now();
    ASSERT_TRUE(sent) << dev.printed;
    EXPECT_EQ(r.exit_code, 130) << errors(r) << dev.printed;
    EXPECT_EQ(stateOf(r, "lookup", toolJob), State::cancelled) << errors(r) << dev.printed;
    EXPECT_NE(stateOf(r, "job", toolJob), State::succeeded) << dev.printed;
    EXPECT_EQ(stateOf(r, "job", libJob), State::succeeded) << dev.printed;
    EXPECT_NE(dev.printed.find("succeeded " + libJob), std::string::npos) << dev.printed;
    // lib's job had at most 2 s left; the lookup would have taken 10 s more.
    EXPECT_LT(end - *sent, std::chrono::seconds(5)) << std::chrono::duration<double>(end - *sent).count() << " s\n" << dev.printed;
}

TEST_F(SharedCacheStopTest, ENGINE003_S16_AFailureCancelsADownloadFromTheSharedCache) {
    server->Start();
    stopWorkspace(ci, server->Url(), "0");
    auto r1 = build(ci, {"tool"}, server->Token(Role::ci));
    ASSERT_EQ(r1.exit_code, 0) << errors(r1) << ci.printed;

    // The developer's build: lib fails after 1 s, while tool's artifact,
    // a hit, is downloaded at 64 kB/s, which would take 23 s.
    Gate gate(server->Addr());
    stopWorkspace(dev, gate.Url(), "0", true);
    SessionOptions o = options(dev, {"lib", "tool"}, server->Token(Role::developer));
    gopp::sync::Mutex mu;
    std::optional<jolt::util::SteadyClock::time_point> failedAt, cancelledAt;
    const std::string failedLine = "failed lib@linux-amd64-gcc job f.txt";
    const std::string cancelledLine = "cancelled download " + toolJob + " (";
    o.print = [&](const std::string& s) {
        std::lock_guard g(mu);
        dev.printed += s;
        if (!failedAt && s.find(failedLine) != std::string::npos) failedAt = jolt::util::SteadyClock::now();
        if (!cancelledAt && s.find(cancelledLine) != std::string::npos) cancelledAt = jolt::util::SteadyClock::now();
    };
    auto libRunning = std::make_shared<std::atomic<bool>>(false);
    o.before_lookup = [&, libRunning](const std::string& name) {
        if (name != toolJob) return;
        for (int k = 0; k < 200 && !*libRunning; ++k) gopp::time::Sleep(50 * gopp::time::Millisecond);
        gate.Rate(64'000);
    };
    o.status = [libRunning](const BuildStatus& s) {
        if (s.longest.starts_with("lib@")) *libRunning = true;
    };
    auto r = RunSession(o);
    std::lock_guard g(mu);
    EXPECT_EQ(r.exit_code, 1) << errors(r) << dev.printed;
    ASSERT_TRUE(failedAt) << dev.printed;
    ASSERT_TRUE(cancelledAt) << dev.printed;
    EXPECT_LT(*cancelledAt - *failedAt, std::chrono::seconds(1)) << "the download stops within a second\n" << dev.printed;
    EXPECT_EQ(dev.printed.find("succeeded download " + toolJob), std::string::npos) << dev.printed;
    // Nothing of its artifact is placed in the workspace, or kept.
    EXPECT_FALSE(Exists(Join(dev.ws, ".jolt/out/linux-amd64-gcc/tool"))) << dev.printed;
    auto fps = fingerprints(r1);
    ASSERT_FALSE(fps.empty());
    EXPECT_FALSE(Exists(Join(dev.cache, "artifacts", fps.back().substr(0, 2), fps.back()))) << dev.printed;
}

TEST_F(SharedCacheStopTest, ENGINE003_S17_AFirstInterruptLetsASucceededJobsUploadFinish) {
    // tool's job, 1.5 MB, has succeeded and its artifact goes to the shared
    // cache at 500 kB/s, 3 s, while lib's command still runs when the user
    // presses Ctrl-C: the upload finishes.
    server->Start();
    Gate gate(server->Addr());
    stopWorkspace(ci, gate.Url(), "5");
    gate.Rate(500'000);
    SessionOptions o = options(ci, {"lib", "tool"}, server->Token(Role::ci));
    auto interrupts = gopp::make_chan<int>(4);
    o.interrupts = interrupts;
    gopp::sync::Mutex mu;
    bool sent = false;
    // tool's lookup starts only once lib's command runs: an interrupt
    // while lib's lookup still ran would cancel it (rule 14), and lib's job
    // would never be created.
    auto libRunning = std::make_shared<std::atomic<bool>>(false);
    o.before_lookup = [libRunning](const std::string& name) {
        if (name != toolJob) return;
        for (int k = 0; k < 600 && !*libRunning; ++k) gopp::time::Sleep(50 * gopp::time::Millisecond);
    };
    o.status = [libRunning](const BuildStatus& s) {
        if (s.longest == libJob) *libRunning = true;
    };
    // Once tool's job has succeeded: its upload has started.
    o.print = [&](const std::string& s) {
        std::lock_guard g(mu);
        ci.printed += s;
        if (!sent && s.find("succeeded " + toolJob + " (") != std::string::npos) {
            sent = true;
            interrupts.trySend(1);
        }
    };
    auto r = RunSession(o);
    std::lock_guard g(mu);
    ASSERT_TRUE(sent) << ci.printed;
    EXPECT_EQ(stateOf(r, "job", libJob), State::succeeded) << jobsOf(r) << ci.printed;
    EXPECT_EQ(r.exit_code, 130) << errors(r) << ci.printed;
    EXPECT_EQ(stateOf(r, "job", toolJob), State::succeeded) << ci.printed;
    // The upload, still running when the interrupt came, finished.
    const auto interrupted = ci.printed.find("interrupted: waiting for ");
    const auto uploaded = ci.printed.find("succeeded upload " + toolJob + " (");
    ASSERT_NE(interrupted, std::string::npos) << ci.printed;
    ASSERT_NE(uploaded, std::string::npos) << ci.printed;
    EXPECT_LT(interrupted, uploaded) << ci.printed;
    // The shared cache has tool's artifact.
    std::string toolFp;
    for (const auto& i : r.instances) {
        if (i.name.starts_with("tool@")) {
            for (const auto& f : i.fingerprints) {
                if (!f.empty()) toolFp = f;
            }
        }
    }
    ASSERT_FALSE(toolFp.empty());
    EXPECT_TRUE(holds(toolFp));
}
