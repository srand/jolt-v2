#include "sandbox/helper.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"

#include "dist/testcert.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/io.hpp>
#include <gopp/net.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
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

// n fibers that each open TLS connections to a server of this process and
// free them, one after another, until the process ends; the command returns
// while they run, as a client's connection fibers may still run when main
// returns. Freeing a connection frees its SSL, its SSL_CTX and the RSA key
// of its root certificate: OpenSSL must not be torn down under them while
// the process exits (a nil pointer in CRYPTO_free_ex_data, via SSL_free).
int tlsExit(int n) {
    namespace tls = gopp::tls;
    auto [cert, cerr] = tls::X509KeyPair(testcert::localhostCert, testcert::localhostKey);
    if (cerr) return std::cerr << "tls-exit: " << cerr.Error().str() << "\n", 1;
    tls::Config server;
    server.Certificates.push_back(cert);
    auto [ln, lerr] = tls::Listen("tcp", "127.0.0.1:0", server);
    if (lerr) return std::cerr << "tls-exit: " << lerr.Error().str() << "\n", 1;
    std::string addr(ln->Addr()->String().view());
    gopp::go([ln] {
        for (;;) {
            auto [c, err] = ln->Accept();
            if (err) return;
            gopp::go([c] {
                std::array<gopp::byte, 64> buf{};
                while (!c->Read(buf).second) {}
            });
        }
    });
    auto connected = gopp::make_chan<bool>(n);
    for (int i = 0; i < n; ++i) {
        gopp::go([addr, connected] {
            for (bool first = true;; first = false) {
                // A configuration of its own: each connection has its own
                // SSL_CTX, freed with it.
                tls::Config client;
                client.RootCAs = gopp::x509::NewCertPool();
                client.RootCAs->AppendCertsFromPEM(testcert::localhostCert);
                auto [c, err] = tls::Dial("tcp", addr, client);
                if (first) connected.send(!err);
                if (err) return;
                c->Close();
            }
        });
    }
    for (int i = 0; i < n; ++i) {
        if (!connected.recv()) return std::cerr << "tls-exit: can't connect\n", 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return 0;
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
        if (a.size() > 1) std::ofstream(a[1], std::ios::binary) << "";  // an output to declare
        return 0;
    }
    if (cmd == "getenv") {
        // Writes a variable's value to a file, or "unset" (SANDBOX-007).
        need(3);
        const char* v = std::getenv(a[1].c_str());
        std::ofstream(a[2], std::ios::binary) << (v ? v : "unset");
        return 0;
    }
    if (cmd == "open") {
        // Opens a path for reading and writing, as a program that uses a
        // device does (SANDBOX-005, SANDBOX-006), and writes "opened" or
        // "error: <why>" to a file.
        need(3);
        int fd = ::open(a[1].c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        std::string what = fd >= 0 ? std::string("opened") : "error: " + std::string(std::strerror(errno));
        if (fd >= 0 && a.size() > 3) {
            std::string text = a[3] + "\n";
            if (::write(fd, text.data(), text.size()) != static_cast<ssize_t>(text.size())) what = "error: " + std::string(std::strerror(errno));
        }
        if (fd >= 0) ::close(fd);
        std::ofstream(a[2], std::ios::binary) << what << "\n";
        return 0;
    }
    if (cmd == "interval") {
        // Sleeps, and writes when it started and ended, in nanoseconds of
        // the machine's monotonic clock: "<start> <end>".
        need(3);
        auto now = [] {
            timespec ts;
            ::clock_gettime(CLOCK_MONOTONIC, &ts);
            return static_cast<long long>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
        };
        long long start = now();
        std::this_thread::sleep_for(std::chrono::duration<double>(std::stod(a[2])));
        long long end = now();
        std::ofstream(a[1], std::ios::binary) << start << " " << end << "\n";
        return 0;
    }
    if (cmd == "jobserver") {
        // As make inside a job (ENGINE-005): writes MAKEFLAGS to the file,
        // and, if it names a jobserver fifo:<path>, takes a slot from it
        // and gives it back, writing "token" then.
        need(2);
        const char* mf = std::getenv("MAKEFLAGS");
        std::string flags = mf ? mf : "";
        std::ofstream out(a[1], std::ios::binary);
        out << "MAKEFLAGS=" << flags << "\n";
        auto at = flags.find("--jobserver-auth=fifo:");
        if (at == std::string::npos) return 0;
        std::string path = flags.substr(at + std::strlen("--jobserver-auth=fifo:"));
        path = path.substr(0, path.find(' '));
        int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return fail(path);
        unsigned char byte;
        for (int tries = 0;; ++tries) {
            if (::read(fd, &byte, 1) == 1) break;
            if (tries > 1000) return fail("no token from " + path);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        bool ok = ::write(fd, &byte, 1) == 1;
        ::close(fd);
        out << "token\n";
        return ok ? 0 : fail(path);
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
    if (cmd == "tree") {
        // tree <dir> <entry>...: "path=text" writes a file, "path->target"
        // makes a symbolic link, "path/" a directory; parents are made.
        need(2);
        for (std::size_t k = 2; k < a.size(); ++k) {
            const std::string& e = a[k];
            std::error_code ec;
            if (auto arrow = e.find("->"); arrow != std::string::npos) {
                fs::path to = fs::path(a[1]) / e.substr(0, arrow);
                fs::create_directories(to.parent_path(), ec);
                fs::create_symlink(e.substr(arrow + 2), to, ec);
                if (ec) return fail(to.string());
            } else if (auto eq = e.find('='); eq != std::string::npos) {
                fs::path to = fs::path(a[1]) / e.substr(0, eq);
                fs::create_directories(to.parent_path(), ec);
                std::ofstream(to, std::ios::binary) << e.substr(eq + 1);
            } else {
                fs::create_directories(fs::path(a[1]) / e, ec);
            }
        }
        return 0;
    }
    if (cmd == "readlink") {
        // readlink <out> <path> [<rel>]: writes "link -> <target>: <content>"
        // or "file: <content>" of path (or path/rel) to out.
        need(3);
        std::error_code ec;
        fs::path p = a.size() > 3 ? fs::path(a[2]) / a[3] : fs::path(a[2]);
        std::ofstream o(a[1], std::ios::binary);
        if (fs::is_symlink(p, ec)) o << "link -> " << fs::read_symlink(p, ec).string() << ": " << readAll(p) << "\n";
        else o << "file: " << readAll(p) << "\n";
        return 0;
    }
    if (cmd == "lsdirs") {
        // lsdirs <out> <dir>...: each dir by its name, and every entry
        // below it as name/path, sorted; "path/" for a directory,
        // "path/ (empty)" for an empty one (CACHE-005).
        need(2);
        std::vector<std::string> lines;
        auto dirLine = [](const fs::path& p, std::string line) {
            std::error_code ec;
            if (fs::symlink_status(p, ec).type() == fs::file_type::directory) line += fs::is_empty(p, ec) ? "/ (empty)" : "/";
            return line;
        };
        for (std::size_t k = 2; k < a.size(); ++k) {
            fs::path top = fs::path(a[k]).lexically_normal();
            if (top.filename().empty()) top = top.parent_path();
            const std::string name = top.filename().generic_string();
            lines.push_back(dirLine(top, name));
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(top, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                lines.push_back(dirLine(it->path(), name + "/" + it->path().lexically_relative(top).generic_string()));
            }
        }
        std::sort(lines.begin(), lines.end());
        std::ofstream o(a[1], std::ios::binary);
        for (const auto& l : lines) o << l << "\n";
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
    if (cmd == "tls-exit") {
        need(2);
        return tlsExit(std::stoi(a[1]));
    }
    std::cerr << "__jolt-test: unknown command " << cmd << "\n";
    return 2;
}

}  // namespace

namespace {

// The lines of a fake shell file, with those of the files it imports in
// place of their import lines.
std::vector<std::string> fakeShellLines(const fs::path& file, int depth = 0) {
    std::vector<std::string> out;
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) {
        if (line.starts_with("import ") && depth < 8) {
            auto more = fakeShellLines(file.parent_path() / line.substr(7), depth + 1);
            out.insert(out.end(), more.begin(), more.end());
        } else {
            out.push_back(line);
        }
    }
    return out;
}

void logFakeCall(const fs::path& file, const std::string& program) { std::ofstream(file.string() + ".calls", std::ios::app) << program << "\n"; }

std::vector<std::pair<std::string, std::string>> ownEnvironment() {
    std::vector<std::pair<std::string, std::string>> env;
    for (char** e = environ; e && *e; ++e) {
        std::string kv = *e;
        auto eq = kv.find('=');
        if (eq != std::string::npos) env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    std::sort(env.begin(), env.end());
    return env;
}

// PATH without the directory the fake programs are in.
std::string withoutDir(const std::string& path, const fs::path& dir) {
    std::string out;
    for (std::size_t a = 0; a <= path.size();) {
        std::size_t c = path.find(':', a);
        if (c == std::string::npos) c = path.size();
        std::string part = path.substr(a, c - a);
        std::error_code ec;
        if (!part.empty() && !fs::equivalent(part, dir, ec)) out += (out.empty() ? "" : ":") + part;
        a = c + 1;
    }
    return out;
}

// nix-instantiate <file>, faked (helper.hpp).
int fakeNixInstantiate(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "fake nix-instantiate: expected one file\n";
        return 2;
    }
    fs::path file = argv[1];
    logFakeCall(file, "nix-instantiate");
    if (!fs::is_regular_file(file)) {
        std::cerr << "error: getting status of '" << file.string() << "': No such file or directory\n";
        return 1;
    }
    std::string text;
    for (const auto& line : fakeShellLines(file)) {
        if (line.starts_with("fail-instantiate ")) {
            std::cerr << "error: " << line.substr(17) << "\nsecond line\n";
            return 1;
        }
        if (line == "inherit") {
            // Its variables come from the environment it runs in, which is
            // then part of the derivation.
            for (const auto& [k, v] : ownEnvironment()) text += k + "=" + v + '\0';
        }
        text += line + "\n";
    }
    std::cerr << "warning: you did not specify '--add-root'; the result might be removed by the garbage collector\n";
    std::cout << "/nix/store/" << ident::Hex(ident::HashBytes(text)).substr(0, 32) << "-fake-shell.drv\n";
    return 0;
}

// nix-shell --pure <file> --run 'env -0', faked (helper.hpp).
int fakeNixShell(int argc, char** argv) {
    std::vector<std::string> a(argv + 1, argv + argc);
    if (a.size() != 4 || a[0] != "--pure" || a[2] != "--run" || a[3] != "env -0") {
        std::cerr << "fake nix-shell: expected --pure <file> --run 'env -0'\n";
        return 2;
    }
    fs::path file = a[1];
    logFakeCall(file, "nix-shell");
    std::vector<std::pair<std::string, std::string>> vars;
    // What nix-shell --pure keeps from the environment it is started from.
    for (const auto& [k, v] : ownEnvironment()) {
        for (const char* kept : {"HOME", "USER", "LOGNAME", "DISPLAY", "TERM", "NIX_SHELL_PRESERVE_PROMPT", "TZ", "PAGER", "NIX_BUILD_SHELL"}) {
            if (k == kept) vars.emplace_back(k, v);
        }
    }
    vars.emplace_back("IN_NIX_SHELL", "pure");
    vars.emplace_back("SHLVL", "1");
    std::string before;
    for (const auto& line : fakeShellLines(file)) {
        if (line.starts_with("fail ")) {
            std::cerr << "error: " << line.substr(5) << "\nsecond line\n";
            return 1;
        }
        if (line.starts_with("echo ")) {
            before += line.substr(5) + "\n";  // a shellHook's output
        } else if (line == "inherit") {
            fs::path self = fs::absolute(argv[0]).parent_path();
            for (auto [k, v] : ownEnvironment()) {
                if (k == "PATH") v = withoutDir(v, self);
                vars.emplace_back(k, v);
            }
        } else if (auto eq = line.find('='); eq != std::string::npos && eq > 0 && !line.starts_with("#")) {
            vars.emplace_back(line.substr(0, eq), line.substr(eq + 1));
        }
    }
    std::cout << before;
    for (const auto& [k, v] : vars) std::cout << k << "=" << v << '\0';
    return 0;
}

}  // namespace

std::optional<int> HelperMain(int argc, char** argv) {
    // As "nix-store": one that fails, for DIST-005's error (S13).
    if (argc >= 1 && fs::path(argv[0]).filename() == "nix-store") {
        std::cerr << "error: fake nix-store failure\nsecond line\n";
        return 3;
    }
    if (argc >= 1 && fs::path(argv[0]).filename() == "nix-instantiate") return fakeNixInstantiate(argc, argv);
    if (argc >= 1 && fs::path(argv[0]).filename() == "nix-shell") return fakeNixShell(argc, argv);
    if (argc < 2 || std::strcmp(argv[1], helperArg) != 0) return std::nullopt;
    std::vector<std::string> a(argv + 2, argv + argc);
    int code = run(a);
    std::cout.flush();
    return code;
}

bool NixStoreReadOnly() {
    std::error_code ec;
    return ::access("/nix/var/nix/db", R_OK) == 0 && ::access("/nix/var/nix/db", W_OK) != 0 &&
           !fs::exists("/nix/var/nix/daemon-socket/socket", ec);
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

fs::path FakeNixPrograms(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    for (const char* p : {"nix-instantiate", "nix-shell"}) {
        fs::remove(dir / p, ec);
        fs::create_symlink(HelperProgram(), dir / p, ec);
    }
    return dir;
}

std::vector<std::pair<std::string, std::string>> EnvironmentWithPath(const fs::path& dir) {
    std::vector<std::pair<std::string, std::string>> env;
    bool found = false;
    for (char** e = environ; e && *e; ++e) {
        std::string kv = *e;
        auto eq = kv.find('=');
        if (eq == std::string::npos) continue;
        std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
        if (k == "PATH") {
            v = dir.string() + (v.empty() ? "" : ":" + v);
            found = true;
        }
        env.emplace_back(k, v);
    }
    if (!found) env.emplace_back("PATH", dir.string());
    return env;
}

std::vector<std::string> FakeNixCalls(const fs::path& file) {
    std::vector<std::string> out;
    std::ifstream in(file.string() + ".calls");
    for (std::string line; std::getline(in, line);) out.push_back(line);
    return out;
}

}  // namespace jolt::testing
