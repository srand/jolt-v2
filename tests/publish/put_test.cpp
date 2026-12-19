// Unit tests of the primitive http.put (PUBLISH-001): its field checks,
// its Authorization header forms, its fingerprint's influences, and its
// requests against a local HTTPS server (integration).
#include "download/proxy_double.hpp"
#include "publish/put.hpp"
#include "sandbox/helper.hpp"

#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/net/url.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <map>

using namespace jolt;
using dsl::Value;
using namespace jolt::testing;

namespace {

cxx::FieldValues putFields(std::vector<std::pair<std::string, Value>> more = {}) {
    cxx::FieldValues f;
    f["file"] = Value::Generated("app.pkg/job#0", "dist/app-1.0.tar.gz");
    f["url"] = Value::String("https://files.example/app/1.0/");
    for (auto& [k, v] : more) f[k] = std::move(v);
    return f;
}

std::string errorOf(const std::variant<publish::PutJob, publish::FieldError>& r, std::string* field = nullptr) {
    auto* e = std::get_if<publish::FieldError>(&r);
    if (!e) return {};
    if (field) *field = e->field;
    return e->message;
}

}  // namespace

TEST(PUBLISH001, ADirectoryURLIsFollowedByTheFilesNamePercentEncoded) {
    auto r = publish::Check(putFields({{"file", Value::Path("dist/app 1.0+x.tar.gz")}}), "release.upload");
    ASSERT_TRUE(std::holds_alternative<publish::PutJob>(r)) << errorOf(r);
    EXPECT_EQ(std::get<publish::PutJob>(r).target, "https://files.example/app/1.0/app%201.0+x.tar.gz");
    // Any other url is the target itself.
    auto one = publish::Check(putFields({{"url", Value::String("https://files.example/app/latest.tar.gz")}}), "release.upload");
    ASSERT_TRUE(std::holds_alternative<publish::PutJob>(one)) << errorOf(one);
    EXPECT_EQ(std::get<publish::PutJob>(one).target, "https://files.example/app/latest.tar.gz");
}

TEST(PUBLISH001, TheDefaultsAreBearerTheSuccessStatusesAndThreeRetries) {
    auto r = publish::Check(putFields(), "release.upload");
    ASSERT_TRUE(std::holds_alternative<publish::PutJob>(r)) << errorOf(r);
    const auto& j = std::get<publish::PutJob>(r);
    EXPECT_EQ(j.auth, "bearer");
    EXPECT_EQ(j.status, (std::vector<std::int64_t>{200, 201, 204}));
    EXPECT_EQ(j.retries, 3);
    EXPECT_EQ(j.secret, "");
}

TEST(PUBLISH001, Rule9_FieldsThatCantBeUsedAreErrorsNamingTheTaskAndTheParam) {
    auto names = [](const std::string& f) { return "http." + f; };
    struct Case {
        std::vector<std::pair<std::string, Value>> fields;
        std::string field, says;
    };
    const std::vector<Case> cases = {
        {{{"url", Value::String("files.example/app/")}}, "url", "http.url \"files.example/app/\" isn't an absolute http:// or https:// URL"},
        {{{"url", Value::String("ftp://files.example/app/")}}, "url", "isn't an absolute http:// or https:// URL"},
        {{{"url", Value::String("https://me:pa55@files.example/app/")}}, "url", "has user information"},
        {{{"headers", Value::Map({{"authorization", Value::String("Bearer x")}})}}, "authorization", "the header \"authorization\" carries credentials"},
        {{{"headers", Value::Map({{"Proxy-Authorization", Value::String("x")}})}}, "Proxy-Authorization", "carries credentials"},
        {{{"headers", Value::Map({{"COOKIE", Value::String("x")}})}}, "COOKIE", "carries credentials"},
        {{{"secret", Value::String("Files-Token")}}, "secret", "isn't a secret's name, an identifier in lower case"},
        {{{"auth", Value::String("basic")}, {"secret", Value::String("files_token")}}, "username", "http.auth = \"basic\" needs http.username"},
        {{{"auth", Value::String("basic")}, {"username", Value::String("ci")}}, "secret", "http.auth = \"basic\" needs http.secret"},
        {{{"status", Value::List({Value::Int(200), Value::Int(600)})}}, "status", "http.status lists 600"},
        {{{"status", Value::List({Value::Int(99)})}}, "status", "lists 99"},
        {{{"retries", Value::Int(11)}}, "retries", "http.retries is 11, but it is from 0 to 10"},
        {{{"retries", Value::Int(-1)}}, "retries", "from 0 to 10"},
    };
    for (const auto& c : cases) {
        std::string field;
        std::string e = errorOf(publish::Check(putFields(c.fields), "release.upload", names), &field);
        EXPECT_EQ(field, c.field) << e;
        EXPECT_NE(e.find("the task \"release.upload\""), std::string::npos) << e;
        EXPECT_NE(e.find(c.says), std::string::npos) << c.says << "\n" << e;
    }
    // The header's value, and a URL's password, are never named.
    std::string e = errorOf(publish::Check(putFields({{"headers", Value::Map({{"Cookie", Value::String("sid=xyz")}})}}), "t"));
    EXPECT_EQ(e.find("sid=xyz"), std::string::npos) << e;
    e = errorOf(publish::Check(putFields({{"url", Value::String("https://me:pa55@files.example/app/")}}), "t"));
    EXPECT_EQ(e.find("pa55"), std::string::npos) << e;
    EXPECT_NE(e.find("files.example"), std::string::npos) << e;
    // Bounds that are allowed.
    for (auto s : {100, 599}) EXPECT_EQ(errorOf(publish::Check(putFields({{"status", Value::List({Value::Int(s)})}}), "t")), "");
    for (auto n : {0, 10}) EXPECT_EQ(errorOf(publish::Check(putFields({{"retries", Value::Int(n)}}), "t")), "");
}

TEST(PUBLISH001, Rule8_TheSecretIsSentAsAuthSays) {
    EXPECT_EQ(publish::Authorization("bearer", "", "s3cr3t"), "Bearer s3cr3t");
    EXPECT_EQ(publish::Authorization("token", "", "s3cr3t"), "s3cr3t");
    // base64("ci:s3cr3t")
    EXPECT_EQ(publish::Authorization("basic", "ci", "s3cr3t"), "Basic Y2k6czNjcjN0");
}

TEST(PUBLISH001, Rule10_TheInfluencesNameTheSecretNeverAValue) {
    auto r = publish::Check(putFields({{"secret", Value::String("files_token")}, {"headers", Value::Map({{"X-B", Value::String("2")}, {"x-a", Value::String("1")}})}}),
                            "release.upload");
    ASSERT_TRUE(std::holds_alternative<publish::PutJob>(r)) << errorOf(r);
    auto inf = publish::Influences(std::get<publish::PutJob>(r));
    const std::vector<std::vector<std::string>> want = {
        {"url", "https://files.example/app/1.0/app-1.0.tar.gz"},
        {"header", "x-a", "1"},
        {"header", "x-b", "2"},
        {"secret", "files_token"},
        {"auth", "bearer"},
        {"username", ""},
        {"status", "200", "201", "204"},
        {"retries", "3"},
    };
    EXPECT_EQ(inf, want);
}

// ---- integration: requests to a local HTTPS server

namespace {

struct Received {
    std::string method, path, authorization, contentType, body;
    gopp::int64 contentLength = 0;
};

class HttpPrimitivePutTest : public ::testing::Test {
protected:
    gopp::ptr<gopp::httptest::Server> server;
    gopp::sync::Mutex mu;
    std::vector<Received> received;
    std::vector<std::pair<int, std::string>> answers = {{201, ""}};  // successive; the last repeats
    std::map<std::string, std::string> answerHeaders;
    std::string dir, file;

    void SetUp() override {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            auto [b, err] = gopp::io::ReadAll(*r.Body);
            std::pair<int, std::string> a;
            {
                std::lock_guard lock(mu);
                received.push_back(Received{r.Method.str(), r.URL.Path.str(), r.Header.Get("Authorization").str(), r.Header.Get("Content-Type").str(),
                                            std::string(gopp::asStringView(b)), r.ContentLength});
                a = answers[std::min(received.size() - 1, answers.size() - 1)];
            }
            for (const auto& [k, v] : answerHeaders) w.Header().Set(k, gopp::string(v));
            w.WriteHeader(a.first);
            gopp::io::WriteString(w, a.second);
        }));
        dir = Join(TempDir(), "jolt-put-test-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(dir);
        file = Join(dir, "app-1.0.tar.gz");
        WriteFile(file, "the archive's bytes");
    }
    void TearDown() override {
        server->Close();
        RemoveAll(dir);
    }
    publish::PutJob job(std::vector<std::pair<std::string, Value>> more = {}) {
        auto f = putFields(std::move(more));
        if (!f.contains("url") || f["url"].Plain() == "https://files.example/app/1.0/") f["url"] = Value::String(server->URL.str() + "/app/1.0/");
        auto r = publish::Check(f, "release.upload");
        EXPECT_TRUE(std::holds_alternative<publish::PutJob>(r)) << errorOf(r);
        return std::get<publish::PutJob>(r);
    }
    download::Options options() {
        download::Options o;
        o.transport = server->Client().Transport;
        o.waits = {};
        return o;
    }
};

}  // namespace

TEST_F(HttpPrimitivePutTest, PUBLISH001_TheFileIsSentWithItsLengthAndType) {
    auto r = publish::Put(job(), file, "Bearer s3cr3t", {"s3cr3t"}, options());
    ASSERT_TRUE(std::holds_alternative<publish::Uploaded>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<publish::Uploaded>(r).status, 201);
    ASSERT_EQ(received.size(), 1u);
    EXPECT_EQ(received[0].method, "PUT");
    EXPECT_EQ(received[0].path, "/app/1.0/app-1.0.tar.gz");
    EXPECT_EQ(received[0].authorization, "Bearer s3cr3t");
    EXPECT_EQ(received[0].contentType, "application/octet-stream");
    EXPECT_EQ(received[0].contentLength, static_cast<gopp::int64>(std::string("the archive's bytes").size()));
    EXPECT_EQ(received[0].body, "the archive's bytes");
}

TEST_F(HttpPrimitivePutTest, PUBLISH001_AContentTypeHeaderIsKeptAndNoSecretSendsNoAuthorization) {
    auto r = publish::Put(job({{"headers", Value::Map({{"content-type", Value::String("application/gzip")}})}}), file, "", {}, options());
    ASSERT_TRUE(std::holds_alternative<publish::Uploaded>(r)) << std::get<std::string>(r);
    ASSERT_EQ(received.size(), 1u);
    EXPECT_EQ(received[0].contentType, "application/gzip");
    EXPECT_EQ(received[0].authorization, "");
}

TEST_F(HttpPrimitivePutTest, PUBLISH001_ARedirectIsNotFollowed) {
    answers = {{307, ""}};
    answerHeaders["Location"] = "/elsewhere";
    auto r = publish::Put(job(), file, "Bearer s3cr3t", {"s3cr3t"}, options());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("status 307"), std::string::npos) << std::get<std::string>(r);
    EXPECT_EQ(received.size(), 1u);
}

TEST_F(HttpPrimitivePutTest, PUBLISH001_AStatusInStatusIsSuccess) {
    answers = {{409, "exists"}};
    auto r = publish::Put(job({{"status", Value::List({Value::Int(201), Value::Int(409)})}}), file, "", {}, options());
    ASSERT_TRUE(std::holds_alternative<publish::Uploaded>(r));
    EXPECT_EQ(std::get<publish::Uploaded>(r).status, 409);
}

TEST_F(HttpPrimitivePutTest, PUBLISH001_A403NamesTheSecretShowsAtMost1024BytesAndRedactsTheValue) {
    answers = {{403, "denied for Bearer s3cr3t " + std::string(2000, 'x')}};
    auto j = job({{"secret", Value::String("files_token")}});
    auto r = publish::Put(j, file, "Bearer s3cr3t", {"s3cr3t"}, options());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    const std::string& e = std::get<std::string>(r);
    EXPECT_NE(e.find(j.target), std::string::npos) << e;
    EXPECT_NE(e.find("status 403"), std::string::npos) << e;
    EXPECT_NE(e.find("\"files_token\""), std::string::npos) << e;
    EXPECT_NE(e.find("denied for ****"), std::string::npos) << e;
    EXPECT_EQ(e.find("s3cr3t"), std::string::npos) << e;
    EXPECT_EQ(e.find(std::string(1025, 'x')), std::string::npos) << "at most the first 1024 bytes of the body";
    EXPECT_EQ(received.size(), 1u) << "a 403 isn't retried";
    // Without a secret, the error says none was sent.
    answers = {{401, ""}};
    auto none = publish::Put(job(), file, "", {}, options());
    ASSERT_TRUE(std::holds_alternative<std::string>(none));
    EXPECT_NE(std::get<std::string>(none).find("no secret was sent"), std::string::npos) << std::get<std::string>(none);
}

TEST_F(HttpPrimitivePutTest, PUBLISH001_TransientFailuresAreRetriedRetriesTimes) {
    answers = {{503, ""}, {429, ""}, {201, ""}};
    auto r = publish::Put(job(), file, "", {}, options());
    ASSERT_TRUE(std::holds_alternative<publish::Uploaded>(r)) << std::get<std::string>(r);
    EXPECT_EQ(received.size(), 3u);
    // retries = 0: one attempt; retries = 5: six, the last failure named.
    received.clear();
    answers = {{500, "broken"}};
    auto once = publish::Put(job({{"retries", Value::Int(0)}}), file, "", {}, options());
    ASSERT_TRUE(std::holds_alternative<std::string>(once));
    EXPECT_EQ(received.size(), 1u);
    received.clear();
    auto six = publish::Put(job({{"retries", Value::Int(5)}}), file, "", {}, options());
    ASSERT_TRUE(std::holds_alternative<std::string>(six));
    EXPECT_EQ(received.size(), 6u);
    EXPECT_NE(std::get<std::string>(six).find("6 attempts failed"), std::string::npos) << std::get<std::string>(six);
    EXPECT_NE(std::get<std::string>(six).find("status 500"), std::string::npos) << std::get<std::string>(six);
}

TEST_F(HttpPrimitivePutTest, PUBLISH001_AConnectionFailureIsRetried) {
    // A server that is gone: nothing listens at its address.
    auto gone = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([](gopp::http::ResponseWriter&, gopp::http::Request&) {}));
    const std::string url = gone->URL.str();
    gone->Close();
    auto j = job({{"url", Value::String(url + "/app/1.0/")}});
    auto r = publish::Put(j, file, "", {}, options());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("4 attempts failed"), std::string::npos) << std::get<std::string>(r);
    EXPECT_NE(std::get<std::string>(r).find(url), std::string::npos) << std::get<std::string>(r);
}

// Rule 2: the upload goes through the proxy of HTTPS_PROXY of this
// process's environment (as DOWNLOAD-001 rule 18 says), tunnelled with
// CONNECT, TLS end to end.
TEST_F(HttpPrimitivePutTest, PUBLISH001_Rule2_TheUploadGoesThroughTheProxyOfHTTPS_PROXY) {
    ProxyEnv env;
    ProxyDouble proxy;
    env.Set("HTTPS_PROXY", proxy.URL());
    auto [u, err] = gopp::url::Parse(server->URL.view());
    ASSERT_FALSE(err) << err;
    // example.com: a name the test certificate covers, which isn't a
    // loopback address (never proxied).
    const std::string host = "example.com:" + u.Port().str();
    download::Options o = options();
    o.transport = ProxiedTransportTrusting(*server);
    auto r = publish::Put(job({{"url", Value::String("https://" + host + "/app/1.0/")}}), file, "Bearer s3cr3t", {"s3cr3t"}, o);
    ASSERT_TRUE(std::holds_alternative<publish::Uploaded>(r)) << std::get<std::string>(r);
    ASSERT_EQ(received.size(), 1u);
    EXPECT_EQ(received[0].method, "PUT");
    EXPECT_EQ(received[0].path, "/app/1.0/app-1.0.tar.gz");
    EXPECT_EQ(received[0].body, "the archive's bytes");
    auto got = proxy.Requests();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].method, "CONNECT");
    EXPECT_EQ(got[0].target, host);
}

// Rule 2: the transport http.put gets by default is download::NewTransport,
// the proxy of the environment's: an http:// URL goes to HTTP_PROXY's.
TEST(PUBLISH001, Rule2_APlainHttpUploadGoesThroughTheProxyOfHTTP_PROXY) {
    ProxyEnv env;
    ProxyDouble proxy;
    env.Set("HTTP_PROXY", proxy.URL());
    gopp::sync::Mutex mu;
    std::string method, path, body;
    auto origin = gopp::httptest::NewServer(gopp::make_ptr<gopp::http::HandlerFunc>([&](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        auto [b, err] = gopp::io::ReadAll(*r.Body);
        std::lock_guard lock(mu);
        method = r.Method.str();
        path = r.URL.Path.str();
        body = std::string(gopp::asStringView(b));
        w.WriteHeader(201);
    }));
    auto [u, err] = gopp::url::Parse(origin->URL.view());
    ASSERT_FALSE(err) << err;
    const std::string dir = Join(TempDir(), "jolt-put-proxy-test-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(dir);
    const std::string file = Join(dir, "app-1.0.tar.gz");
    WriteFile(file, "the archive's bytes");
    // origin.test resolves nowhere: only the proxy reaches it.
    auto f = putFields({{"url", Value::String("http://origin.test:" + u.Port().str() + "/app/1.0/")}});
    auto checked = publish::Check(f, "release.upload");
    ASSERT_TRUE(std::holds_alternative<publish::PutJob>(checked)) << errorOf(checked);
    download::Options o;
    o.waits = {};
    auto r = publish::Put(std::get<publish::PutJob>(checked), file, "", {}, o);
    origin->Close();
    RemoveAll(dir);
    ASSERT_TRUE(std::holds_alternative<publish::Uploaded>(r)) << std::get<std::string>(r);
    EXPECT_EQ(method, "PUT");
    EXPECT_EQ(path, "/app/1.0/app-1.0.tar.gz");
    EXPECT_EQ(body, "the archive's bytes");
    auto got = proxy.Requests();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].method, "PUT");
    EXPECT_EQ(got[0].target, "http://origin.test:" + u.Port().str() + "/app/1.0/app-1.0.tar.gz");
}
