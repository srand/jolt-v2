// A forward proxy served by the test program, for the tests of the proxy of
// Jolt's own requests (DOWNLOAD-001 rule 18, PUBLISH-001 rule 2): it
// tunnels CONNECT requests (https) and forwards requests of absolute http
// URLs, and records each. Every host it is asked for resolves to
// 127.0.0.1, with the port asked for: a test names its loopback server by a
// name such as example.com (which the test certificate covers) so that the
// request isn't one of the loopback ones a proxy never carries.
#pragma once

#include "download/download.hpp"

#include <gopp/chan.hpp>
#include <gopp/io.hpp>
#include <gopp/net.hpp>
#include <gopp/net/http.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace jolt::testing {

class ProxyDouble {
public:
    // A request the proxy received: CONNECT host:port, or the method and
    // the absolute URL; with its Proxy-Authorization header.
    struct Received {
        std::string method, target, proxyAuthorization;
    };

    ProxyDouble() {
        server_ = gopp::httptest::NewServer(
            gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) { serve(w, r); }));
    }
    ~ProxyDouble() { server_->Close(); }

    // "http://127.0.0.1:<port>"
    std::string URL() const { return server_->URL.str(); }

    std::vector<Received> Requests() {
        std::lock_guard l(mu_);
        return received_;
    }

private:
    // host:port as asked, at 127.0.0.1.
    static std::string loopback(const std::string& hostport) {
        auto [host, port, err] = gopp::net::SplitHostPort(hostport);
        return "127.0.0.1:" + (err ? std::string("80") : port.str());
    }

    void serve(gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        {
            std::lock_guard l(mu_);
            received_.push_back(Received{r.Method.str(), r.Method == "CONNECT" ? r.URL.Host.str() : r.URL.String().str(),
                                         r.Header.Get("Proxy-Authorization").str()});
        }
        if (r.Method == "CONNECT") return tunnel(w, r);
        forward(w, r);
    }

    static void tunnel(gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        auto [target, derr] = gopp::net::Dial("tcp", loopback(r.URL.Host.str()));
        if (derr) {
            w.WriteHeader(502);
            return;
        }
        auto [client, brw, err] = dynamic_cast<gopp::http::Hijacker&>(w).Hijack();
        if (err) {
            target->Close();
            return;
        }
        gopp::io::WriteString(*client, "HTTP/1.1 200 Connection established\r\n\r\n");
        gopp::go([target, client] {
            gopp::io::Copy(*target, *client);
            target->Close();
        });
        gopp::go([target, client] {
            gopp::io::Copy(*client, *target);
            client->Close();
        });
    }

    // An absolute http URL: sent on to 127.0.0.1, its answer copied back.
    void forward(gopp::http::ResponseWriter& w, gopp::http::Request& r) {
        if (r.URL.Scheme != "http") {
            w.WriteHeader(400);
            return;
        }
        auto [req, err] = gopp::http::NewRequest(r.Method.view(), "http://" + loopback(r.URL.Host.str()) + r.URL.RequestURI().str(), r.Body);
        if (err) {
            w.WriteHeader(400);
            return;
        }
        req->ContentLength = r.ContentLength;
        for (auto& e : r.Header) {
            if (e.key != "Proxy-Authorization") req->Header.Add(e.key, e.value);
        }
        req->Host = r.URL.Host;
        auto [resp, rerr] = direct_->RoundTrip(*req);
        if (rerr) {
            w.WriteHeader(502);
            return;
        }
        for (auto& e : resp->Header) w.Header().Add(e.key, e.value);
        w.WriteHeader(resp->StatusCode);
        gopp::io::Copy(w, *resp->Body);
        resp->Body->Close();
    }

    gopp::ptr<gopp::httptest::Server> server_;
    gopp::ptr<gopp::http::Transport> direct_ = gopp::make_ptr<gopp::http::Transport>();
    gopp::sync::Mutex mu_;
    std::vector<Received> received_;
};

// Sets the proxy variables of this process's environment for a test and
// restores them at its end.
class ProxyEnv {
public:
    ProxyEnv() {
        for (const char* k : {"HTTP_PROXY", "http_proxy", "HTTPS_PROXY", "https_proxy", "NO_PROXY", "no_proxy", "REQUEST_METHOD"}) {
            saved_.push_back({k, gopp::os::LookupEnv(k)});
            gopp::os::Unsetenv(k);
        }
    }
    ~ProxyEnv() {
        for (auto& [k, v] : saved_) {
            if (v.second) gopp::os::Setenv(k, v.first.view());
            else gopp::os::Unsetenv(k);
        }
    }
    void Set(const std::string& k, const std::string& v) { gopp::os::Setenv(k, v); }

private:
    std::vector<std::pair<std::string, std::pair<gopp::string, bool>>> saved_;
};

// download::NewTransport (the proxy of the environment), trusting the test
// certificate of server, as its own client does.
inline gopp::ptr<gopp::http::Transport> ProxiedTransportTrusting(gopp::httptest::Server& server) {
    auto t = download::NewTransport();
    if (auto own = gopp::dynamic_pointer_cast<gopp::http::Transport>(server.Client().Transport)) t->TLSClientConfig = own->TLSClientConfig;
    return t;
}

}  // namespace jolt::testing
