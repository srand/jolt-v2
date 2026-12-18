// End-to-end tests of the credentials of the downloads Jolt performs
// (DOWNLOAD-003) with rule.http.get, go.modules and rust.crates: builds
// whose client.conf maps the local HTTPS servers' host:port to secrets of
// the client's environment. Nothing reaches the internet.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <format>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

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

// A gzip-compressed tar of files, as a .crate is.
std::string tarGz(const std::vector<std::pair<std::string, std::string>>& files) {
    namespace tar = gopp::tar;
    auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto zw = gopp::gzip::NewWriter(buf);
    auto tw = tar::NewWriter(zw);
    for (const auto& [name, text] : files) {
        tar::Header h;
        h.Name = gopp::string(name);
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

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

const std::string token = "s3cr3t-npm";  // the sentinel: it must appear nowhere

// A request a server received.
struct Received {
    std::string server, path, authorization;
};

class CredentialsTest : public ::testing::Test {
protected:
    std::string base, ws, cache, printed;
    gopp::ptr<gopp::httptest::Server> registry, cdn;
    gopp::sync::Mutex mu;
    std::vector<Received> received;
    std::string payload = "the private file\n";
    std::string required = "Bearer " + token;  // what the registry accepts
    std::vector<std::pair<std::string, std::string>> env;
    std::map<std::string, std::string> registryFiles;  // other paths the registry serves, with the token

    // A handler that records each request and answers with answer.
    gopp::ptr<gopp::http::HandlerFunc> handler(const std::string& name, std::function<void(gopp::http::ResponseWriter&, gopp::http::Request&)> answer) {
        return gopp::make_ptr<gopp::http::HandlerFunc>([this, name, answer](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            {
                std::lock_guard lock(mu);
                received.push_back(Received{name, r.URL.Path.str(), r.Header.Get("Authorization").str()});
            }
            answer(w, r);
        });
    }

    void SetUp() override {
        registry = gopp::httptest::NewTLSServer(handler("registry", [this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            std::string path = r.URL.Path.str();
            if (path == "/redirect/a.txt") {
                w.Header().Set("Location", gopp::string(cdn->URL.str() + "/a.txt"));
                w.WriteHeader(302);
                return;
            }
            if (r.Header.Get("Authorization").str() != required) {
                w.WriteHeader(401);
                return;
            }
            if (path == "/files/a.txt") {
                gopp::io::WriteString(w, payload);
                return;
            }
            std::string body;
            {
                std::lock_guard lock(mu);
                auto it = registryFiles.find(path);
                if (it == registryFiles.end()) {
                    w.WriteHeader(404);
                    return;
                }
                body = it->second;
            }
            gopp::io::WriteString(w, body);
        }));
        cdn = gopp::httptest::NewTLSServer(handler("cdn", [this](gopp::http::ResponseWriter& w, gopp::http::Request&) { gopp::io::WriteString(w, payload); }));
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "credentials-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspaceText);
        write("build/rules/.keep", "");
        WriteFile(Join(base, "machine.conf"), "");
        clientConf(hostOf(registry));
        // The client's environment: this process's, without secrets, and
        // with npm_token.
        for (const auto& kv : gopp::os::Environ()) {
            std::string s = kv.str();
            auto eq = s.find('=');
            if (eq == std::string::npos || s.starts_with("JOLT_SECRET_")) continue;
            env.emplace_back(s.substr(0, eq), s.substr(eq + 1));
        }
        env.emplace_back("JOLT_SECRET_NPM_TOKEN", token);
        fileTask(registry->URL.str() + "/files/a.txt");
    }
    void TearDown() override {
        if (registry) registry->Close();
        if (cdn) cdn->Close();
        if (!base.empty()) RemoveAll(base);
    }

    static std::string hostOf(const gopp::ptr<gopp::httptest::Server>& s) { return s->URL.str().substr(std::string("https://").size()); }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // client.conf with a bearer entry for host and the secret npm_token.
    void clientConf(const std::string& host, const std::string& kind = "bearer") {
        WriteFile(Join(base, "client.conf"), "credentials {\n  \"" + host + "\" {\n    kind   = \"" + kind + "\"\n    secret = \"npm_token\"\n  }\n}\n");
    }
    // files/jolt.build: rule.http.get of url, kept as a file; line 3 sets http.url.
    void fileTask(const std::string& url) {
        write("files/jolt.build", "task files {\n  use rule.http.get\n  http.url      = \"" + url + "\"\n  http.sha256   = \"" + hexOf(payload) +
                                      "\"\n  http.extract  = false\n  http.filename = \"a.txt\"\n}\n");
    }
    // app.crates in the root's jolt.build: a rust.crates job of the root's
    // Cargo.lock.
    // The configuration names the rust toolchain, which rust.crates jobs
    // need; false (and the test skips) without rustc on PATH.
    bool cratesTask() {
        if (gopp::os::exec::LookPath("rustc").second || gopp::os::exec::LookPath("cargo").second) return false;
        std::string w = workspaceText;
        w.replace(w.find("toolchain = \"gcc\""), 17, "toolchain = [\"gcc\", \"rust\"]");
        write("jolt.workspace", w);
        write("build/rules/fetch.rules", "rule fetchcrates {\n  param workspace: path\n\n  job rust.crates {\n    workspace = workspace\n  }\n\n  export crates {\n    dir: path = outputs(\"crates/\")[0]\n  }\n}\n");
        write("jolt.build", "task app.crates {\n  use rule.fetchcrates { workspace = \".\" }\n}\n");
        return true;
    }
    SessionOptions options(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.machine_file = Join(base, "machine.conf");
        o.client_config = Join(base, "client.conf");
        o.environment = env;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = registry->Client().Transport;
        o.http.waits = {};
        return o;
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        return RunSession(options(std::move(requests)));
    }
    std::vector<Received> requestsTo(const std::string& server) {
        std::lock_guard lock(mu);
        std::vector<Received> out;
        for (const auto& r : received) {
            if (r.server == server) out.push_back(r);
        }
        return out;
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
    static std::string fingerprint(const SessionResult& r, const std::string& instance, const std::string& kind) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
                if (i.jobs[k].kind == kind) return i.fingerprints[k];
            }
        }
        return {};
    }
    // Every file below dir whose content holds text.
    static std::vector<std::string> filesHolding(const std::string& dir, const std::string& text) {
        std::vector<std::string> out;
        for (const auto& rel : WalkTree(dir)) {
            std::string p = Join(dir, rel);
            if (!IsRegular(p)) continue;
            if (ReadFile(p).find(text) != std::string::npos) out.push_back(rel);
        }
        return out;
    }
};

}  // namespace

TEST_F(CredentialsTest, DOWNLOAD003_Rule2_AnHttpDownloadSendsItsHostsBearerToken) {
    auto r = run({"files"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto got = requestsTo("registry");
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].authorization, "Bearer " + token);
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/files/download/file/a.txt")), payload);
}

TEST_F(CredentialsTest, DOWNLOAD003_Rule2_ABasicEntrySendsTheUsernameAndTheValue) {
    WriteFile(Join(base, "client.conf"), "credentials {\n  \"" + hostOf(registry) +
                                             "\" {\n    kind     = \"basic\"\n    secret   = \"npm_token\"\n    username = \"ci\"\n  }\n}\n");
    required = "Basic " + gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view("ci:" + token))).str();
    auto r = run({"files"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requestsTo("registry").at(0).authorization, required);
}

TEST_F(CredentialsTest, DOWNLOAD003_S05_ARedirectToAnotherHostDoesntCarryTheCredential) {
    fileTask(registry->URL.str() + "/redirect/a.txt");
    auto r = run({"files"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto first = requestsTo("registry");
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(first[0].authorization, "Bearer " + token);
    auto second = requestsTo("cdn");
    ASSERT_EQ(second.size(), 1u);
    EXPECT_EQ(second[0].authorization, "");
}

// And a redirect to a host that has an entry carries that host's.
TEST_F(CredentialsTest, DOWNLOAD003_S05_ARedirectCarriesItsTargetsOwnCredential) {
    WriteFile(Join(base, "client.conf"), "credentials {\n  \"" + hostOf(registry) + "\" {\n    kind   = \"bearer\"\n    secret = \"npm_token\"\n  }\n  \"" +
                                             hostOf(cdn) + "\" {\n    kind   = \"token\"\n    secret = \"cdn_token\"\n  }\n}\n");
    env.emplace_back("JOLT_SECRET_CDN_TOKEN", "cdn-value");
    fileTask(registry->URL.str() + "/redirect/a.txt");
    auto r = run({"files"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_EQ(requestsTo("cdn").size(), 1u);
    EXPECT_EQ(requestsTo("cdn")[0].authorization, "cdn-value");
}

TEST_F(CredentialsTest, DOWNLOAD003_S06_ARefusedRequestSaysHowToFixIt) {
    WriteFile(Join(base, "client.conf"), "");
    auto r = run({"files"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {std::string("files@linux-amd64-gcc http"), hostOf(registry), std::string("401"),
                                 std::string("add an entry for the host to the credentials block of client.conf or worker.conf")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    // Not retried: a refusal isn't transient.
    EXPECT_EQ(requestsTo("registry").size(), 1u);
    // With a credential that is refused, its kind and secret are named.
    clientConf(hostOf(registry));
    required = "Bearer something-else";
    r = run({"files"});
    EXPECT_EQ(r.exit_code, 1);
    e = errors(r);
    for (const char* s : {"401", "bearer", "npm_token"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(e.find(token), std::string::npos) << e;
}

TEST_F(CredentialsTest, DOWNLOAD003_S07_AMissingSecretNamesWhereItWasLookedFor) {
    std::erase_if(env, [](const auto& kv) { return kv.first == "JOLT_SECRET_NPM_TOKEN"; });
    WriteFile(Join(base, "machine.conf"), "machine {\n  secrets_dir = \"secrets\"\n}\n");
    MkdirAll(Join(base, "secrets"));
    Chmod(Join(base, "secrets"), 0700);
    auto r = run({"files"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const std::string& s : {hostOf(registry), std::string("npm_token"), std::string("JOLT_SECRET_NPM_TOKEN"), Join(base, "secrets", "npm_token")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_TRUE(requestsTo("registry").empty());
}

// Security: the value reaches no output, log, inspect output or
// fingerprint, and the cache serves another token's build (rule 6).
TEST_F(CredentialsTest, DOWNLOAD003_S08_CredentialsStayOutOfFingerprintsOutputAndTheCachesView) {
    SessionOptions o = options({"files"});
    o.verbosity = 2;
    printed.clear();
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed.find(token), std::string::npos) << printed;
    EXPECT_EQ(errors(r).find(token), std::string::npos);
    ASSERT_TRUE(IsDir(Join(ws, ".jolt/log")));
    EXPECT_TRUE(filesHolding(Join(ws, ".jolt/log"), token).empty()) << ::testing::PrintToString(filesHolding(Join(ws, ".jolt/log"), token));
    EXPECT_TRUE(filesHolding(Join(ws, ".jolt/out"), token).empty());
    EXPECT_TRUE(filesHolding(cache, token).empty()) << ::testing::PrintToString(filesHolding(cache, token));
    const std::string fp = fingerprint(r, "files@linux-amd64-gcc", "http");
    ASSERT_FALSE(fp.empty());
    // jolt inspect files -vv --json, with the same client.conf.
    const std::string xdg(gopp::os::Getenv("XDG_CONFIG_HOME").view());
    WriteFile(Join(xdg, "jolt", "client.conf"), ReadFile(Join(base, "client.conf")));
    gopp::bytes::Buffer out, err;
    int code = jolt::cli::Main({"inspect", "files", "-vv", "--json"}, ws, out, err);
    RemoveAll(Join(xdg, "jolt"));
    EXPECT_EQ(code, 0) << err.String().str();
    EXPECT_NE(out.String().str().find(fp), std::string::npos) << out.String().str();
    EXPECT_EQ((out.String().str() + err.String().str()).find(token), std::string::npos);
    // The same build with another token value is a cache hit.
    for (auto& [k, v] : env) {
        if (k == "JOLT_SECRET_NPM_TOKEN") v = "another-value";
    }
    RemoveAll(Join(ws, ".jolt/out"));
    r = run({"files"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r), 0u);
    EXPECT_EQ(fingerprint(r, "files@linux-amd64-gcc", "http"), fp);
    EXPECT_EQ(requestsTo("registry").size(), 1u);
}

TEST_F(CredentialsTest, DOWNLOAD003_S10_CredentialsInARecipeAreRefused) {
    std::string withUser = registry->URL.str();
    withUser.insert(std::string("https://").size(), "ci:hunter2@");
    fileTask(withUser + "/files/a.txt");
    auto r = run({"files"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_EQ(executed(r), 0u);
    std::string e = errors(r);
    for (const std::string& s : {std::string("files/jolt.build:3:"), std::string("\"files\""), std::string("http.url"), hostOf(registry)}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(e.find("hunter2"), std::string::npos) << e;
    EXPECT_EQ(printed.find("hunter2"), std::string::npos) << printed;
    EXPECT_TRUE(requestsTo("registry").empty());
}

TEST_F(CredentialsTest, DOWNLOAD003_S11_AMalformedCredentialsBlockStopsTheBuildBeforeItStarts) {
    WriteFile(Join(base, "client.conf"), "credentials {\n  \"npm.example.com\" {\n    kind   = \"password\"\n    secret = \"npm_token\"\n  }\n}\n");
    auto r = run({"files"});
    EXPECT_EQ(r.exit_code, 2);
    std::string e = errors(r);
    for (const std::string& s : {Join(base, "client.conf") + ":3:", std::string("\"npm.example.com\""), std::string("password")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_TRUE(requestsTo("registry").empty());
}

// rust.crates fetches a crate of a sparse alternative registry: its
// config.json, then the crate with the registry's token, checked against
// Cargo.lock's checksum (DOWNLOAD-003 rule 4).
TEST_F(CredentialsTest, DOWNLOAD003_S12_ACrateFromAPrivateRegistryIsFetchedWithItsToken) {
    clientConf(hostOf(registry), "token");
    required = token;
    const std::string crate = tarGz({{"privlib-0.1.0/Cargo.toml", "[package]\nname = \"privlib\"\nversion = \"0.1.0\"\n"},
                                     {"privlib-0.1.0/src/lib.rs", "pub fn x() {}\n"}});
    {
        std::lock_guard lock(mu);
        registryFiles["/index/config.json"] = "{\"dl\":\"" + registry->URL.str() + "/dl/{crate}/{version}/{sha256-checksum}\",\"auth-required\":true}";
        registryFiles["/dl/privlib/0.1.0/" + hexOf(crate)] = crate;
    }
    write("Cargo.lock", "version = 3\n\n[[package]]\nname = \"privlib\"\nversion = \"0.1.0\"\nsource = \"sparse+" + registry->URL.str() +
                            "/index/\"\nchecksum = \"" + hexOf(crate) + "\"\n\n[[package]]\nname = \"app\"\nversion = \"0.1.0\"\ndependencies = [\"privlib\"]\n");
    if (!cratesTask()) GTEST_SKIP() << "no rustc and cargo on PATH: rust.crates isn't tested (RUST-001)";
    auto r = run({"app.crates"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto got = requestsTo("registry");
    ASSERT_EQ(got.size(), 2u) << printed;
    EXPECT_EQ(got[0].path, "/index/config.json");
    EXPECT_EQ(got[1].path, "/dl/privlib/0.1.0/" + hexOf(crate));
    for (const auto& g : got) EXPECT_EQ(g.authorization, token);
    const std::string out = Join(ws, ".jolt/out/linux-amd64-gcc/app.crates");
    std::vector<std::string> files = WalkTree(out);
    std::string listing = ::testing::PrintToString(files);
    EXPECT_NE(listing.find("privlib-0.1.0/src/lib.rs"), std::string::npos) << listing;
    EXPECT_NE(listing.find(".jolt-registries"), std::string::npos) << listing;
}

TEST_F(CredentialsTest, DOWNLOAD003_S12_ACrateWhoseChecksumDiffersFails) {
    clientConf(hostOf(registry), "token");
    required = token;
    const std::string crate = tarGz({{"privlib-0.1.0/src/lib.rs", "pub fn x() {}\n"}});
    const std::string wrong = hexOf("other");
    {
        std::lock_guard lock(mu);
        registryFiles["/index/config.json"] = "{\"dl\":\"" + registry->URL.str() + "/dl\"}";
        registryFiles["/dl/privlib/0.1.0/download"] = crate;
    }
    write("Cargo.lock", "version = 3\n\n[[package]]\nname = \"privlib\"\nversion = \"0.1.0\"\nsource = \"sparse+" + registry->URL.str() +
                            "/index/\"\nchecksum = \"" + wrong + "\"\n");
    if (!cratesTask()) GTEST_SKIP() << "no rustc and cargo on PATH: rust.crates isn't tested (RUST-001)";
    auto r = run({"app.crates"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    for (const std::string& s : {std::string("privlib 0.1.0"), wrong, hexOf(crate)}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}
