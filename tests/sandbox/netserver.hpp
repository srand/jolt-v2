// A TCP server the tests run on a non-loopback address of the machine, for
// jobs with network access (SANDBOX-004): the tests need no internet.
#pragma once

#include <gopp/chan.hpp>
#include <gopp/net.hpp>
#include <gopp/runtime.hpp>

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace jolt::testing {

// A non-loopback IPv4 address of this machine: the local address of a UDP
// socket connected to a routable address (which sends nothing), or else
// that of the first interface that is up and isn't a loopback. Nothing if
// the machine has none, as inside a sandbox without network.
inline std::optional<std::string> NonLoopbackAddress() {
    namespace net = gopp::net;
    auto text = [](const net::IP& ip) -> std::optional<std::string> {
        net::IP v4 = ip.To4();
        if (v4.size() != 4 || v4[0] == 127 || v4.IsUnspecified()) return std::nullopt;
        return std::string(v4.String().view());
    };
    // TEST-NET-1: routed by the default route, never reached.
    if (auto [c, err] = net::Dial("udp", "192.0.2.1:53"); !err) {
        std::optional<std::string> found;
        if (auto* a = dynamic_cast<const net::UDPAddr*>(c->LocalAddr().get())) found = text(a->IP);
        c->Close();
        if (found) return found;
    }
    auto [ifaces, err] = net::Interfaces();
    if (err) return std::nullopt;
    for (const auto& i : ifaces) {
        if (!(i.Flags & net::FlagUp) || (i.Flags & net::FlagLoopback)) continue;
        auto [addrs, aerr] = i.Addrs();
        for (const auto& a : addrs) {
            if (auto* n = dynamic_cast<const net::IPNet*>(a.get())) {
                if (auto found = text(n->IP)) return found;
            }
        }
    }
    return std::nullopt;
}

// Listens on an address, port chosen by the system, and sends each
// connection reply, then closes it; counts the connections.
class TcpServer {
public:
    TcpServer(const std::string& address, std::string reply) : reply_(std::move(reply)) {
        auto [ln, err] = gopp::net::Listen("tcp", gopp::net::JoinHostPort(address, "0"));
        if (err) return;
        auto* a = dynamic_cast<const gopp::net::TCPAddr*>(ln->Addr().get());
        if (!a) {
            ln->Close();
            return;
        }
        ln_ = ln;
        port_ = static_cast<std::uint16_t>(a->Port);
        gopp::go([this, ln, done = done_] {
            serve(ln);
            done.close();
        });
    }
    ~TcpServer() {
        if (!ln_) return;
        ln_->Close();
        done_.recv();
    }
    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    bool Ok() const { return bool(ln_); }
    std::uint16_t Port() const { return port_; }
    int Connections() const { return connections_; }

private:
    // Serves until the listener is closed.
    void serve(const gopp::ptr<gopp::net::Listener>& ln) {
        for (;;) {
            auto [c, err] = ln->Accept();
            if (err) return;
            ++connections_;
            c->Write(gopp::as_bytes(std::string_view(reply_)));
            c->Close();
        }
    }

    std::string reply_;
    gopp::ptr<gopp::net::Listener> ln_;
    std::uint16_t port_ = 0;
    std::atomic<int> connections_{0};
    gopp::chan<bool> done_ = gopp::make_chan<bool>();
};

}  // namespace jolt::testing
