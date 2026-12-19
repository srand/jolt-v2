// End-to-end tests of rule.github.release (PUBLISH-001 rules 5 to 10, S08
// to S13): builds that publish the archives a dependency's artifact holds
// as a GitHub release, against a double of GitHub's REST API served over
// HTTPS by the test program, through a transport that trusts its test
// certificate, with a secret of the client. The double checks the token
// and the API's headers; nothing reaches the internet.
#include "download/proxy_double.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/hex.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/net/url.hpp>
#include <gopp/os.hpp>
#include <gopp/strings.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;
namespace json = gopp::json;

namespace {

const std::string token = "ghp_example";

std::string sha256Hex(const std::string& s) { return gopp::hex::EncodeToString(gopp::sha256::Sum256(s)).str(); }

std::string marshal(const json::Value& v) {
    auto [b, err] = json::Marshal(v);
    return std::string(gopp::asStringView(b));
}

// A request the double received.
struct Received {
    std::string method, path, query, authorization, accept, version, body;
};

// A release the double holds.
struct Asset {
    long long id = 0;
    std::string name, digest, content;
};
struct ReleaseState {
    long long id = 0;
    std::string tag, name, body, target;
    bool draft = false, prerelease = false;
    std::vector<Asset> assets;
};

class GithubReleaseTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    std::vector<std::pair<std::string, std::string>> env;  // the client's environment
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<Received> received;
    std::vector<ReleaseState> releases;  // of acme/app
    long long nextId = 100;
    // The repository doesn't exist (S12); an answer to force, by method and
    // path, as many times as count says, with headers; echo: an error's
    // body repeats the request's Authorization header.
    bool missingRepo = false;
    struct Forced {
        int status = 0;
        int count = 0;
        std::vector<std::pair<std::string, std::string>> headers;
    };
    std::map<std::string, Forced> forced;  // "<method> <path>"
    bool echo = false;

    std::string html(const std::string& tag) const { return "https://github.example/acme/app/releases/tag/" + tag; }

    json::Value releaseJson(const ReleaseState& r) {
        json::Value v = json::Value::object{};
        v["id"] = r.id;
        v["tag_name"] = gopp::string(r.tag);
        v["name"] = gopp::string(r.name);
        v["body"] = gopp::string(r.body);
        v["draft"] = r.draft;
        v["prerelease"] = r.prerelease;
        v["html_url"] = gopp::string(html(r.tag));
        v["upload_url"] = gopp::string(server->URL.str() + "/uploads/repos/acme/app/releases/" + std::to_string(r.id) + "/assets{?name,label}");
        v["assets"] = assetsJson(r);
        return v;
    }
    static json::Value assetsJson(const ReleaseState& r) {
        json::Value::array list;
        for (const auto& a : r.assets) {
            json::Value v = json::Value::object{};
            v["id"] = a.id;
            v["name"] = gopp::string(a.name);
            if (a.digest.empty()) {
                v["digest"] = nullptr;
            } else {
                v["digest"] = gopp::string(a.digest);
            }
            list.push_back(std::move(v));
        }
        return list;
    }
    ReleaseState* releaseById(long long id) {
        for (auto& r : releases) {
            if (r.id == id) return &r;
        }
        return nullptr;
    }

    // GitHub's REST API, as rule.github.release uses it.
    void serve(gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        auto [b, err] = gopp::io::ReadAll(*r.Body);
        const std::string body(gopp::asStringView(b));
        const std::string method = r.Method.str(), path = r.URL.Path.str();
        const std::string auth = r.Header.Get("Authorization").str();
        std::lock_guard lock(mu);
        received.push_back(Received{method, path, r.URL.RawQuery.str(), auth, r.Header.Get("Accept").str(), r.Header.Get("X-GitHub-Api-Version").str(), body});
        auto answer = [&](int code, const std::string& text) {
            w.Header().Set("Content-Type", "application/json");
            w.WriteHeader(code);
            gopp::io::WriteString(w, text);
        };
        auto fail = [&](int code, const std::string& message) {
            json::Value v = json::Value::object{};
            v["message"] = gopp::string(echo ? message + "; you sent Authorization: " + auth : message);
            answer(code, marshal(v));
        };
        if (auto f = forced.find(method + " " + path); f != forced.end() && f->second.count > 0) {
            --f->second.count;
            for (const auto& [k, v] : f->second.headers) w.Header().Set(k, gopp::string(v));
            return fail(f->second.status, "forced");
        }
        if (auth != "Bearer " + token) return fail(401, "Bad credentials");
        if (r.Header.Get("Accept").str() != "application/vnd.github+json" || r.Header.Get("X-GitHub-Api-Version").str() != "2022-11-28") {
            return fail(400, "missing API headers");
        }
        const std::string repo = "/repos/acme/app";
        if (missingRepo && (path.starts_with(repo) || path.starts_with("/uploads" + repo))) return fail(404, "Not Found");
        if (method == "GET" && path == repo + "/releases") {
            // Pages of per_page releases, drafts included.
            auto q = r.URL.Query();
            auto [per, e1] = gopp::strconv::Atoi(q.Get("per_page").str());
            auto [page, e2] = gopp::strconv::Atoi(q.Get("page").str());
            if (e1 || e2 || per <= 0 || page <= 0) return fail(400, "bad paging");
            json::Value::array list;
            for (std::size_t k = static_cast<std::size_t>((page - 1) * per); k < releases.size() && list.size() < static_cast<std::size_t>(per); ++k) {
                list.push_back(releaseJson(releases[k]));
            }
            return answer(200, marshal(json::Value(std::move(list))));
        }
        if (method == "POST" && path == repo + "/releases") {
            json::Value v;
            if (json::Unmarshal(std::string_view(body), &v) || !v.IsObject()) return fail(422, "bad JSON");
            ReleaseState s;
            s.id = nextId++;
            s.tag = v["tag_name"].IsString() ? v["tag_name"].AsString().str() : "";
            s.name = v["name"].IsString() ? v["name"].AsString().str() : "";
            s.body = v["body"].IsString() ? v["body"].AsString().str() : "";
            s.target = v["target_commitish"].IsString() ? v["target_commitish"].AsString().str() : "";
            s.draft = v["draft"].IsBool() && v["draft"].AsBool();
            s.prerelease = v["prerelease"].IsBool() && v["prerelease"].AsBool();
            releases.push_back(s);
            return answer(201, marshal(releaseJson(s)));
        }
        const std::string rel = repo + "/releases/";
        if (method == "GET" && path.starts_with(rel) && path.ends_with("/assets")) {
            auto* s = releaseById(std::stoll(path.substr(rel.size())));
            if (!s) return fail(404, "Not Found");
            return answer(200, marshal(assetsJson(*s)));
        }
        if (method == "DELETE" && path.starts_with(rel + "assets/")) {
            const long long id = std::stoll(path.substr((rel + "assets/").size()));
            for (auto& s : releases) {
                if (std::erase_if(s.assets, [&](const Asset& a) { return a.id == id; })) {
                    w.WriteHeader(204);
                    return;
                }
            }
            return fail(404, "Not Found");
        }
        if (method == "POST" && path.starts_with("/uploads" + rel) && path.ends_with("/assets")) {
            auto* s = releaseById(std::stoll(path.substr(("/uploads" + rel).size())));
            if (!s) return fail(404, "Not Found");
            const std::string name = r.URL.Query().Get("name").str();
            if (r.Header.Get("Content-Type").str() != "application/octet-stream") return fail(400, "no Content-Type");
            for (const auto& a : s->assets) {
                if (a.name == name) return fail(422, "already_exists");
            }
            s->assets.push_back(Asset{nextId++, name, "sha256:" + sha256Hex(body), body});
            json::Value v = json::Value::object{};
            v["name"] = gopp::string(name);
            return answer(201, marshal(v));
        }
        fail(404, "Not Found");
    }

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        jolt::testing::HelperOnPath();
        server = gopp::httptest::NewTLSServer(
            gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) { serve(w, r); }));
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "ghrel-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        // app.pkg exports the archives app-1.0.tar.gz and app-1.0.zip in
        // its artifact dist (the Background).
        write("rules/pkg.rules", R"(host jolttest

rule pkg {
  use host.jolttest
  job {
    outputs = ["app-1.0.tar.gz"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/app-1.0.tar.gz", "tar bytes"]
  }
  job {
    outputs = ["app-1.0.zip"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/app-1.0.zip", "zip bytes"]
  }
  export dist { files = outputs("") }
}
)");
        write("app/jolt.build", "task app.pkg {\n  use rule.pkg\n}\n");
        release();
        WriteFile(Join(base, "machine.conf"), "");
        // The client's environment: this process's, without secrets, and
        // with github_token.
        for (const auto& kv : gopp::os::Environ()) {
            std::string s = kv.str();
            auto eq = s.find('=');
            if (eq == std::string::npos || s.starts_with("JOLT_SECRET_")) continue;
            env.emplace_back(s.substr(0, eq), s.substr(eq + 1));
        }
        env.emplace_back("JOLT_SECRET_GITHUB_TOKEN", token);
    }
    void TearDown() override {
        if (server) server->Close();
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // release/jolt.build: release.github as the Background's, with api the
    // double's URL, and the params more gives, in canonical format
    // (DSL-017): repo on line 4.
    void release(std::vector<std::pair<std::string, std::string>> more = {}, const std::string& assets = "app.pkg.dist.files") {
        std::vector<std::pair<std::string, std::string>> all = {{"repo", "\"acme/app\""}, {"tag", "\"v1.0\""}, {"draft", "true"}, {"assets", assets}};
        for (auto& [k, v] : more) {
            auto it = std::find_if(all.begin(), all.end(), [&](const auto& kv) { return kv.first == k; });
            if (it != all.end()) {
                it->second = v;
            } else {
                all.emplace_back(k, v);
            }
        }
        if (std::none_of(all.begin(), all.end(), [](const auto& kv) { return kv.first == "api"; })) all.emplace_back("api", "\"" + server->URL.str() + "\"");
        std::size_t width = 0;
        for (const auto& [k, v] : all) width = std::max(width, k.size());
        std::string text = "task release.github {\n  requires = [app.pkg]\n  use rule.github.release {\n";
        for (const auto& [k, v] : all) text += "    " + k + std::string(width - k.size(), ' ') + " = " + v + "\n";
        write("release/jolt.build", text + "  }\n}\n");
    }
    // The release v1.0 with an asset app-1.0.zip whose digest differs from
    // the built file's.
    void differentZip() {
        ReleaseState s;
        s.id = nextId++;
        s.tag = "v1.0";
        s.name = "v1.0";
        s.draft = true;
        s.assets.push_back(Asset{nextId++, "app-1.0.zip", "sha256:" + sha256Hex("other zip bytes\n"), "other zip bytes\n"});
        releases.push_back(s);
    }
    SessionOptions options(std::vector<std::string> requests, int verbosity = 0) {
        SessionOptions o;
        o.stage_after = std::chrono::hours(1);  // no stage line (ENGINE-006)
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.verbosity = verbosity;
        o.machine_file = Join(base, "machine.conf");
        o.device_locks_dir = Join(base, "locks");
        o.cpu_slots_dir = Join(base, "cpus");
        o.environment = env;
        o.print = [this](const std::string& s) { printed += s; };
        o.http.transport = server->Client().Transport;
        o.http.waits = {};
        return o;
    }
    SessionResult run(std::vector<std::string> requests, int verbosity = 0) {
        printed.clear();
        return RunSession(options(std::move(requests), verbosity));
    }
    std::vector<Received> requestsOf(const std::string& method, const std::string& prefix = "") {
        std::lock_guard lock(mu);
        std::vector<Received> out;
        for (const auto& r : received) {
            if (r.method == method && r.path.starts_with(prefix)) out.push_back(r);
        }
        return out;
    }
    std::size_t requests() {
        std::lock_guard lock(mu);
        return received.size();
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // Every file below dir that contains text.
    static std::vector<std::string> filesContaining(const std::string& dir, const std::string& text) {
        std::vector<std::string> found;
        for (const auto& rel : WalkTree(dir)) {
            std::string p = Join(dir, rel);
            if (IsRegular(p) && ReadFile(p).find(text) != std::string::npos) found.push_back(p);
        }
        return found;
    }
    static constexpr const char* job = "release.github@linux-amd64-gcc github.release acme/app v1.0";
};

}  // namespace

TEST_F(GithubReleaseTest, PUBLISH001_S08_AMissingReleaseIsCreatedAndItsAssetsUploaded) {
    auto r = run({"release.github"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::lock_guard lock(mu);
    ASSERT_EQ(releases.size(), 1u);
    const ReleaseState& s = releases[0];
    EXPECT_EQ(s.tag, "v1.0");
    EXPECT_EQ(s.name, "v1.0");  // name defaults to the tag
    EXPECT_TRUE(s.draft);
    EXPECT_FALSE(s.prerelease);
    EXPECT_EQ(s.target, "");  // the repository's default branch
    ASSERT_EQ(s.assets.size(), 2u);
    // In the order of the list, under their file names.
    EXPECT_EQ(s.assets[0].name, "app-1.0.tar.gz");
    EXPECT_EQ(s.assets[0].content, "tar bytes\n");
    EXPECT_EQ(s.assets[1].name, "app-1.0.zip");
    EXPECT_EQ(s.assets[1].content, "zip bytes\n");
    // Every request carried the token and the API's headers.
    for (const auto& q : received) {
        EXPECT_EQ(q.authorization, "Bearer " + token) << q.path;
        EXPECT_EQ(q.accept, "application/vnd.github+json") << q.path;
        EXPECT_EQ(q.version, "2022-11-28") << q.path;
    }
    EXPECT_NE(printed.find("succeeded " + std::string(job) + " " + html("v1.0") + " 2 uploaded, 0 replaced, 0 kept ("), std::string::npos) << printed;
}

// Rule 2: the API is reached through the proxy of HTTPS_PROXY of the
// client's process (DOWNLOAD-001 rule 18), with CONNECT and TLS end to end.
TEST_F(GithubReleaseTest, PUBLISH001_Rule2_TheAPIIsReachedThroughTheProxyOfHTTPS_PROXY) {
    ProxyEnv proxyEnv;
    ProxyDouble proxy;
    proxyEnv.Set("HTTPS_PROXY", proxy.URL());
    auto [u, err] = gopp::url::Parse(server->URL.view());
    ASSERT_FALSE(err) << err;
    // example.com: a name the test certificate covers, which isn't a
    // loopback address (never proxied).
    const std::string host = "example.com:" + u.Port().str();
    release({{"api", "\"https://" + host + "\""}});
    SessionOptions o = options({"release.github"});
    o.http.transport = ProxiedTransportTrusting(*server);
    printed.clear();
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::lock_guard lock(mu);
    ASSERT_EQ(releases.size(), 1u);
    EXPECT_EQ(releases[0].assets.size(), 2u);
    auto got = proxy.Requests();
    ASSERT_FALSE(got.empty());
    for (const auto& q : got) {
        EXPECT_EQ(q.method, "CONNECT");
        EXPECT_EQ(q.target, host);
    }
}

TEST_F(GithubReleaseTest, PUBLISH001_S09_RepeatingASuccessfulReleaseKeepsIdenticalAssets) {
    ASSERT_EQ(run({"release.github"}).exit_code, 0) << printed;
    const std::size_t uploads = requestsOf("POST", "/uploads/").size();
    EXPECT_EQ(uploads, 2u);
    auto r = run({"release.github"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The job ran again, found the draft release, and uploaded nothing.
    EXPECT_EQ(requestsOf("POST", "/uploads/").size(), uploads);
    EXPECT_EQ(requestsOf("POST", "/repos/acme/app/releases").size(), 1u) << "one release created, in the first build";
    {
        std::lock_guard lock(mu);
        EXPECT_EQ(releases.size(), 1u);
    }
    EXPECT_NE(printed.find("succeeded " + std::string(job) + " " + html("v1.0") + " 0 uploaded, 0 replaced, 2 kept ("), std::string::npos) << printed;
}

TEST_F(GithubReleaseTest, PUBLISH001_S10_ADifferentAssetOfTheSameNameFailsWithoutReplace) {
    differentZip();
    auto r = run({"release.github"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string(job), std::string("\"app-1.0.zip\""), std::string("\"v1.0\""), std::string("acme/app"), std::string("set replace = true")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(requestsOf("DELETE").size(), 0u);
    std::lock_guard lock(mu);
    ASSERT_EQ(releases.size(), 1u);
    ASSERT_EQ(releases[0].assets.size(), 1u);
    EXPECT_EQ(releases[0].assets[0].content, "other zip bytes\n");
}

TEST_F(GithubReleaseTest, PUBLISH001_S11_ReplaceTrueReplacesADifferentAsset) {
    differentZip();
    release({{"replace", "true"}});
    auto r = run({"release.github"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requestsOf("DELETE", "/repos/acme/app/releases/assets/").size(), 1u);
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(releases.size(), 1u);
        std::map<std::string, std::string> content;
        for (const auto& a : releases[0].assets) content[a.name] = a.content;
        EXPECT_EQ(content, (std::map<std::string, std::string>{{"app-1.0.tar.gz", "tar bytes\n"}, {"app-1.0.zip", "zip bytes\n"}}));
    }
    EXPECT_NE(printed.find("succeeded " + std::string(job) + " " + html("v1.0") + " 1 uploaded, 1 replaced, 0 kept ("), std::string::npos) << printed;
}

TEST_F(GithubReleaseTest, PUBLISH001_S12_ARepositoryTheTokenCantReadFailsWithAHint) {
    missingRepo = true;
    auto r = run({"release.github"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string(job), std::string("acme/app"), std::string("\"v1.0\""), server->URL.str() + "/repos/acme/app/releases",
                                 std::string("status 404"), std::string("doesn't exist or the token may not read it")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(requestsOf("GET").size(), 1u) << "a 404 isn't retried";
}

TEST_F(GithubReleaseTest, PUBLISH001_S13_ARepoThatIsntOwnerNameIsAnEvaluationError) {
    release({{"repo", "\"app\""}});
    auto r = run({"release.github"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("release/jolt.build:4:"), std::string("\"release.github\""), std::string("repo (github.repo)"), std::string("\"app\"")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(requests(), 0u);
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule8_TheTokenIsNeverShown) {
    // Security: the API answers 401 with a body that repeats the
    // Authorization header; at the debug level, neither the output, the
    // logs, the cache, the fingerprints nor jolt inspect hold the token.
    echo = true;
    forced["GET /repos/acme/app/releases"] = Forced{401, 1, {}};
    auto r = run({"release.github"}, 2);
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string(job), std::string("status 401"), std::string("\"github_token\""), std::string("you sent Authorization: Bearer ****")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(e.find(token), std::string::npos) << e;
    EXPECT_EQ(printed.find(token), std::string::npos) << printed;
    EXPECT_TRUE(Exists(Join(ws, ".jolt/log")));
    EXPECT_EQ(filesContaining(Join(ws, ".jolt"), token), std::vector<std::string>{});
    EXPECT_EQ(filesContaining(cache, token), std::vector<std::string>{});
    for (const auto& i : r.instances) {
        for (const auto& f : i.fingerprints) EXPECT_EQ(f.find(token), std::string::npos);
    }
    // A successful build at the debug level shows no token either.
    ASSERT_EQ(run({"release.github"}, 2).exit_code, 0) << printed;
    EXPECT_EQ(printed.find(token), std::string::npos) << printed;
    EXPECT_EQ(filesContaining(Join(ws, ".jolt"), token), std::vector<std::string>{});
    // jolt inspect at the debug level: the influences name the secret, never
    // its value.
    auto in = InspectTask(options({}), "release.github", InspectLevel::debug);
    ASSERT_TRUE(in.inspection) << (in.errors.empty() ? std::string() : in.errors.front());
    std::string all;
    std::size_t releaseJobs = 0;
    for (const auto& j : in.inspection->jobs) {
        if (!j.influences) continue;
        for (const auto& arg : j.influences->run) {
            for (const auto& p : arg) all += p.text + "\n";
        }
        for (const auto& c : j.influences->caps) all += c + "\n";
        releaseJobs += j.influences->kind == "github.release";
    }
    EXPECT_EQ(releaseJobs, 1u);
    EXPECT_NE(all.find("github_token"), std::string::npos) << all;
    EXPECT_EQ(all.find(token), std::string::npos) << all;
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule8_AMachineWithoutTheTokenDoesntStartTheBuild) {
    std::erase_if(env, [](const auto& kv) { return kv.first == "JOLT_SECRET_GITHUB_TOKEN"; });
    auto r = run({"release.github"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("github_token"), std::string("JOLT_SECRET_GITHUB_TOKEN")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(WithoutClientWork(printed).find("succeeded"), std::string::npos) << printed;
    EXPECT_EQ(requests(), 0u);
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule6_AnExistingReleaseIsUsedAsItIs) {
    {
        ReleaseState s;
        s.id = nextId++;
        s.tag = "v1.0";
        s.name = "The first";
        s.body = "notes";
        s.draft = false;
        s.prerelease = true;
        s.assets.push_back(Asset{nextId++, "app-1.0.tar.gz", "sha256:" + sha256Hex("tar bytes\n"), "tar bytes\n"});
        s.assets.push_back(Asset{nextId++, "README", "", "an asset the list doesn't name"});
        releases.push_back(s);
    }
    release({{"name", "\"Another name\""}, {"notes", "\"other notes\""}});
    auto r = run({"release.github"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requestsOf("POST", "/repos/").size(), 0u) << "no release created";
    std::lock_guard lock(mu);
    ASSERT_EQ(releases.size(), 1u);
    EXPECT_EQ(releases[0].name, "The first");
    EXPECT_EQ(releases[0].body, "notes");
    EXPECT_FALSE(releases[0].draft);
    EXPECT_TRUE(releases[0].prerelease);
    // The asset assets doesn't name is kept.
    EXPECT_EQ(releases[0].assets.size(), 3u);
    EXPECT_NE(printed.find(html("v1.0") + " 1 uploaded, 0 replaced, 1 kept ("), std::string::npos) << printed;
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule6_TheReleaseIsFoundOnALaterPage) {
    // 150 other releases before v1.0: the job reads the second page.
    for (int k = 0; k < 150; ++k) {
        ReleaseState s;
        s.id = nextId++;
        s.tag = "v0." + std::to_string(k);
        releases.push_back(s);
    }
    {
        ReleaseState s;
        s.id = nextId++;
        s.tag = "v1.0";
        s.draft = true;
        releases.push_back(s);
    }
    auto r = run({"release.github"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requestsOf("POST", "/repos/").size(), 0u) << "no release created";
    std::lock_guard lock(mu);
    EXPECT_EQ(releases.size(), 151u);
    EXPECT_EQ(releases.back().assets.size(), 2u);
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule5_AReleaseWithNameNotesTargetAndPrerelease) {
    release({{"name", "\"App 1.0\""}, {"notes", "\"The first release\""}, {"target", "\"main\""}, {"draft", "false"}, {"prerelease", "true"}});
    auto r = run({"release.github"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::lock_guard lock(mu);
    ASSERT_EQ(releases.size(), 1u);
    EXPECT_EQ(releases[0].name, "App 1.0");
    EXPECT_EQ(releases[0].body, "The first release");
    EXPECT_EQ(releases[0].target, "main");
    EXPECT_FALSE(releases[0].draft);
    EXPECT_TRUE(releases[0].prerelease);
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule7_ServerErrorsAreRetried) {
    forced["GET /repos/acme/app/releases"] = Forced{503, 2, {}};
    auto r = run({"release.github"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(requestsOf("GET", "/repos/acme/app/releases").size() - requestsOf("GET", "/repos/acme/app/releases/").size(), 3u);
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule7_ServerErrorsFailAfterTheLastAttempt) {
    forced["GET /repos/acme/app/releases"] = Forced{503, 100, {}};
    auto r = run({"release.github"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string(job), std::string("4 attempts failed"), std::string("status 503"), std::string("acme/app")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule7_ARateLimitIsWaitedForWhenItIsShort) {
    forced["GET /repos/acme/app/releases"] = Forced{429, 1, {{"Retry-After", "1"}}};
    const auto start = std::chrono::steady_clock::now();
    auto r = run({"release.github"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule7_ALongRateLimitFailsNamingTheTime) {
    forced["GET /repos/acme/app/releases"] = Forced{403, 1, {{"X-RateLimit-Remaining", "0"},
                                                             {"X-RateLimit-Reset", std::to_string(gopp::time::Now().Unix() + 3600)}}};
    auto r = run({"release.github"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("status 403"), std::string("rate limit"), std::string("more than 60 s")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(requestsOf("GET").size(), 1u);
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule9_AnAPIThatIsntHTTPSIsAnEvaluationError) {
    release({{"api", "\"http://github.example/api/v3\""}});
    auto r = run({"release.github"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("\"release.github\""), std::string("api (github.api)"), std::string("https://")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(requests(), 0u);
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule9_TwoAssetsWithTheSameNameAreAnEvaluationError) {
    write("release/a/notes.txt", "a");
    write("release/b/notes.txt", "b");
    release({}, "[\"a/notes.txt\", \"b/notes.txt\"]");
    auto r = run({"release.github"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("\"release.github\""), std::string("a/notes.txt"), std::string("b/notes.txt"), std::string("same file name")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(requests(), 0u);
}

TEST_F(GithubReleaseTest, PUBLISH001_Rule2_AReleaseRunsInEveryBuildNeverFromTheCache) {
    ASSERT_EQ(run({"release.github"}).exit_code, 0) << printed;
    const std::size_t before = requests();
    ASSERT_EQ(run({"release.github"}).exit_code, 0) << printed;
    EXPECT_EQ(printed.find("app.pkg@linux-amd64-gcc"), std::string::npos) << printed;
    EXPECT_GT(requests(), before);
    EXPECT_NE(printed.find("succeeded " + std::string(job)), std::string::npos) << printed;
}
