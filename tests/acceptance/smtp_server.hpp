// An SMTP server inside the test program for the email report's tests
// (ENGINE-015): on a loopback port, with implicit TLS or plain with or
// without STARTTLS, AUTH PLAIN, and recipients it refuses; it records each
// session's envelope, message and TLS. Never a real mail server.
#pragma once

#include "acceptance/mailcert.hpp"

#include <gopp/chan.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/encoding/base64.hpp>
#include <gopp/io.hpp>
#include <gopp/net.hpp>
#include <gopp/net/textproto.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace jolt::testing {

class SmtpServer {
public:
    struct Session {
        bool tls = false;
        std::string from;
        std::vector<std::string> rcpt;   // the accepted recipients
        std::string data;                // the message, with \n line ends
        std::optional<std::string> auth_user, auth_pass;
        std::vector<std::string> commands;
    };

    bool starttls = true;        // offered by a plain server
    std::set<std::string> refuse;  // recipients answered with 550
    std::string password = "secret";  // AUTH PLAIN's
    bool silent = false;         // accepts and never greets
    bool tls12_only = false;     // its TLS stops at 1.2

    ~SmtpServer() { Close(); }

    // Starts listening, on two ports: one that speaks plain SMTP (and
    // offers STARTTLS), Addr(), and one that starts with TLS, as smtps,
    // TLSAddr(). Returns Addr(), or nothing if it can't listen.
    std::string Start() {
        for (bool tls : {false, true}) {
            auto [ln, err] = gopp::net::Listen("tcp", "127.0.0.1:0");
            if (err) return {};
            (tls ? tlsLn_ : ln_) = ln;
            (tls ? tlsAddr_ : addr_) = std::string(ln->Addr()->String().view());
            gopp::go([this, ln, tls] {
                for (;;) {
                    auto [c, aerr] = ln->Accept();
                    if (aerr) return;
                    wg_.Add(1);
                    gopp::go([this, c, tls] {
                        serve(c, tls);
                        wg_.Done();
                    });
                }
            });
        }
        return addr_;
    }
    void Close() {
        if (ln_ || tlsLn_) {
            if (ln_) ln_->Close();
            if (tlsLn_) tlsLn_->Close();
            ln_ = nullptr;
            tlsLn_ = nullptr;
            wg_.Wait();
        }
    }
    const std::string& Addr() const { return addr_; }
    const std::string& TLSAddr() const { return tlsAddr_; }
    std::vector<Session> Sessions() {
        std::lock_guard g(mu_);
        return sessions_;
    }
    // The sessions that delivered a message.
    std::vector<Session> Messages() {
        std::vector<Session> out;
        for (auto& s : Sessions()) {
            if (!s.data.empty()) out.push_back(s);
        }
        return out;
    }

    static gopp::tls::Config ServerTLS(bool tls12_only = false) {
        auto [cert, err] = gopp::tls::X509KeyPair(mailcert::localhostCert, mailcert::localhostKey);
        gopp::tls::Config cfg;
        if (!err) cfg.Certificates = {cert};
        cfg.MinVersion = gopp::tls::VersionTLS12;
        if (tls12_only) cfg.MaxVersion = gopp::tls::VersionTLS12;
        return cfg;
    }

private:
    struct rwc final : gopp::io::ReadWriteCloser {
        explicit rwc(gopp::ptr<gopp::net::Conn> c) : c_(std::move(c)) {}
        std::pair<gopp::isize, gopp::error> Read(std::span<gopp::byte> p) override { return c_->Read(p); }
        std::pair<gopp::isize, gopp::error> Write(std::span<const gopp::byte> p) override { return c_->Write(p); }
        gopp::error Close() override { return c_->Close(); }
        gopp::ptr<gopp::net::Conn> c_;
    };

    void serve(gopp::ptr<gopp::net::Conn> c, bool implicit_tls) {
        Session s;
        bool recorded = false;
        c->SetDeadline(gopp::time::Now().Add(gopp::time::Duration(std::chrono::seconds(60))));
        if (silent) {
            // Reads what comes, never answering, until the client gives up.
            gopp::byte b[512];
            for (;;) {
                auto [n, err] = c->Read(b);
                if (err) break;
            }
            c->Close();
            return;
        }
        if (implicit_tls) {
            c = gopp::tls::Server(c, ServerTLS(tls12_only));
            s.tls = true;
        }
        auto text = gopp::textproto::NewConn(gopp::make_ptr<rwc>(c));
        text->PrintfLine("220 mail.example.com ESMTP test");
        for (;;) {
            auto [line, err] = text->ReadLine();
            if (err) break;
            std::string l(line.view());
            s.commands.push_back(l);
            std::string verb = l.substr(0, l.find(' '));
            if (verb == "EHLO") {
                text->PrintfLine("250-mail.example.com greets you");
                if (starttls && !s.tls) text->PrintfLine("250-STARTTLS");
                text->PrintfLine("250-AUTH PLAIN");
                text->PrintfLine("250 8BITMIME");
            } else if (verb == "STARTTLS") {
                text->PrintfLine("220 go ahead");
                c = gopp::tls::Server(c, ServerTLS(tls12_only));
                text = gopp::textproto::NewConn(gopp::make_ptr<rwc>(c));
                s.tls = true;
            } else if (verb == "AUTH" && l.starts_with("AUTH PLAIN ")) {
                auto [b, derr] = gopp::base64::StdEncoding.DecodeString(l.substr(11));
                std::string parts(gopp::asStringView(b));
                auto p1 = parts.find('\0');
                auto p2 = parts.find('\0', p1 + 1);
                if (p1 == std::string::npos || p2 == std::string::npos) {
                    text->PrintfLine("501 malformed");
                    continue;
                }
                s.auth_user = parts.substr(p1 + 1, p2 - p1 - 1);
                s.auth_pass = parts.substr(p2 + 1);
                if (*s.auth_pass == password) {
                    text->PrintfLine("235 2.7.0 Authentication successful");
                } else {
                    text->PrintfLine("535 5.7.8 Authentication credentials invalid");
                }
            } else if (verb == "MAIL") {
                s.from = l;
                text->PrintfLine("250 OK");
            } else if (verb == "RCPT") {
                auto lt = l.find('<'), gt = l.rfind('>');
                std::string a = lt != std::string::npos && gt != std::string::npos ? l.substr(lt + 1, gt - lt - 1) : l;
                if (refuse.contains(a)) {
                    text->PrintfLine("550 5.1.1 no such user");
                } else {
                    s.rcpt.push_back(a);
                    text->PrintfLine("250 OK");
                }
            } else if (verb == "DATA") {
                text->PrintfLine("354 go ahead");
                auto [b, rerr] = text->ReadDotBytes();
                s.data = std::string(gopp::asStringView(b));
                text->PrintfLine("250 OK queued");
            } else if (verb == "QUIT") {
                // Recorded before the reply: once the client has read it,
                // its caller may look at the messages at once.
                {
                    std::lock_guard g(mu_);
                    sessions_.push_back(s);
                }
                recorded = true;
                text->PrintfLine("221 bye");
                break;
            } else {
                text->PrintfLine("502 unrecognized");
            }
        }
        c->Close();
        if (recorded) return;
        std::lock_guard g(mu_);
        sessions_.push_back(std::move(s));
    }

    gopp::ptr<gopp::net::Listener> ln_, tlsLn_;
    std::string addr_, tlsAddr_;
    gopp::sync::WaitGroup wg_;
    gopp::sync::Mutex mu_;
    std::vector<Session> sessions_;
};

}  // namespace jolt::testing
