// The proxy of Jolt's own requests (DOWNLOAD-001 rule 18): an http job's
// request goes through the proxy of HTTP_PROXY (http://) or HTTPS_PROXY
// (https://) of this process's environment, unless NO_PROXY names its host,
// against a forward proxy served by the test program (proxy_double.hpp).
#include "download/download.hpp"
#include "download/proxy_double.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/net/url.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <string>

using namespace jolt;
using jolt::testing::ProxyDouble;
using jolt::testing::ProxyEnv;

namespace {

const std::string body = "the file's bytes";
// SHA-256 of body.
std::string bodyHash() {
    static const char digits[] = "0123456789abcdef";
    auto sum = gopp::sha256::Sum256(body);
    std::string out;
    for (auto c : sum) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

download::Job get(const std::string& url) {
    download::Job j;
    j.method = "GET";
    j.url = url;
    j.redirect = "follow";
    j.sha256 = bodyHash();
    j.extract = false;
    j.filename = "f.txt";
    return j;
}

std::string port(const gopp::string& serverURL) {
    auto [u, err] = gopp::url::Parse(serverURL.view());
    return u.Port().str();
}

std::string readFile(const std::string& path) {
    auto [b, err] = gopp::os::ReadFile(path);
    return err ? std::string() : std::string(gopp::asStringView(b));
}

class ProxyTest : public ::testing::Test {
protected:
    ProxyEnv env;  // restored at the end
    ProxyDouble proxy;
    gopp::ptr<gopp::httptest::Server> origin;
    std::string dir, file;

    void SetUp() override {
        auto [home, set] = gopp::os::LookupEnv("HOME");
        dir = gopp::filepath::Join(set ? home.str() : std::string("."), ".cache", "jolt-tests",
                                   "proxy-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        (void)gopp::os::RemoveAll(dir);
        ASSERT_FALSE(gopp::os::MkdirAll(dir, 0777));
        file = gopp::filepath::Join(dir, "f.txt").str();
    }
    void TearDown() override {
        if (origin) origin->Close();
        (void)gopp::os::RemoveAll(dir);
    }
    static gopp::ptr<gopp::http::HandlerFunc> serving() {
        return gopp::make_ptr<gopp::http::HandlerFunc>([](gopp::http::ResponseWriter& w, gopp::http::Request&) { gopp::io::WriteString(w, body); });
    }
    download::Options options() {
        download::Options o;
        o.waits = {};
        return o;
    }
};

}  // namespace

// An http:// URL goes to the proxy of HTTP_PROXY, with its absolute URL; the
// transport an http job gets by default is NewTransport's.
TEST_F(ProxyTest, DOWNLOAD001_Rule18_AnHttpURLGoesThroughTheProxyOfHTTP_PROXY) {
    origin = gopp::httptest::NewServer(serving());
    env.Set("HTTP_PROXY", proxy.URL());
    // origin.test resolves nowhere: only the proxy can reach it.
    const std::string url = "http://origin.test:" + port(origin->URL) + "/f.txt";
    auto e = download::Fetch(get(url), file, options());
    ASSERT_FALSE(e) << *e;
    EXPECT_EQ(readFile(file), body);
    auto got = proxy.Requests();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].method, "GET");
    EXPECT_EQ(got[0].target, url);
}

// An https:// URL is tunnelled with CONNECT through the proxy of
// HTTPS_PROXY; TLS is end to end, with the origin's certificate.
TEST_F(ProxyTest, DOWNLOAD001_Rule18_AnHttpsURLIsTunnelledThroughTheProxyOfHTTPS_PROXY) {
    origin = gopp::httptest::NewTLSServer(serving());
    env.Set("HTTPS_PROXY", proxy.URL());
    download::Options o = options();
    o.transport = jolt::testing::ProxiedTransportTrusting(*origin);
    // example.com: a name the test certificate covers.
    const std::string url = "https://example.com:" + port(origin->URL) + "/f.txt";
    auto e = download::Fetch(get(url), file, o);
    ASSERT_FALSE(e) << *e;
    EXPECT_EQ(readFile(file), body);
    auto got = proxy.Requests();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].method, "CONNECT");
    EXPECT_EQ(got[0].target, "example.com:" + port(origin->URL));
}

// HTTP_PROXY doesn't apply to https:// URLs, nor HTTPS_PROXY to http://.
TEST_F(ProxyTest, DOWNLOAD001_Rule18_EachSchemeHasItsOwnVariable) {
    env.Set("HTTPS_PROXY", "http://secure.proxy.test:3128");
    auto t = download::NewTransport();
    auto [httpReq, e1] = gopp::http::NewRequest("GET", "http://files.example/f.txt");
    auto [p1, err1] = t->Proxy(*httpReq);
    EXPECT_FALSE(err1);
    EXPECT_FALSE(p1) << p1->String();
    auto [httpsReq, e2] = gopp::http::NewRequest("GET", "https://files.example/f.txt");
    auto [p2, err2] = t->Proxy(*httpsReq);
    EXPECT_FALSE(err2);
    ASSERT_TRUE(p2);
    EXPECT_EQ(p2->String(), "http://secure.proxy.test:3128");
}

// NO_PROXY names hosts whose requests go directly: a host, its subdomains,
// an address or a network.
TEST_F(ProxyTest, DOWNLOAD001_Rule18_NO_PROXYExcludesItsHosts) {
    env.Set("HTTP_PROXY", "http://proxy.test:3128");
    env.Set("HTTPS_PROXY", "http://proxy.test:3128");
    env.Set("NO_PROXY", "internal.example, 10.0.0.0/8");
    auto t = download::NewTransport();
    for (const auto& [url, proxied] : std::vector<std::pair<std::string, bool>>{
             {"https://internal.example/f.txt", false},
             {"https://mirror.internal.example/f.txt", false},
             {"http://10.1.2.3/f.txt", false},
             {"https://files.example/f.txt", true},
             {"http://127.0.0.1:8080/f.txt", false},  // loopback: never proxied
         }) {
        auto [req, err] = gopp::http::NewRequest("GET", url);
        ASSERT_FALSE(err) << err;
        auto [p, perr] = t->Proxy(*req);
        EXPECT_FALSE(perr) << perr;
        EXPECT_EQ(p.has_value(), proxied) << url;
    }
}

// NO_PROXY's host goes directly, even though HTTP_PROXY is set: the proxy
// receives nothing.
TEST_F(ProxyTest, DOWNLOAD001_Rule18_ARequestToANO_PROXYHostDoesntReachTheProxy) {
    origin = gopp::httptest::NewServer(serving());
    env.Set("HTTP_PROXY", proxy.URL());
    env.Set("NO_PROXY", "origin.test");
    const std::string url = "http://origin.test:" + port(origin->URL) + "/f.txt";
    auto e = download::Fetch(get(url), file, options());
    EXPECT_TRUE(e) << "origin.test resolves nowhere without the proxy";
    EXPECT_TRUE(proxy.Requests().empty());
}

// The proxy URL's user and password become a Basic Proxy-Authorization
// header, which the origin never sees.
TEST_F(ProxyTest, DOWNLOAD001_Rule18_TheProxyURLsUserInfoAuthenticatesToTheProxy) {
    std::string seen = "unset";
    origin = gopp::httptest::NewServer(gopp::make_ptr<gopp::http::HandlerFunc>([&seen](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        seen = r.Header.Get("Proxy-Authorization").str();
        gopp::io::WriteString(w, body);
    }));
    std::string withUser = proxy.URL();
    withUser.insert(std::string("http://").size(), "jolt:s3cr3t@");
    env.Set("HTTP_PROXY", withUser);
    const std::string url = "http://origin.test:" + port(origin->URL) + "/f.txt";
    auto e = download::Fetch(get(url), file, options());
    ASSERT_FALSE(e) << *e;
    auto got = proxy.Requests();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].proxyAuthorization, "Basic am9sdDpzM2NyM3Q=");  // jolt:s3cr3t
    EXPECT_EQ(seen, "");
}

// The variables aren't part of the fingerprint: the job's influences are
// the same with and without them.
TEST_F(ProxyTest, DOWNLOAD001_Rule18_TheVariablesArentPartOfTheFingerprint) {
    const auto j = get("https://files.example/f.txt");
    const auto without = download::Influences(j);
    env.Set("HTTPS_PROXY", "http://proxy.test:3128");
    env.Set("NO_PROXY", "internal.example");
    EXPECT_EQ(download::Influences(j), without);
}
