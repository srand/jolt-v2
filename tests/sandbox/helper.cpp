#include "sandbox/helper.hpp"

#include "ident/run.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/io.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

extern char** environ;

namespace jolt::testing {

namespace fs = std::filesystem;

namespace {

int fail(const std::string& what) {
    std::cout.flush();
    std::cerr << what << ": " << std::strerror(errno) << "\n";
    return 1;
}

std::string readAll(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

int untar(const fs::path& tarball, const fs::path& dir) {
    using namespace gopp;
    std::string data = readAll(tarball);
    auto tr = tar::NewReader(bytes::NewReader(toBytes(data)));
    for (;;) {
        auto [hdr, err] = tr->Next();
        if (err == io::EOF_) return 0;
        if (err) {
            std::cerr << tarball.string() << ": " << err.Error().str() << "\n";
            return 1;
        }
        fs::path to = dir / std::string(hdr.Name);
        std::error_code ec;
        if (hdr.Typeflag == tar::TypeDir) {
            fs::create_directories(to, ec);
            continue;
        }
        fs::create_directories(to.parent_path(), ec);
        auto [contents, rerr] = io::ReadAll(*tr);
        if (rerr) {
            std::cerr << tarball.string() << ": " << rerr.Error().str() << "\n";
            return 1;
        }
        std::ofstream(to, std::ios::binary) << asStringView(contents);
    }
}

int run(const std::vector<std::string>& a) {
    auto need = [&](std::size_t n) {
        if (a.size() < n) {
            std::cerr << "__jolt-test " << (a.empty() ? "" : a[0]) << ": missing arguments\n";
            std::exit(2);
        }
    };
    need(1);
    const std::string& cmd = a[0];
    if (cmd == "copy") {
        need(3);
        std::error_code ec;
        if (!fs::copy_file(a[1], a[2], fs::copy_options::overwrite_existing, ec)) {
            std::cerr << a[1] << ": " << ec.message() << "\n";
            return 1;
        }
        return 0;
    }
    if (cmd == "exists") {
        need(2);
        std::error_code ec;
        std::cout << (fs::exists(a[1], ec) ? "visible" : "missing") << "\n";
        return 0;
    }
    if (cmd == "write") {
        bool append = false;
        std::size_t k = 1;
        for (; k < a.size() && a[k].starts_with("--"); ++k) {
            if (a[k] == "--append") append = true;
            else if (a[k] == "--sleep" && k + 1 < a.size()) std::this_thread::sleep_for(std::chrono::duration<double>(std::stod(a[++k])));
        }
        if (k + 2 > a.size()) {
            std::cerr << "__jolt-test write: missing arguments\n";
            return 2;
        }
        int fd = ::open(a[k].c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (append ? O_APPEND : O_TRUNC), 0644);
        if (fd < 0) return fail(a[k]);
        std::string text = a[k + 1] + "\n";
        bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
        ::close(fd);
        return ok ? 0 : fail(a[k]);
    }
    if (cmd == "read") {
        need(2);
        std::ifstream f(a[1], std::ios::binary);
        if (!f) return fail(a[1]);
        std::cout << f.rdbuf();
        return 0;
    }
    if (cmd == "exit") {
        need(4);
        std::cout << a[1] << "\n";
        std::cout.flush();
        std::cerr << a[2] << "\n";
        return std::stoi(a[3]);
    }
    if (cmd == "env") {
        for (char** e = environ; *e; ++e) std::cout << *e << "\n";
        return 0;
    }
    if (cmd == "ids") {
        std::cout << ::getuid() << "\n" << ::getgid() << "\n";
        return 0;
    }
    if (cmd == "procs") {
        int n = 0;
        for (const auto& e : fs::directory_iterator("/proc")) {
            std::string name = e.path().filename().string();
            if (!name.empty() && std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; })) ++n;
        }
        std::cout << n << "\n";
        return 0;
    }
    if (cmd == "nproc") {
        cpu_set_t set;
        CPU_ZERO(&set);
        if (::sched_getaffinity(0, sizeof set, &set) != 0) return fail("sched_getaffinity");
        std::cout << CPU_COUNT(&set) << "\n";
        return 0;
    }
    if (cmd == "devices") {
        // As a shell's > opens them: with O_CREAT (SANDBOX-002).
        for (const char* dev : {"/dev/null", "/dev/zero"}) {
            int fd = ::open(dev, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd < 0) return fail(dev);
            bool ok = ::write(fd, "x\n", 2) == 2;
            ::close(fd);
            if (!ok) return fail(dev);
        }
        int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0) return fail("/dev/urandom");
        char buf[16];
        ssize_t n = ::read(fd, buf, sizeof buf);
        ::close(fd);
        std::cout << n << "\n";
        return n == 16 ? 0 : 1;
    }
    if (cmd == "connect") {
        need(3);
        int s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s < 0) return fail("socket");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<std::uint16_t>(std::stoi(a[2])));
        ::inet_pton(AF_INET, a[1].c_str(), &addr.sin_addr);
        int r = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        int e = errno;
        ::close(s);
        if (r == 0) {
            std::cout << "connected\n";
            return 0;
        }
        std::cout << std::strerror(e) << "\n";
        return 1;
    }
    if (cmd == "fetch" || cmd == "probe") {
        need(4);
        // What the server sends, or why connecting failed (SANDBOX-004).
        std::string got;
        int s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s < 0) return fail("socket");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<std::uint16_t>(std::stoi(a[2])));
        ::inet_pton(AF_INET, a[1].c_str(), &addr.sin_addr);
        bool ok = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0;
        int e = errno;
        if (ok) {
            char buf[256];
            for (ssize_t n; (n = ::read(s, buf, sizeof buf)) > 0;) got.append(buf, static_cast<std::size_t>(n));
        } else {
            got = std::string("error: ") + std::strerror(e) + "\n";
        }
        ::close(s);
        std::ofstream(a[3], std::ios::binary) << got;
        if (!ok && cmd == "fetch") {
            std::cout << "can't connect to " << a[1] << ":" << a[2] << ": " << std::strerror(e) << "\n";
            return 1;
        }
        return 0;
    }
    if (cmd == "link") {
        need(2);
        std::error_code ec;
        if (fs::is_symlink(a[1], ec)) std::cout << "link\n";
        std::cout << fs::canonical(a[1], ec).string() << "\n" << readAll(a[1]);
        return 0;
    }
    if (cmd == "sleep") {
        need(2);
        std::this_thread::sleep_for(std::chrono::duration<double>(std::stod(a[1])));
        return 0;
    }
    if (cmd == "print-sleep") {
        need(3);
        std::cout << a[1] << std::endl;
        std::this_thread::sleep_for(std::chrono::duration<double>(std::stod(a[2])));
        return 0;
    }
    if (cmd == "ignore-term" || cmd == "on-term") {
        need(2);
        if (cmd == "ignore-term") {
            ::signal(SIGTERM, SIG_IGN);
        } else {
            ::signal(SIGTERM, [](int) {
                const char msg[] = "terminating\n";
                if (::write(1, msg, sizeof msg - 1) < 0) {}
                ::_exit(0);
            });
        }
        std::cout << "started" << std::endl;
        // Sleeps in steps, so that a signal handler runs promptly.
        auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(std::stod(a[1]));
        while (std::chrono::steady_clock::now() < until) ::usleep(10000);
        return 0;
    }
    if (cmd == "spawn-sleep") {
        need(2);
        pid_t pid = ::fork();
        if (pid < 0) return fail("fork");
        if (pid == 0) {
            std::string self = fs::read_symlink("/proc/self/exe").string();
            ::execl(self.c_str(), self.c_str(), helperArg, "sleep", a[1].c_str(), static_cast<char*>(nullptr));
            ::_exit(127);
        }
        std::cout << "started\n";
        return 0;
    }
    if (cmd == "untar") {
        need(3);
        return untar(a[1], a[2]);
    }
    std::cerr << "__jolt-test: unknown command " << cmd << "\n";
    return 2;
}

}  // namespace

std::optional<int> HelperMain(int argc, char** argv) {
    // As "nix-store": one that fails, for DIST-005's error (S13).
    if (argc >= 1 && fs::path(argv[0]).filename() == "nix-store") {
        std::cerr << "error: fake nix-store failure\nsecond line\n";
        return 3;
    }
    if (argc < 2 || std::strcmp(argv[1], helperArg) != 0) return std::nullopt;
    std::vector<std::string> a(argv + 2, argv + argc);
    int code = run(a);
    std::cout.flush();
    return code;
}

std::optional<fs::path> OnPath(const std::string& name) {
    const char* path = std::getenv("PATH");
    std::string p = path ? path : "";
    for (std::size_t a = 0; a <= p.size();) {
        std::size_t c = p.find(':', a);
        if (c == std::string::npos) c = p.size();
        if (c > a) {
            fs::path cand = fs::path(p.substr(a, c - a)) / name;
            std::error_code ec;
            if (fs::is_regular_file(cand, ec)) return cand;
        }
        a = c + 1;
    }
    return std::nullopt;
}

fs::path HelperProgram() { return fs::canonical("/proc/self/exe"); }

std::vector<std::string> Helper(std::vector<std::string> command) {
    command.insert(command.begin(), {HelperProgram().string(), helperArg});
    return command;
}

std::vector<sandbox::Mount> HelperMounts() {
    std::vector<sandbox::Mount> out = {{HelperProgram(), false}};
    for (const auto& lib : ident::SharedLibraries(HelperProgram())) out.push_back({lib, false});
    std::error_code ec;
    if (fs::exists("/etc/ld.so.cache", ec)) out.push_back({"/etc/ld.so.cache", false});
    return out;
}

fs::path HelperOnPath() {
    static std::once_flag once;
    static fs::path dir;
    std::call_once(once, [] {
        const char* home = std::getenv("HOME");
        dir = fs::path(home ? home : ".") / ".cache/jolt-tests" / ("bin-" + std::to_string(::getpid()));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        fs::create_symlink(HelperProgram(), dir / "jolttest", ec);
        const char* path = std::getenv("PATH");
        std::string p = dir.string() + (path && *path ? std::string(":") + path : std::string());
        ::setenv("PATH", p.c_str(), 1);
        std::atexit([] {
            std::error_code e;
            fs::remove_all(dir, e);
        });
    });
    return dir;
}

}  // namespace jolt::testing
