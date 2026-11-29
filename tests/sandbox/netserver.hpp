// A TCP server the tests run on a non-loopback address of the machine, for
// jobs with network access (SANDBOX-004): the tests need no internet.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace jolt::testing {

// A non-loopback IPv4 address of this machine: the local address of a UDP
// socket connected to a routable address (which sends nothing), or else
// that of the first interface that is up and isn't a loopback. Nothing if
// the machine has none, as inside a sandbox without network.
inline std::optional<std::string> NonLoopbackAddress() {
    auto text = [](const in_addr& a) -> std::optional<std::string> {
        if ((ntohl(a.s_addr) >> 24) == 127 || a.s_addr == 0) return std::nullopt;
        char buf[INET_ADDRSTRLEN];
        if (!::inet_ntop(AF_INET, &a, buf, sizeof buf)) return std::nullopt;
        return std::string(buf);
    };
    int s = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s >= 0) {
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(53);
        ::inet_pton(AF_INET, "192.0.2.1", &to.sin_addr);  // TEST-NET-1: routed by the default route, never reached
        sockaddr_in local{};
        socklen_t n = sizeof local;
        std::optional<std::string> found;
        if (::connect(s, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0 &&
            ::getsockname(s, reinterpret_cast<sockaddr*>(&local), &n) == 0) {
            found = text(local.sin_addr);
        }
        ::close(s);
        if (found) return found;
    }
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return std::nullopt;
    std::optional<std::string> found;
    for (ifaddrs* i = all; i && !found; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        found = text(reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr);
    }
    ::freeifaddrs(all);
    return found;
}

// Listens on an address, port chosen by the system, and sends each
// connection reply, then closes it; counts the connections.
class TcpServer {
public:
    TcpServer(const std::string& address, std::string reply) : reply_(std::move(reply)) {
        fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0) return;
        int one = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = 0;
        ::inet_pton(AF_INET, address.c_str(), &a.sin_addr);
        socklen_t n = sizeof a;
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(fd_, 16) != 0 ||
            ::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &n) != 0) {
            ::close(fd_);
            fd_ = -1;
            return;
        }
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~TcpServer() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        if (fd_ >= 0) ::close(fd_);
    }
    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    bool Ok() const { return fd_ >= 0; }
    std::uint16_t Port() const { return port_; }
    int Connections() const { return connections_; }

private:
    void serve() {
        while (!stop_) {
            pollfd p{fd_, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) continue;
            int c = ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (c < 0) continue;
            ++connections_;
            ssize_t w = ::write(c, reply_.data(), reply_.size());
            (void)w;
            ::close(c);
        }
    }

    std::string reply_;
    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> connections_{0};
    std::thread thread_;
};

}  // namespace jolt::testing
