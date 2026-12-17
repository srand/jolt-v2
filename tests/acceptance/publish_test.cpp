// End-to-end tests of rule.http.put (PUBLISH-001): builds that upload the
// archives a dependency's artifact holds to a local HTTPS server, through a
// transport that trusts its test certificate, with a secret of the client.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const std::string secretValue = "s3cr3t-files";

// A request the server received.
struct Received {
    std::string method, path, authorization, body;
};

class PublishTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    std::vector<std::pair<std::string, std::string>> env;  // the client's environment
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<Received> received;
    // The status the server answers, by path; 201 by default. echo: its
    // body repeats the request's Authorization header.
    std::map<std::string, int> status;
    bool echo = false;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        jolt::testing::HelperOnPath();
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            auto [b, err] = gopp::io::ReadAll(*r.Body);
            int code = 201;
            const std::string auth = r.Header.Get("Authorization").str();
            {
                std::lock_guard lock(mu);
                received.push_back(Received{r.Method.str(), r.URL.Path.str(), auth, std::string(gopp::asStringView(b))});
                if (auto it = status.find(r.URL.Path.str()); it != status.end()) code = it->second;
            }
            w.WriteHeader(code);
            if (echo) gopp::io::WriteString(w, "you sent Authorization: " + auth);
        }));
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "publish-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        release(dir());
        WriteFile(Join(base, "machine.conf"), "");
        // The client's environment: this process's, without secrets, and
        // with files_token.
        for (const auto& kv : gopp::os::Environ()) {
            std::string s = kv.str();
            auto eq = s.find('=');
            if (eq == std::string::npos || s.starts_with("JOLT_SECRET_")) continue;
            env.emplace_back(s.substr(0, eq), s.substr(eq + 1));
        }
        env.emplace_back("JOLT_SECRET_FILES_TOKEN", secretValue);
    }
    void TearDown() override {
        if (server) server->Close();
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // The directory URL the files are uploaded to.
    std::string dir() const { return server->URL.str() + "/app/1.0/"; }
    // release/jolt.build: release.upload with the url and the other params
    // more gives in its use block, as the Background's, in canonical format
    // (DSL-017): files on line 4, then url on line 5 and more.
    void release(const std::string& url, std::vector<std::pair<std::string, std::string>> more = {}, const std::string& files = "app.pkg.dist.files") {
        std::vector<std::pair<std::string, std::string>> all = {{"files", files}, {"url", "\"" + url + "\""}};
        all.insert(all.end(), more.begin(), more.end());
        all.emplace_back("secret", "\"files_token\"");
        std::size_t width = 0;
        for (const auto& [k, v] : all) width = std::max(width, k.size());
        std::string text = "task release.upload {\n  requires = [app.pkg]\n  use rule.http.put {\n";
        for (const auto& [k, v] : all) text += "    " + k + std::string(width - k.size(), ' ') + " = " + v + "\n";
        write("release/jolt.build", text + "  }\n}\n");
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
    std::vector<Received> putsTo(const std::string& path) {
        std::lock_guard lock(mu);
        std::vector<Received> out;
        for (const auto& r : received) {
            if (r.method == "PUT" && r.path == path) out.push_back(r);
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
    static constexpr const char* job = "release.upload@linux-amd64-gcc http.put ";
};

}  // namespace

TEST_F(PublishTest, PUBLISH001_S01_EachFileIsUploadedToTheDirectoryURL) {
    auto r = run({"release.upload"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const std::string name : {"app-1.0.tar.gz", "app-1.0.zip"}) {
        auto got = putsTo("/app/1.0/" + name);
        ASSERT_EQ(got.size(), 1u) << name;
        EXPECT_EQ(got[0].authorization, "Bearer " + secretValue);
        EXPECT_EQ(got[0].body, name.ends_with(".zip") ? "zip bytes\n" : "tar bytes\n");
        // Its line names its URL and the status.
        EXPECT_NE(printed.find("succeeded " + std::string(job) + name + " " + dir() + name + " 201 ("), std::string::npos) << printed;
    }
    EXPECT_EQ(requests(), 2u);
}

TEST_F(PublishTest, PUBLISH001_S02_AnUploadRunsInEveryBuildNeverFromTheCache) {
    ASSERT_EQ(run({"release.upload"}).exit_code, 0) << printed;
    auto r = run({"release.upload"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The jobs of app.pkg are found in the cache; the uploads run again.
    EXPECT_EQ(printed.find("app.pkg@linux-amd64-gcc"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded " + std::string(job) + "app-1.0.tar.gz"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded " + std::string(job) + "app-1.0.zip"), std::string::npos) << printed;
    EXPECT_EQ(putsTo("/app/1.0/app-1.0.tar.gz").size(), 2u);
    EXPECT_EQ(putsTo("/app/1.0/app-1.0.zip").size(), 2u);
}

TEST_F(PublishTest, PUBLISH001_S03_TheSecretIsNeverShown) {
    // Security: the server answers 403 with a body that repeats the
    // Authorization header; at the debug level, neither the output, the
    // logs, the cache, the fingerprints nor jolt inspect hold the value.
    echo = true;
    status["/app/1.0/app-1.0.tar.gz"] = 403;
    status["/app/1.0/app-1.0.zip"] = 403;
    auto r = run({"release.upload"}, 2);
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    // The first job that fails stops the build: either file's URL.
    for (const std::string& s : {dir() + "app-1.0.", std::string("status 403"), std::string("\"files_token\""),
                                 std::string("you sent Authorization: ****")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(e.find(secretValue), std::string::npos) << e;
    EXPECT_EQ(printed.find(secretValue), std::string::npos) << printed;
    EXPECT_TRUE(Exists(Join(ws, ".jolt/log")));
    EXPECT_EQ(filesContaining(Join(ws, ".jolt"), secretValue), std::vector<std::string>{});
    EXPECT_EQ(filesContaining(cache, secretValue), std::vector<std::string>{});
    for (const auto& i : r.instances) {
        for (const auto& f : i.fingerprints) EXPECT_EQ(f.find(secretValue), std::string::npos);
    }
    // jolt inspect at the debug level: the influences name the secret, never
    // its value.
    auto in = InspectTask(options({}), "release.upload", InspectLevel::debug);
    ASSERT_TRUE(in.inspection) << (in.errors.empty() ? std::string() : in.errors.front());
    std::string all;
    std::size_t putJobs = 0;
    for (const auto& j : in.inspection->jobs) {
        if (!j.influences) continue;
        for (const auto& arg : j.influences->run) {
            for (const auto& p : arg) all += p.text + "\n";
        }
        for (const auto& c : j.influences->caps) all += c + "\n";
        putJobs += j.influences->kind == "http.put";
    }
    EXPECT_EQ(putJobs, 2u);
    EXPECT_NE(all.find("files_token"), std::string::npos) << all;
    EXPECT_EQ(all.find(secretValue), std::string::npos) << all;
}

TEST_F(PublishTest, PUBLISH001_S04_AnUnexpectedStatusFailsTheUpload) {
    status["/app/1.0/app-1.0.zip"] = 409;
    auto r = run({"release.upload"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string(job) + "app-1.0.zip", dir() + "app-1.0.zip", std::string("status 409")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(putsTo("/app/1.0/app-1.0.zip").size(), 1u) << "a 409 isn't retried";
}

TEST_F(PublishTest, PUBLISH001_S05_ServerErrorsAreRetried) {
    // With the waits of rule 4: 1, 4 and 10 s.
    status["/app/1.0/app-1.0.tar.gz"] = 503;
    status["/app/1.0/app-1.0.zip"] = 503;
    printed.clear();
    auto o = options({"release.upload"});
    o.http.waits = {1 * gopp::time::Second, 4 * gopp::time::Second, 10 * gopp::time::Second};
    o.keep_going = true;
    const auto start = std::chrono::steady_clock::now();
    auto r = RunSession(o);
    const auto took = std::chrono::steady_clock::now() - start;
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_GE(took, std::chrono::seconds(15));
    const std::string e = errors(r);
    for (const std::string name : {"app-1.0.tar.gz", "app-1.0.zip"}) {
        EXPECT_EQ(putsTo("/app/1.0/" + name).size(), 4u) << name;
        for (const std::string& s : {std::string(job) + name, dir() + name, std::string("4 attempts failed"), std::string("status 503")}) {
            EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
        }
    }
}

TEST_F(PublishTest, PUBLISH001_S06_AMachineWithoutTheSecretDoesntStartTheBuild) {
    std::erase_if(env, [](const auto& kv) { return kv.first == "JOLT_SECRET_FILES_TOKEN"; });
    auto r = run({"release.upload"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("files_token"), std::string("JOLT_SECRET_FILES_TOKEN"), std::string("secrets_dir")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    // No job ran, and no request was sent.
    EXPECT_EQ(WithoutClientWork(printed).find("succeeded"), std::string::npos) << printed;
    EXPECT_EQ(requests(), 0u);
}

TEST_F(PublishTest, PUBLISH001_S07_AURLThatIsntADirectoryForSeveralFilesIsAnEvaluationError) {
    release(server->URL.str() + "/app/1.0/app.tar.gz");
    auto r = run({"release.upload"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("release/jolt.build:5:"), std::string("\"release.upload\""), std::string("url (http.url)"),
                                 std::string("must end with / for more than one file")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(requests(), 0u);
}

TEST_F(PublishTest, PUBLISH001_Rule3_OneFileGoesToAURLThatIsntADirectory) {
    release(server->URL.str() + "/app/latest.tar.gz", {}, "[app.pkg.dist.files[0]]");
    auto r = run({"release.upload"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(putsTo("/app/latest.tar.gz").size(), 1u);
}

TEST_F(PublishTest, PUBLISH001_Rule1_AWorkspaceFileIsUploaded) {
    write("release/notes.txt", "release notes\n");
    release(dir(), {}, "[\"notes.txt\"]");
    auto r = run({"release.upload"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto got = putsTo("/app/1.0/notes.txt");
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].body, "release notes\n");
}

TEST_F(PublishTest, PUBLISH001_Rule8_BasicAuthSendsTheUserNameAndTheValue) {
    release(dir(), {{"auth", "\"basic\""}, {"username", "\"ci\""}});
    auto r = run({"release.upload"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto got = putsTo("/app/1.0/app-1.0.zip");
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].authorization, "Basic Y2k6czNjcjN0LWZpbGVz");  // base64("ci:s3cr3t-files")
}

TEST_F(PublishTest, PUBLISH001_Rule9_TwoFilesWithTheSameNameAreAnEvaluationError) {
    write("release/a/app-1.0.zip", "a");
    write("release/b/app-1.0.zip", "b");
    release(dir(), {}, "[\"a/app-1.0.zip\", \"b/app-1.0.zip\"]");
    auto r = run({"release.upload"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const std::string& s : {std::string("release/jolt.build:4:"), std::string("\"release.upload\""), std::string("a/app-1.0.zip"), std::string("b/app-1.0.zip"),
                                 std::string("same file name")}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(requests(), 0u);
}

TEST_F(PublishTest, PUBLISH001_Rule9_ACredentialHeaderIsAnEvaluationErrorWithoutItsValue) {
    release(dir(), {{"headers", "{ \"Authorization\" = \"Bearer leaked-value\" }"}});
    auto r = run({"release.upload"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"Authorization\""), std::string::npos) << e;
    EXPECT_NE(e.find("release/jolt.build:6:"), std::string::npos) << e;
    EXPECT_EQ(e.find("leaked-value"), std::string::npos) << e;
}

TEST_F(PublishTest, PUBLISH001_Rule10_TheSecretsValueIsNoInfluence) {
    ASSERT_EQ(run({"release.upload"}).exit_code, 0) << printed;
    auto in = [&] {
        auto i = InspectTask(options({}), "release.upload", InspectLevel::debug);
        std::vector<std::string> fps;
        if (i.inspection) {
            for (const auto& j : i.inspection->jobs) fps.push_back(j.fingerprint.value_or(""));
        }
        return fps;
    };
    auto before = in();
    for (auto& kv : env) {
        if (kv.first == "JOLT_SECRET_FILES_TOKEN") kv.second = "another-value";
    }
    EXPECT_EQ(in(), before);
    EXPECT_FALSE(before.empty());
}
