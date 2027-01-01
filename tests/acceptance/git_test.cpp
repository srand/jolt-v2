// End-to-end tests of rule.git (DOWNLOAD-002): builds that check out
// repositories that git http-backend serves over a local HTTPS server,
// with the test certificate of 127.0.0.1, which git trusts through the
// environment the session gives it. The test repositories are made in a
// temporary directory with the machine's git; nothing reaches the internet.
#include "acceptance/compose.hpp"
#include "download/credentials.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/handler_gate.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"
#include "sec/testcert.hpp"
#include "util/clock.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/io.hpp>
#include <gopp/net.hpp>
#include <gopp/net/http/cgi.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;
namespace certs = jolt::testing::certs;

namespace {

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

std::string hexOf(const std::string& data) {
    auto sum = gopp::sha256::Sum256(data);
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto c : sum) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-arm64-gcc {
  os        = "linux"
  arch      = "arm64"
  toolchain = "gcc"
}
)";

// The content of the LFS object of the test repository with LFS.
const std::string lfsContent = "the large file's content\n";

// What git trusts the tests' own CA with. Windows' git verifies with
// schannel, which refuses a certificate whose revocation it can't check, as
// that of a CA without a revocation list: it uses its OpenSSL instead.
std::vector<std::pair<std::string, std::string>> trusting(const std::string& ca) {
    std::vector<std::pair<std::string, std::string>> env = {{"GIT_SSL_CAINFO", ca}};
#if defined(_WIN32)
    env.insert(env.end(), {{"GIT_CONFIG_COUNT", "1"}, {"GIT_CONFIG_KEY_0", "http.sslBackend"}, {"GIT_CONFIG_VALUE_0", "openssl"}});
#endif
    return env;
}

class GitTest : public ::testing::Test {
protected:
    std::string base, ws, cache, srv, work;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;
    jolt::testing::HandlerGate gate;
    gopp::sync::Mutex mu;
    std::vector<std::string> requests;  // the paths the server was asked for
    std::string superRev, c4Rev, c4Later;
    std::atomic<bool> stall{false}, stalled{false};
    // With a credential (DOWNLOAD-003): the Authorization the server
    // requires, and each request's, and whether a process's command line
    // held the token while git ran.
    std::string requiredAuth, token;
    std::vector<std::string> authSeen;
    std::atomic<bool> tokenOnCommandLine{false};

    void SetUp() override {
#if defined(_WIN32)
        // The tests serve their repositories with git http-backend and feed
        // git through sh; a Windows machine without them can't run these.
        if (gopp::os::exec::LookPath("git").second || gopp::os::exec::LookPath("sh").second)
            GTEST_SKIP() << "Windows: needs git and sh on PATH, for git http-backend and the test repositories";
#endif
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "git-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        srv = Join(base, "srv");
        work = Join(base, "work");
        MkdirAll(Join(base, "home"));
        MkdirAll(srv);
        WriteFile(Join(base, "ca.pem"), certs::Ca1);
        write("jolt.workspace", workspaceText);
        write("build/rules/.keep", "");

        // git http-backend, as CGI, for every path but the LFS objects'.
        auto backend = gopp::make_ptr<gopp::cgi::Handler>();
        backend->Path = gopp::string(Join(trimmed(gitOut(base, {"--exec-path"})), "git-http-backend"));
        backend->Env = {gopp::string("GIT_PROJECT_ROOT=" + srv), gopp::string("GIT_HTTP_EXPORT_ALL=1"), gopp::string("GIT_CONFIG_NOSYSTEM=1"),
                        gopp::string("HOME=" + Join(base, "home"))};
        backend->InheritEnv = {gopp::string("PATH")};
        backend->AllowChunked = true;
        server = gopp::httptest::NewUnstartedServer(gopp::make_ptr<gopp::http::HandlerFunc>([this, backend, gate = gate](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            auto inside = gate.Enter();
            if (!inside) return;
            std::string path = r.URL.Path.str();
            {
                std::lock_guard lock(mu);
                requests.push_back(path);
            }
            // A fetch that gets no answer while stall is set, for at most a
            // minute.
            if (stall.load() && path.ends_with("/git-upload-pack")) {
                stalled.store(true);
                for (int k = 0; k < 1200 && stall.load(); ++k) gopp::time::Sleep(std::chrono::milliseconds(50));
            }
            if (!requiredAuth.empty()) {
                std::string got = r.Header.Get("Authorization").str();
                {
                    std::lock_guard lock(mu);
                    authSeen.push_back(got);
                }
                // Every process's command line, while git waits for this answer.
                if (!token.empty() && commandLinesHold(token)) tokenOnCommandLine.store(true);
                if (got != requiredAuth) {
                    w.Header().Set("WWW-Authenticate", "Basic realm=\"git\"");
                    w.WriteHeader(401);
                    return;
                }
            }
            if (path.ends_with("/info/lfs/objects/batch")) return lfsBatch(w, r);
            if (path.starts_with("/lfs/")) {
                gopp::io::WriteString(w, lfsContent);
                return;
            }
            backend->ServeHTTP(w, r);
        }));
        auto [cert, err] = gopp::tls::X509KeyPair(certs::Leaf1, certs::LeafKey1);
        EXPECT_FALSE(err) << err;
        gopp::tls::Config cfg;
        cfg.Certificates = {cert};
        server->Config.TLSConfig = cfg;
        server->StartTLS();

        // c4core, with two commits, of which the superproject records the first.
        repo("c4core", {{"src/c4.hpp", "// c4core 1\n"}, {"tools/run.sh", "#!/bin/sh\n"}});
        Chmod(Join(work, "c4core/tools/run.sh"), Perm(Join(work, "c4core/tools/run.sh")) | 0100);
        git(Join(work, "c4core"), {"add", "-A"});
        commit("c4core");
        c4Rev = head("c4core");
        write(Join(work, "c4core/src/c4.hpp"), "// c4core 2\n");
        commit("c4core", true);
        c4Later = head("c4core");
        serve("c4core");
        superproject("../c4core.git");
        ryml({});
    }
    void TearDown() override {
        stall.store(false);
        if (server) server->Close();
        gate.Close();
        if (!base.empty()) RemoveAll(base);
    }

    // The environment the test's own git commands run with: no
    // configuration of the machine's, a fixed identity.
    std::vector<std::pair<std::string, std::string>> gitEnv() const {
        std::string path(gopp::os::Getenv("PATH").view());
        return {{"PATH", path.empty() ? std::string("/usr/bin:/bin") : path},
                {"HOME", Join(base, "home")},
                {"GIT_CONFIG_NOSYSTEM", "1"},
                {"GIT_CONFIG_GLOBAL", "/dev/null"},
                {"GIT_AUTHOR_NAME", "Jolt Test"},
                {"GIT_AUTHOR_EMAIL", "test@jolt.invalid"},
                {"GIT_COMMITTER_NAME", "Jolt Test"},
                {"GIT_COMMITTER_EMAIL", "test@jolt.invalid"},
                {"LC_ALL", "C"}};
    }
    std::string gitOut(const std::string& dir, std::vector<std::string> args, const std::string& input = "") {
        std::vector<std::string> argv = {"git"};
        argv.insert(argv.end(), args.begin(), args.end());
        jolt::ident::OutputOptions o;
        o.dir = dir;
        o.env = gitEnv();
        o.only_env = true;
        std::string failed;
        o.failed_output = &failed;
        std::optional<std::string> out;
        if (input.empty()) {
            out = jolt::ident::Output(argv, o);
        } else {
            // Its standard input from a file, redirected by sh.
            std::string in = Join(base, "stdin");
            WriteFile(in, input);
            argv.insert(argv.begin(), {"sh", "-c", "exec \"$0\" \"$@\" < " + in});
            out = jolt::ident::Output(argv, o);
        }
        if (!out) ADD_FAILURE() << "git " << (args.empty() ? "" : args[0]) << " failed: " << failed;
        return out.value_or("");
    }
    void git(const std::string& dir, std::vector<std::string> args) { gitOut(dir, std::move(args)); }

    void write(const std::string& rel, const std::string& text) {
        std::string p = gopp::filepath::IsAbs(rel) ? rel : Join(ws, rel);
        WriteFile(p, rel.ends_with("jolt.workspace") ? jolt::testing::OfThisMachine(text) : text);
    }
    // A work repository with files.
    void repo(const std::string& name, const std::vector<std::pair<std::string, std::string>>& files) {
        RemoveAll(Join(work, name));
        MkdirAll(Join(work, name));
        git(Join(work, name), {"init", "-q", "-b", "main"});
        for (const auto& [p, text] : files) write(Join(work, name, p), text);
    }
    void commit(const std::string& name, bool all = false) {
        if (all) git(Join(work, name), {"add", "-A"});
        git(Join(work, name), {"commit", "-q", "--allow-empty", "-m", "commit"});
    }
    std::string head(const std::string& name) { return trimmed(gitOut(Join(work, name), {"rev-parse", "HEAD"})); }
    // Served as srv/<name>.git, with every commit fetchable by its id, as
    // git hosting services allow.
    void serve(const std::string& name) {
        RemoveAll(Join(srv, name + ".git"));
        git(base, {"clone", "-q", "--bare", Join(work, name), Join(srv, name + ".git")});
        git(Join(srv, name + ".git"), {"config", "uploadpack.allowReachableSHA1InWant", "true"});
    }
    // rapidyaml: files at the top, in src/, docs/ and tools/, an empty-tree
    // free directory, a symbolic link, and the submodule ext/c4core at
    // c4Rev, whose URL in .gitmodules is url.
    void superproject(const std::string& url, const std::string& linkPath = "ext/c4core") {
        repo("rapidyaml", {{"README.md", "rapidyaml\n"},
                           {"src/ryml.hpp", "// ryml\n"},
                           {"ext/README.md", "external\n"},
                           {"docs/guide.md", "guide\n"},
                           {"tools/gen.sh", "#!/bin/sh\n"},
                           {".gitmodules", "[submodule \"c4core\"]\n\tpath = " + linkPath + "\n\turl = " + url + "\n"}});
        Chmod(Join(work, "rapidyaml/tools/gen.sh"), Perm(Join(work, "rapidyaml/tools/gen.sh")) | 0100);
        Symlink("src", Join(work, "rapidyaml/include"));
        git(Join(work, "rapidyaml"), {"add", "-A"});
        git(Join(work, "rapidyaml"), {"update-index", "--add", "--cacheinfo", "160000," + c4Rev + "," + linkPath});
        commit("rapidyaml");
        superRev = head("rapidyaml");
        serve("rapidyaml");
    }
    std::string url(const std::string& name) const { return server->URL.str() + "/" + name + ".git"; }
    // ryml/jolt.build: line 3 sets git.url, line 4 git.rev; more holds other
    // params of rule.git, by short name and value.
    void ryml(std::vector<std::pair<std::string, std::string>> more, const std::string& rev = "") {
        std::vector<std::pair<std::string, std::string>> all = {{"url", "\"" + url("rapidyaml") + "\""}, {"rev", "\"" + (rev.empty() ? superRev : rev) + "\""},
                                                                {"submodules", "true"}};
        for (const auto& m : more) {
            auto it = std::find_if(all.begin(), all.end(), [&](const auto& a) { return a.first == m.first; });
            if (it != all.end()) it->second = m.second;
            else all.push_back(m);
        }
        std::size_t width = 0;
        for (const auto& [k, v] : all) width = std::max(width, k.size());
        std::string text = "task ryml_src {\n  use rule.git\n";
        for (const auto& [k, v] : all) text += "  git." + k + std::string(width - k.size(), ' ') + " = " + v + "\n";
        write("ryml/jolt.build", text + "}\n");
    }
    void lfsBatch(gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        gopp::io::ReadAll(*r.Body);
        std::string oid = hexOf(lfsContent);
        w.Header().Set("Content-Type", "application/vnd.git-lfs+json");
        gopp::io::WriteString(w, std::format(R"({{"transfer":"basic","objects":[{{"oid":"{}","size":{},"authenticated":true,)"
                                             R"("actions":{{"download":{{"href":"{}/lfs/{}"}}}}}}]}})",
                                             oid, lfsContent.size(), server->URL.str(), oid));
    }
    // Whether the command line of a process of the machine holds text.
    static bool commandLinesHold(const std::string& text) {
        for (const auto& name : ReadDirNames("/proc")) {
            if (name.empty() || !std::isdigit(static_cast<unsigned char>(name[0]))) continue;
            auto [data, err] = gopp::os::ReadFile("/proc/" + name + "/cmdline");
            if (!err && std::string_view(gopp::asStringView(data)).find(text) != std::string_view::npos) return true;
        }
        return false;
    }
    // A build with client.conf's credentials and the secrets of env, as
    // JOLT_SECRET_<NAME> in the client's environment (DOWNLOAD-003).
    SessionResult runWithCredentials(std::vector<std::string> req, const std::string& conf, const std::vector<std::pair<std::string, std::string>>& secrets) {
        printed.clear();
        WriteFile(Join(base, "client.conf"), conf);
        WriteFile(Join(base, "machine.conf"), "");
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(req);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        o.git.env = trusting(Join(base, "ca.pem"));
        o.client_config = Join(base, "client.conf");
        o.machine_file = Join(base, "machine.conf");
        std::vector<std::pair<std::string, std::string>> env;
        for (const auto& kv : gopp::os::Environ()) {
            std::string s = kv.str();
            auto eq = s.find('=');
            if (eq == std::string::npos || s.starts_with("JOLT_SECRET_")) continue;
            env.emplace_back(s.substr(0, eq), s.substr(eq + 1));
        }
        env.insert(env.end(), secrets.begin(), secrets.end());
        o.environment = env;
        return RunSession(o);
    }
    SessionResult run(std::vector<std::string> req) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(req);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        o.git.env = trusting(Join(base, "ca.pem"));
        return RunSession(o);
    }
    std::size_t requestCount() {
        std::lock_guard lock(mu);
        return requests.size();
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::size_t executed(const SessionResult& r) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job";
        return n;
    }
    static std::string fingerprint(const SessionResult& r, const std::string& instance) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
                if (i.jobs[k].kind == "git") return i.fingerprints[k];
            }
        }
        return {};
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }
    std::string tree() const { return out("ryml_src/git/tree"); }
    // Every path below dir, relative, sorted.
    static std::vector<std::string> listing(const std::string& dir) {
        std::vector<std::string> out = WalkTree(dir);
        std::sort(out.begin(), out.end());
        return out;
    }
    static bool hasDotGit(const std::string& dir) {
        for (const auto& p : listing(dir)) {
            if (Base(p) == ".git") return true;
        }
        return false;
    }
};

}  // namespace

TEST_F(GitTest, DOWNLOAD002_S01_ARepositoryIsCheckedOutAtThePinnedCommitWithItsSubmodules) {
    auto r = run({"ryml_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(tree(), "README.md")), "rapidyaml\n");
    EXPECT_EQ(readFile(Join(tree(), "src/ryml.hpp")), "// ryml\n");
    // The submodule at the commit the superproject records, not its latest.
    EXPECT_EQ(readFile(Join(tree(), "ext/c4core/src/c4.hpp")), "// c4core 1\n");
    EXPECT_FALSE(hasDotGit(tree())) << ::testing::PrintToString(listing(tree()));
    // Its links and executable flags (CACHE-004).
    ASSERT_TRUE(IsSymlink(Join(tree(), "include")));
    EXPECT_EQ(Readlink(Join(tree(), "include")), std::string("src"));
    EXPECT_NE(Perm(Join(tree(), "tools/gen.sh")) & 0100, 0u);
    EXPECT_NE(Perm(Join(tree(), "ext/c4core/tools/run.sh")) & 0100, 0u);
    EXPECT_EQ(Perm(Join(tree(), "README.md")) & 0100, 0u);
    // Shown like a job that executes commands, named by its repository (ENGINE-006).
    EXPECT_NE(printed.find("succeeded ryml_src@linux-amd64-gcc git rapidyaml"), std::string::npos) << printed;
}

TEST_F(GitTest, ENGINE003_ASecondInterruptStopsAFetchInProgress) {
    // The server doesn't answer git's fetch until the test ends.
    stall.store(true);
    const std::string name = "ryml_src@linux-amd64-gcc git rapidyaml";
    gopp::sync::Mutex printedMu;
    std::optional<jolt::util::SteadyClock::time_point> second, cancelledAt;
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"ryml_src"};
    o.cache_dir = cache;
    o.git.env = trusting(Join(base, "ca.pem"));
    o.print = [&](const std::string& s) {
        std::lock_guard g(printedMu);
        printed += s;
        if (s.find("cancelled " + name + " (") != std::string::npos) cancelledAt = jolt::util::SteadyClock::now();
    };
    auto c = gopp::make_chan<int>(16);
    o.interrupts = c;
    // The first interrupt once the fetch waits for the server, the second
    // 3 statuses later.
    int seen = -1;
    o.status = [&](const BuildStatus&) {
        if (seen < 0) {
            if (!stalled.load()) return;
            seen = 0;
            c.trySend(1);
            return;
        }
        if (++seen != 3) return;
        {
            std::lock_guard g(printedMu);
            second = jolt::util::SteadyClock::now();
        }
        c.trySend(1);
    };
    auto r = RunSession(o);
    auto returned = jolt::util::SteadyClock::now();
    stall.store(false);
    std::lock_guard g(printedMu);
    EXPECT_EQ(r.exit_code, 130) << errors(r) << printed;
    ASSERT_TRUE(second) << printed;
    // The build ends after the second interrupt; measured from that
    // interrupt, not the build's start.
    EXPECT_LT(returned - *second, std::chrono::seconds(30)) << printed;
    ASSERT_TRUE(cancelledAt) << printed;
    EXPECT_LT(*cancelledAt - *second, std::chrono::seconds(1)) << "git is killed at once\n" << printed;
    EXPECT_EQ(printed.find("failed " + name), std::string::npos) << printed;
    EXPECT_TRUE(r.errors.empty()) << errors(r);
    // Nothing of it is published or left staged (CACHE-INV-002).
    EXPECT_TRUE(ReadDirNames(Join(cache, "jobs")).empty());
    EXPECT_FALSE(Exists(tree()));
    SessionOptions io;
    io.cwd = ws;
    io.cache_dir = cache;
    InspectResult in = InspectTask(io, "ryml_src", InspectLevel::debug);
    ASSERT_TRUE(in.inspection && !in.inspection->jobs.empty());
    EXPECT_FALSE(in.inspection->jobs.front().cached);
}

TEST_F(GitTest, DOWNLOAD002_S02_ACheckoutInTheCacheIsntFetchedAgain) {
    ASSERT_EQ(run({"ryml_src"}).exit_code, 0) << printed;
    // Without the server: no network.
    server->Close();
    std::size_t before = requestCount();
    RemoveAll(Join(ws, ".jolt/out"));
    auto r = run({"ryml_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 0u);
    EXPECT_EQ(requestCount(), before);
    EXPECT_EQ(readFile(Join(tree(), "ext/c4core/src/c4.hpp")), "// c4core 1\n");
}

TEST_F(GitTest, DOWNLOAD002_S03_ABranchNameAsRevIsAnEvaluationError) {
    ryml({{"rev", "\"main\""}});
    auto r = run({"ryml_src"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_EQ(executed(r), 0u);
    EXPECT_EQ(requestCount(), 0u);
    std::string e = errors(r);
    for (const char* s : {"ryml/jolt.build:4:", "\"ryml_src\"", "git.rev", "\"main\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(GitTest, DOWNLOAD002_S04_ACommitTheRepositoryDoesntHaveFailsTheJob) {
    const std::string missing = "0000000000000000000000000000000000000001";
    ryml({}, missing);
    auto r = run({"ryml_src"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("ryml_src@linux-amd64-gcc git rapidyaml"), url("rapidyaml"), missing, std::string("fatal:")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(Exists(tree()));
}

TEST_F(GitTest, DOWNLOAD002_S05_DepthAndReferenceDontChangeTheFingerprint) {
    auto first = run({"ryml_src"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    ryml({{"depth", "0"}, {"reference", "\"/srv/mirrors/rapidyaml.git\""}});
    auto r = run({"ryml_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
    EXPECT_EQ(fingerprint(r, "ryml_src@linux-amd64-gcc"), fingerprint(first, "ryml_src@linux-amd64-gcc"));
    EXPECT_FALSE(fingerprint(first, "ryml_src@linux-amd64-gcc").empty());
}

TEST_F(GitTest, DOWNLOAD002_S06_AMissingReferenceRepositoryIsIgnored) {
    ryml({{"reference", "\"/srv/mirrors/none.git\""}});
    auto r = run({"ryml_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(tree(), "src/ryml.hpp")), "// ryml\n");
}

TEST_F(GitTest, DOWNLOAD002_S07_ASparseCheckoutHoldsOnlyTheListedDirectories) {
    ryml({{"sparse", "[\"src\", \"ext\"]"}});
    auto r = run({"ryml_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::vector<std::string> top;
    for (const auto& name : ReadDirNames(tree())) top.push_back(name);
    std::sort(top.begin(), top.end());
    EXPECT_EQ(top, (std::vector<std::string>{"ext", "src"}));
    EXPECT_EQ(readFile(Join(tree(), "src/ryml.hpp")), "// ryml\n");
    EXPECT_EQ(readFile(Join(tree(), "ext/README.md")), "external\n");
    // A submodule inside a listed directory is checked out.
    EXPECT_EQ(readFile(Join(tree(), "ext/c4core/src/c4.hpp")), "// c4core 1\n");
    EXPECT_FALSE(hasDotGit(tree()));
}

TEST_F(GitTest, DOWNLOAD002_S08_ASubmoduleUrlThatIsntHttpsFailsTheJob) {
    superproject("git@git.example:c4core.git");
    ryml({});
    auto r = run({"ryml_src"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("ryml_src@linux-amd64-gcc git rapidyaml"), std::string("\"ext/c4core\""),
                                 std::string("git@git.example:c4core.git")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_FALSE(Exists(tree()));
}

// rule.git provides dir to the later use lines of its task. The later rule
// here stands for rule.cmake { srcdir = src.dir } (CMAKE-001 S26): it
// reads the checkout's directory as its input, as a configure job would.
TEST_F(GitTest, DOWNLOAD002_S09_ALaterRuleOfTheSameTaskBuildsTheCheckout) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("build/rules/configure.rules", R"(host sh

rule configure {
  param srcdir: path
  use host.sh

  job {
    inputs  = [srcdir]
    outputs = ["seen.txt"]
    run     = ["${host.sh}", "-c", "read a < \"$0/src/ryml.hpp\" && read b < \"$0/ext/c4core/src/c4.hpp\" && echo \"$a $b\" > ${out}/seen.txt", srcdir]
  }

  export seen {
    file: path = outputs("seen.txt")[0]
  }
}
)");
    write("ryml/jolt.build", "task ryml {\n  src = use rule.git {\n    url        = \"" + url("rapidyaml") + "\"\n    rev        = \"" + superRev +
                                 "\"\n    submodules = true\n  }\n  use rule.configure { srcdir = src.dir }\n}\n");
    auto r = run({"ryml"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(out("ryml/seen/seen.txt")), "// ryml // c4core 1\n");
    // The git job first, then the job that reads its checkout.
    auto git = printed.find("succeeded ryml@linux-amd64-gcc git rapidyaml"), job = printed.find("succeeded ryml@linux-amd64-gcc job seen.txt");
    ASSERT_NE(git, std::string::npos) << printed;
    ASSERT_NE(job, std::string::npos) << printed;
    EXPECT_LT(git, job);
}

// Without a result, the checkout is provided as git.dir in task scope
// (DSL-008), which a later use block reads.
TEST_F(GitTest, DOWNLOAD002_S09_WithoutAResultTheCheckoutIsGitDir) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("build/rules/after.rules", R"(host sh

rule after {
  param srcdir: path
  use host.sh

  job {
    inputs  = [srcdir]
    outputs = ["seen.txt"]
    run     = ["${host.sh}", "-c", "read a < \"$0/src/ryml.hpp\" && echo \"$a\" > ${out}/seen.txt", srcdir]
  }

  export seen {
    file: path = outputs("seen.txt")[0]
  }
}
)");
    write("ryml/jolt.build", "task ryml {\n  use rule.git {\n    url = \"" + url("rapidyaml") + "\"\n    rev = \"" + superRev + "\"\n  }\n  use rule.after { srcdir = git.dir }\n}\n");
    auto r = run({"ryml"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(out("ryml/seen/seen.txt")), "// ryml\n");
}

// DSL-008-S51, git: rule.patch, a later use line of the same task, reads
// src.dir, the checkout of rule.git, as its input: its job waits for the
// git job, and runs again when the checkout changes.
TEST_F(GitTest, DSL008_S51_GitDirFeedsALaterRuleOfTheSameTask) {
    write("ryml/patches/ryml.patch", "--- a/src/ryml.hpp\n+++ b/src/ryml.hpp\n@@ -1 +1 @@\n-// ryml\n+// ryml patched\n");
    auto task = [this](const std::string& rev) {
        write("ryml/jolt.build", "task ryml {\n  src = use rule.git {\n    url = \"" + url("rapidyaml") + "\"\n    rev = \"" + rev +
                                     "\"\n  }\n  use rule.patch {\n    dir     = src.dir\n    patches = [\"patches/ryml.patch\"]\n  }\n}\n");
    };
    task(superRev);
    auto r = run({"ryml"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "ryml@linux-amd64-gcc";
    auto git = DeclaredJobs(r, inst, "git"), patch = DeclaredJobs(r, inst, "patch");
    ASSERT_EQ(git.size(), 1u);
    ASSERT_EQ(patch.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*patch[0], *git[0]));
    EXPECT_TRUE(RanBefore(r, inst + " git", inst + " patch")) << printed;
    const std::string patched = out("ryml/patched/tree");
    EXPECT_EQ(readFile(Join(patched, "src/ryml.hpp")), "// ryml patched\n");
    EXPECT_EQ(readFile(Join(patched, "README.md")), "rapidyaml\n");
    ASSERT_TRUE(IsSymlink(Join(patched, "include")));
    r = run({"ryml"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(executed(r), 0u);
    // Another commit: both jobs run again, and the patch reads its checkout.
    write(Join(work, "rapidyaml/README.md"), "rapidyaml 2\n");
    commit("rapidyaml", true);
    serve("rapidyaml");
    task(head("rapidyaml"));
    r = run({"ryml"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 2u);
    EXPECT_EQ(readFile(Join(patched, "README.md")), "rapidyaml 2\n");
    EXPECT_EQ(readFile(Join(patched, "src/ryml.hpp")), "// ryml patched\n");
}

TEST_F(GitTest, DOWNLOAD002_WithoutSubmodulesTheirDirectoriesStayEmpty) {
    ryml({{"submodules", "false"}});
    auto r = run({"ryml_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsDir(Join(tree(), "ext/c4core")));
    EXPECT_TRUE(IsEmptyDir(Join(tree(), "ext/c4core")));  // CACHE-005
    std::lock_guard lock(mu);
    for (const auto& p : requests) EXPECT_EQ(p.find("c4core"), std::string::npos) << p;
}

TEST_F(GitTest, DOWNLOAD002_AFullHistoryAndAnExistingReferenceCheckOutTheSameTree) {
    ryml({{"depth", "0"}, {"reference", "\"" + Join(srv, "rapidyaml.git") + "\""}});
    auto r = run({"ryml_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(tree(), "ext/c4core/src/c4.hpp")), "// c4core 1\n");
    EXPECT_FALSE(hasDotGit(tree()));
}

TEST_F(GitTest, DOWNLOAD002_OneCheckoutServesEveryConfiguration) {
    auto amd = run({"ryml_src@linux-amd64-gcc"});
    ASSERT_EQ(amd.exit_code, 0) << errors(amd);
    std::size_t before = requestCount();
    auto arm = run({"ryml_src@linux-arm64-gcc"});
    ASSERT_EQ(arm.exit_code, 0) << errors(arm);
    EXPECT_EQ(executed(arm), 0u);
    EXPECT_EQ(requestCount(), before);
    EXPECT_EQ(fingerprint(arm, "ryml_src@linux-arm64-gcc"), fingerprint(amd, "ryml_src@linux-amd64-gcc"));
}

// Two configurations in one build: the second job waits for the first, and
// sends as many requests as one alone.
TEST_F(GitTest, DOWNLOAD002_Rule6_OneCheckoutServesTwoConfigurationsOfABuild) {
    auto one = run({"ryml_src@linux-amd64-gcc"});
    ASSERT_EQ(one.exit_code, 0) << errors(one);
    const std::size_t alone = requestCount();
    ASSERT_GT(alone, 0u);
    cache = Join(base, "cache2");
    auto both = run({"ryml_src@linux-amd64-gcc", "ryml_src@linux-arm64-gcc"});
    ASSERT_EQ(both.exit_code, 0) << errors(both) << printed;
    EXPECT_EQ(requestCount(), 2 * alone) << printed;
}

// The machine's git configuration doesn't reach the checkout: neither a
// user configuration that rewrites URLs or runs hooks, nor GIT_*
// variables of the environment.
TEST_F(GitTest, DOWNLOAD002_TheMachinesGitConfigurationIsIgnored) {
    std::string hooks = Join(base, "hooks"), marker = Join(base, "hooked");
    write(Join(hooks, "post-checkout"), "#!/bin/sh\ntouch " + marker + "\n");
    Chmod(Join(hooks, "post-checkout"), 0700);
    std::string cfg = "[url \"https://127.0.0.1:1/\"]\n\tinsteadOf = " + server->URL.str() + "/\n[core]\n\thooksPath = " + hooks +
                      "\n[credential]\n\thelper = store\n";
    write(Join(base, "evil.gitconfig"), cfg);
    struct Env {
        std::vector<std::pair<std::string, std::optional<std::string>>> saved;
        void set(const char* k, const std::string& v) {
            auto [old, ok] = gopp::os::LookupEnv(k);
            saved.emplace_back(k, ok ? std::optional<std::string>(old.view()) : std::nullopt);
            gopp::os::Setenv(k, v);
        }
        ~Env() {
            for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
                if (it->second) gopp::os::Setenv(it->first, *it->second);
                else gopp::os::Unsetenv(it->first);
            }
        }
    } env;
    env.set("GIT_CONFIG_GLOBAL", Join(base, "evil.gitconfig"));
    env.set("GIT_CONFIG_SYSTEM", Join(base, "evil.gitconfig"));
    env.set("GIT_CONFIG_PARAMETERS", "'core.hookspath'='" + hooks + "'");
    env.set("GIT_DIR", Join(base, "nowhere"));
    env.set("GIT_ALTERNATE_OBJECT_DIRECTORIES", Join(base, "nowhere"));
    auto r = run({"ryml_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(Exists(marker));
    EXPECT_EQ(readFile(Join(tree(), "ext/c4core/src/c4.hpp")), "// c4core 1\n");
}

// Security: a url that holds a password is an evaluation error that
// doesn't show the password.
TEST_F(GitTest, DOWNLOAD002_AUrlWithCredentialsIsAnEvaluationError) {
    std::string withUser = server->URL.str();
    withUser.insert(std::string("https://").size(), "ci:s3cret@");
    ryml({{"url", "\"" + withUser + "/rapidyaml.git\""}});
    auto r = run({"ryml_src"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_EQ(executed(r), 0u);
    EXPECT_EQ(requestCount(), 0u);
    std::string e = errors(r);
    for (const char* s : {"ryml/jolt.build:3:", "\"ryml_src\"", "git.url", "user name or password"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(e.find("s3cret"), std::string::npos) << e;
    EXPECT_EQ(printed.find("s3cret"), std::string::npos) << printed;
}

TEST_F(GitTest, DOWNLOAD002_AnHttpUrlIsAnEvaluationError) {
    ryml({{"url", "\"http://git.example/rapidyaml.git\""}});
    auto r = run({"ryml_src"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"ryml/jolt.build:3:", "\"ryml_src\"", "git.url", "https://"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// Security: a submodule URL with credentials, or that isn't https://, as
// file:// to read the machine's repositories, fails the job.
TEST_F(GitTest, DOWNLOAD002_ASubmoduleUrlWithCredentialsOrAnotherSchemeFailsTheJob) {
    for (const std::string& u : std::vector<std::string>{"https://ci:s3cret@127.0.0.1/c4core.git", "file://" + Join(srv, "c4core.git"), Join(srv, "c4core.git")}) {
        superproject(u);
        ryml({});
        auto r = run({"ryml_src"});
        EXPECT_EQ(r.exit_code, 1) << u;
        std::string e = errors(r);
        EXPECT_NE(e.find("\"ext/c4core\""), std::string::npos) << e;
        EXPECT_EQ(e.find("s3cret"), std::string::npos) << e;
        EXPECT_FALSE(Exists(tree()));
    }
}

// Security: a superproject whose tree records a submodule at "..", which
// would check it out beside the checkout, fails the job, and nothing is
// written outside it.
TEST_F(GitTest, DOWNLOAD002_ASubmodulePathThatLeavesTheTreeFailsTheJob) {
    std::string mk = gitOut(Join(work, "rapidyaml"), {"mktree"}, "160000 commit " + c4Rev + "\t..\n100644 blob " +
                                                             trimmed(gitOut(Join(work, "rapidyaml"), {"hash-object", "-w", ".gitmodules"})) + "\t.gitmodules\n");
    std::string evil = trimmed(gitOut(Join(work, "rapidyaml"), {"commit-tree", trimmed(mk), "-m", "evil"}));
    git(Join(work, "rapidyaml"), {"update-ref", "refs/heads/evil", evil});
    RemoveAll(Join(srv, "rapidyaml.git"));
    serve("rapidyaml");
    ryml({}, evil);
    auto before = listing(Join(base, "cache", "jobs"));
    auto r = run({"ryml_src"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("ryml_src@linux-amd64-gcc git rapidyaml"), std::string::npos) << e;
    EXPECT_NE(e.find(".."), std::string::npos) << e;
    EXPECT_FALSE(Exists(tree()));
    // Nothing beside the job's directories in the cache's jobs directory.
    EXPECT_EQ(listing(Join(base, "cache", "jobs")), before);
}

TEST_F(GitTest, DOWNLOAD002_LfsObjectsAreFetchedOnlyWithLfs) {
    if (!jolt::ident::Output({"git-lfs", "version"})) GTEST_SKIP() << "git-lfs isn't on PATH: the LFS checkout can't be tested on this machine";
    std::string pointer = "version https://git-lfs.github.com/spec/v1\noid sha256:" + hexOf(lfsContent) + "\nsize " + std::to_string(lfsContent.size()) + "\n";
    repo("rapidyaml", {{"README.md", "rapidyaml\n"}, {".gitattributes", "*.bin filter=lfs diff=lfs merge=lfs -text\n"}, {"data/big.bin", pointer}});
    git(Join(work, "rapidyaml"), {"add", "-A"});
    commit("rapidyaml");
    superRev = head("rapidyaml");
    serve("rapidyaml");
    ryml({{"submodules", "false"}});
    auto plain = run({"ryml_src"});
    ASSERT_EQ(plain.exit_code, 0) << errors(plain) << printed;
    EXPECT_EQ(readFile(Join(tree(), "data/big.bin")), pointer);
    ryml({{"submodules", "false"}, {"lfs", "true"}});
    auto r = run({"ryml_src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(tree(), "data/big.bin")), lfsContent);
    EXPECT_NE(fingerprint(r, "ryml_src@linux-amd64-gcc"), fingerprint(plain, "ryml_src@linux-amd64-gcc"));
    EXPECT_FALSE(hasDotGit(tree()));
}

// DOWNLOAD-003: a private repository and its submodule, on the same host,
// are checked out with the host's basic credential, which reaches git only
// through its environment.
TEST_F(GitTest, DOWNLOAD003_S02_APrivateGitRepositoryIsCheckedOutOverHttps) {
    token = "s3cr3t-git";
    const std::string basic = "Basic " + gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view("ci:" + token))).str();
    requiredAuth = basic;
    const std::string host = server->URL.str().substr(std::string("https://").size());
    const std::string conf = "credentials {\n  \"" + host + "\" {\n    kind     = \"basic\"\n    secret   = \"git_token\"\n    username = \"ci\"\n  }\n}\n";
    auto r = runWithCredentials({"ryml_src"}, conf, {{"JOLT_SECRET_GIT_TOKEN", token}});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(tree(), "README.md")), "rapidyaml\n");
    EXPECT_EQ(readFile(Join(tree(), "ext/c4core/src/c4.hpp")), "// c4core 1\n");
    {
        std::lock_guard lock(mu);
        ASSERT_FALSE(authSeen.empty());
        for (const auto& a : authSeen) EXPECT_EQ(a, basic);
    }
    // On no command line, and in no file of the build.
    EXPECT_FALSE(tokenOnCommandLine.load());
    for (const std::string& dir : {cache, Join(ws, ".jolt")}) {
        for (const auto& rel : WalkTree(dir)) {
            if (!IsRegular(Join(dir, rel))) continue;
            std::string text = readFile(Join(dir, rel));
            EXPECT_EQ(text.find(token), std::string::npos) << rel;
            EXPECT_EQ(text.find(basic.substr(6)), std::string::npos) << rel;
        }
    }
    EXPECT_EQ(printed.find(token), std::string::npos);
}

// Without an entry, the 401 says how to fix it (DOWNLOAD-003 S06).
TEST_F(GitTest, DOWNLOAD003_S06_ARefusedCheckoutSaysHowToFixIt) {
    requiredAuth = "Basic nothing-the-client-has";
    auto r = runWithCredentials({"ryml_src"}, "", {});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    const std::string host = server->URL.str().substr(std::string("https://").size());
    for (const std::string& s : {std::string("ryml_src@linux-amd64-gcc git rapidyaml"), host, std::string("401"),
                                 std::string("credentials block of client.conf or worker.conf")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

// An ssh URL whose host has no ssh entry fails the job, naming the host
// (DOWNLOAD-003 rule 3).
TEST_F(GitTest, DOWNLOAD003_Rule3_AnSshUrlWithoutAnSshEntryFailsTheJob) {
    ryml({{"url", "\"git@git.example.com:team/rapidyaml.git\""}, {"submodules", "false"}});
    auto r = runWithCredentials({"ryml_src"}, "", {});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"ryml_src@linux-amd64-gcc git", "git.example.com", "no ssh entry"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// DOWNLOAD-003 S10: user information in a recipe's git url.
TEST_F(GitTest, DOWNLOAD003_S10_CredentialsInARecipeAreRefused) {
    ryml({{"url", "\"https://ci:hunter2@git.example.com/team/lib.git\""}});
    auto r = run({"ryml_src"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_EQ(executed(r), 0u);
    std::string e = errors(r);
    for (const char* s : {"ryml/jolt.build:3:", "\"ryml_src\"", "git.example.com"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(e.find("hunter2"), std::string::npos) << e;
    EXPECT_EQ(printed.find("hunter2"), std::string::npos) << printed;
}

namespace {

// A local sshd of this user, on its own port, with a host key and a user
// key made by ssh-keygen, that serves the test's repositories over ssh
// (DOWNLOAD-003 rule 3). Skipped where the machine has no OpenSSH.
struct SshServer {
    std::string dir, port, user, hostPub, userKey, sshd;
    gopp::ptr<gopp::os::exec::Cmd> cmd;
    std::string skip;  // why it can't run

    static std::optional<std::string> find(const std::string& name, const std::vector<std::string>& more = {}) {
        if (auto [p, err] = gopp::os::exec::LookPath(name); !err) return p.str();
        for (const auto& m : more) {
            if (IsRegular(m)) return m;
        }
        return std::nullopt;
    }
    static std::string keygen(const std::string& file) {
        jolt::ident::OutputOptions o;
        std::string failed;
        o.failed_output = &failed;
        auto out = jolt::ident::Output({"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "", "-f", file}, o);
        if (!out) return "ssh-keygen failed: " + failed;
        return {};
    }
    void Start(const std::string& base) {
        auto d = find("sshd", {"/usr/sbin/sshd", "/usr/local/sbin/sshd"});
        if (!d || !find("ssh") || !find("ssh-keygen")) {
            skip = "needs OpenSSH's ssh, ssh-keygen and sshd";
            return;
        }
        sshd = *d;
        user = std::string(gopp::os::Getenv("USER").view());
        if (user.empty()) user = std::string(gopp::os::Getenv("LOGNAME").view());
        if (user.empty()) {
            skip = "needs USER";
            return;
        }
        dir = Join(base, "sshd");
        MkdirAll(dir);
        Chmod(dir, 0700);
        for (const char* k : {"host", "user", "other"}) {
            if (auto e = keygen(Join(dir, k)); !e.empty()) {
                skip = e;
                return;
            }
        }
        hostPub = ReadFile(Join(dir, "host.pub"));
        while (!hostPub.empty() && (hostPub.back() == '\n' || hostPub.back() == ' ')) hostPub.pop_back();
        userKey = ReadFile(Join(dir, "user"));
        WriteFile(Join(dir, "authorized_keys"), ReadFile(Join(dir, "user.pub")));
        auto [ln, err] = gopp::net::Listen("tcp", "127.0.0.1:0");
        std::string addr(ln->Addr()->String().view());
        ln->Close();
        port = addr.substr(addr.rfind(':') + 1);
        WriteFile(Join(dir, "sshd_config"), "Port " + port + "\nListenAddress 127.0.0.1\nHostKey " + Join(dir, "host") + "\nAuthorizedKeysFile " +
                                               Join(dir, "authorized_keys") + "\nPidFile " + Join(dir, "sshd.pid") +
                                               "\nUsePAM no\nStrictModes no\nPasswordAuthentication no\nKbdInteractiveAuthentication no\n");
        cmd = gopp::os::exec::Command(sshd, "-D", "-e", "-f", Join(dir, "sshd_config"));
        auto [logf, lerr] = gopp::os::Create(Join(dir, "sshd.log"));
        cmd->Stdout = logf;
        cmd->Stderr = logf;
        if (auto serr = cmd->Start()) {
            skip = "sshd doesn't start: " + serr.Error().str();
            cmd = nullptr;
            return;
        }
        for (int k = 0; k < 100; ++k) {
            if (auto [c, derr] = gopp::net::Dial("tcp", addr); !derr) {
                c->Close();
                return;
            }
            gopp::time::Sleep(std::chrono::milliseconds(50));
        }
        skip = "sshd doesn't listen: " + ReadFile(Join(dir, "sshd.log"));
    }
    void Stop() {
        if (!cmd) return;
        (void)cmd->Process->Kill();
        (void)cmd->Wait();
        cmd = nullptr;
    }
    // A host key line, "<type> <base64>", of the file.
    std::string keyOf(const std::string& pub) const {
        std::string k = ReadFile(Join(dir, pub));
        return k.substr(0, k.find(' ', k.find(' ') + 1));
    }
    // client.conf with an ssh entry for the server with host key key.
    std::string conf(const std::string& key) const {
        return "credentials {\n  \"127.0.0.1:" + port + "\" {\n    kind     = \"ssh\"\n    secret   = \"deploy_key\"\n    username = \"" + user +
               "\"\n    host_key = \"" + key + "\"\n  }\n}\n";
    }
};

}  // namespace

TEST_F(GitTest, DOWNLOAD003_S03_AGitRepositoryIsCheckedOutOverSshWithAPinnedHostKey) {
    SshServer ssh;
    ssh.Start(base);
    if (!ssh.skip.empty()) GTEST_SKIP() << ssh.skip;
    struct Stop {
        SshServer& s;
        ~Stop() { s.Stop(); }
    } stop{ssh};
    // The superproject and its submodule, whose relative URL resolves to
    // the same ssh host.
    ryml({{"url", "\"ssh://127.0.0.1:" + ssh.port + Join(srv, "rapidyaml.git") + "\""}});
    auto r = runWithCredentials({"ryml_src"}, ssh.conf(ssh.keyOf("host.pub")), {{"JOLT_SECRET_DEPLOY_KEY", ssh.userKey}});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << ReadFile(Join(ssh.dir, "sshd.log"));
    EXPECT_EQ(readFile(Join(tree(), "README.md")), "rapidyaml\n");
    EXPECT_EQ(readFile(Join(tree(), "ext/c4core/src/c4.hpp")), "// c4core 1\n");
    // The key is in no file of the build or the cache, nor in the output.
    const std::string body = ssh.userKey.substr(ssh.userKey.find('\n') + 1, 40);
    for (const std::string& dir : {cache, Join(ws, ".jolt")}) {
        for (const auto& rel : WalkTree(dir)) {
            if (IsRegular(Join(dir, rel))) {
                EXPECT_EQ(readFile(Join(dir, rel)).find(body), std::string::npos) << rel;
            }
        }
    }
    EXPECT_EQ(printed.find(body), std::string::npos);
}

TEST_F(GitTest, DOWNLOAD003_S04_AHostPresentingAnotherKeyIsRefused) {
    SshServer ssh;
    ssh.Start(base);
    if (!ssh.skip.empty()) GTEST_SKIP() << ssh.skip;
    struct Stop {
        SshServer& s;
        ~Stop() { s.Stop(); }
    } stop{ssh};
    ryml({{"url", "\"ssh://127.0.0.1:" + ssh.port + Join(srv, "rapidyaml.git") + "\""}, {"submodules", "false"}});
    const std::string pinned = ssh.keyOf("other.pub");
    auto r = runWithCredentials({"ryml_src"}, ssh.conf(pinned), {{"JOLT_SECRET_DEPLOY_KEY", ssh.userKey}});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    auto fp = jolt::download::HostKeyFingerprint(ssh.keyOf("host.pub")), pinnedFp = jolt::download::HostKeyFingerprint(pinned);
    ASSERT_TRUE(fp && pinnedFp);
    for (const std::string& s : {std::string("127.0.0.1:") + ssh.port, *fp, *pinnedFp}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_FALSE(Exists(tree()));
}

// A key with a passphrase fails the job naming the host and the reason.
TEST_F(GitTest, DOWNLOAD003_Rule3_AKeyWithAPassphraseFailsTheJob) {
    if (!SshServer::find("ssh-keygen")) GTEST_SKIP() << "needs ssh-keygen";
    MkdirAll(Join(base, "keys"));
    jolt::ident::OutputOptions o;
    ASSERT_TRUE(jolt::ident::Output({"ssh-keygen", "-q", "-t", "ed25519", "-N", "a passphrase", "-f", Join(base, "keys", "k")}, o).has_value());
    ryml({{"url", "\"ssh://127.0.0.1:2222/srv/rapidyaml.git\""}, {"submodules", "false"}});
    std::string conf = "credentials {\n  \"127.0.0.1:2222\" {\n    kind     = \"ssh\"\n    secret   = \"deploy_key\"\n    host_key = \"" +
                       std::string(ReadFile(Join(base, "keys", "k.pub"))).substr(0, ReadFile(Join(base, "keys", "k.pub")).rfind(' ')) + "\"\n  }\n}\n";
    auto r = runWithCredentials({"ryml_src"}, conf, {{"JOLT_SECRET_DEPLOY_KEY", ReadFile(Join(base, "keys", "k"))}});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"127.0.0.1:2222", "passphrase"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}
