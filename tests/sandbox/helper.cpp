#include "sandbox/helper.hpp"

#include "cache/local.hpp"
#include "cli/main.hpp"
#include "engine/cpus.hpp"
#include "engine/machine.hpp"
#include "engine/session.hpp"
#include "engine/sigexit.hpp"
#include "ident/hash.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"

#include "dist/testcert.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/io/fs.hpp>
#include <gopp/net.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#include <gopp/sys/windows/svc.hpp>
#else
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#if defined(__linux__)
#include <sys/syscall.h>  // SYS_io_uring_setup
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <format>
#include <stdexcept>
#include <variant>

namespace jolt::testing {

namespace os = gopp::os;
namespace filepath = gopp::filepath;

namespace {

void out(std::string_view s) { os::Stdout.WriteString(s); }
void errOut(std::string_view s) { os::Stderr.WriteString(s); }

// Why a call failed: strerror's text for a system error, as the tests
// expect it ("No such file or directory"), else the error's own.
std::string why(const gopp::error& err) {
    if (auto* e = gopp::errors::As<gopp::syscall::Errno>(err)) return std::strerror(e->Code);
    return std::string(err.Error().view());
}

int fail(const std::string& what, const gopp::error& err) {
    errOut(what + ": " + why(err) + "\n");
    return 1;
}

// Copies a file, replacing to, which gets from's permission bits (as
// std::filesystem::copy_file): io.Copy, which uses copy_file_range(2).
gopp::error copyFile(std::string_view from, std::string_view to) {
    auto [src, err] = os::Open(from);
    if (err) return err;
    auto [fi, serr] = src->Stat();
    if (serr) return src->Close(), serr;
    auto perm = fi->Mode().Perm();
    auto [dst, derr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, perm);
    if (derr) return src->Close(), derr;
    auto [n, cerr] = gopp::io::Copy(*dst, *src);
    src->Close();
    if (!cerr) cerr = dst->Chmod(perm);
    auto closeErr = dst->Close();
    return cerr ? cerr : closeErr;
}

gopp::time::Duration seconds(const std::string& s) { return gopp::time::Duration(static_cast<gopp::int64>(std::stod(s) * 1e9)); }

// n fibers that each open TLS connections to a server of this process and
// free them, one after another, until the process ends; the command returns
// while they run, as a client's connection fibers may still run when main
// returns. Freeing a connection frees its SSL, its SSL_CTX and the RSA key
// of its root certificate: OpenSSL must not be torn down under them while
// the process exits (a nil pointer in CRYPTO_free_ex_data, via SSL_free).
int tlsExit(int n) {
    namespace tls = gopp::tls;
    auto [cert, cerr] = tls::X509KeyPair(testcert::localhostCert, testcert::localhostKey);
    if (cerr) return errOut("tls-exit: " + cerr.Error().str() + "\n"), 1;
    tls::Config server;
    server.Certificates.push_back(cert);
    auto [ln, lerr] = tls::Listen("tcp", "127.0.0.1:0", server);
    if (lerr) return errOut("tls-exit: " + lerr.Error().str() + "\n"), 1;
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
        if (!connected.recv()) return errOut("tls-exit: can't connect\n"), 1;
    }
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    return 0;
}

// Set by errors-exit and throws-exit: the process's last destructors take
// 200 ms, as mimalloc's may when it gives its memory back, after the
// destructors of static objects, should main's return run them. A fiber that crashes under the exit then reports it, and
// the process exits with 2, before the main thread ends it with main's
// code, which would hide the crash.
std::atomic<bool> slowExit{false};

[[gnu::destructor]] void exitSlowly() {
    if (!slowExit.load()) return;
    auto end = gopp::runtime::nanotime() + 200'000'000;
    while (gopp::runtime::nanotime() < end) {
    }
}

// n fibers that use go++'s package-level errors until the process ends: each
// accepts on a closed listener, which fails with an OpError that wraps
// net::ErrClosed, and checks it and its message. The command returns while
// they run, as the client's connection fibers may still close their
// connections when main returns: the process exits and runs the destructors
// of static objects, net::ErrClosed's among them, under them (a use after
// free in the destructor of a closed connection's TCPConn, which got
// ErrClosed from its descriptor's Close, at the exit of the test program).
int errorsExit(int n) {
    slowExit = true;
    auto [ln, lerr] = gopp::net::Listen("tcp", "127.0.0.1:0");
    if (lerr) return errOut("errors-exit: " + lerr.Error().str() + "\n"), 1;
    ln->Close();
    auto started = gopp::make_chan<bool>(n);
    for (int i = 0; i < n; ++i) {
        gopp::go([ln, started] {
            for (bool first = true;; first = false) {
                auto [c, err] = ln->Accept();
                // Error() calls into ErrClosed's object: a pure virtual
                // call once it's destroyed.
                bool closed = gopp::errors::Is(err, gopp::net::ErrClosed) &&
                              err.Error().view().ends_with("use of closed network connection");
                if (first) started.send(closed);
                if (!closed) {
                    errOut("errors-exit: Accept on a closed listener: " + err.Error().str() + "\n");
                    os::Exit(1);
                }
            }
        });
    }
    for (int i = 0; i < n; ++i) {
        if (!started.recv()) return 1;
    }
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    return 0;
}

// A static object whose destructor marks it destroyed: what a fiber finds
// of a static object once the process has destroyed it.
struct exitState {
    std::atomic<bool> alive{true};
    ~exitState() { alive = false; }
};
exitState exitStateObject;

// n fibers that use a static object of the program until the process ends,
// and throw when they find it destroyed, as a fiber that touches the state
// of a destroyed static object may. The command returns while they run:
// the process must end with main's code, as a Go program ends when main
// returns, without destroying static objects under its fibers.
int throwsExit(int n) {
    slowExit = true;
    auto started = gopp::make_chan<bool>(n);
    for (int i = 0; i < n; ++i) {
        gopp::go([started] {
            started.send(true);
            for (;;) {
                if (!exitStateObject.alive.load()) throw std::logic_error("throws-exit: a static object was destroyed under a running fiber");
                gopp::runtime::Gosched();
            }
        });
    }
    for (int i = 0; i < n; ++i) started.recv();
    return 0;
}

int untar(const std::string& tarball, const std::string& dir) {
    using namespace gopp;
    auto [data, ferr] = os::ReadFile(tarball);
    if (ferr) return fail(tarball, ferr);
    auto tr = tar::NewReader(bytes::NewReader(data));
    for (;;) {
        auto [hdr, err] = tr->Next();
        if (err == io::EOF_) return 0;
        if (err) {
            errOut(tarball + ": " + err.Error().str() + "\n");
            return 1;
        }
        std::string to = Join(dir, std::string_view(hdr.Name));
        if (hdr.Typeflag == tar::TypeDir) {
            MkdirAll(to);
            continue;
        }
        auto [contents, rerr] = io::ReadAll(*tr);
        if (rerr) {
            errOut(tarball + ": " + rerr.Error().str() + "\n");
            return 1;
        }
        WriteFile(to, asStringView(contents));
    }
}

// Dials ip:port over TCP; the connection, or why it failed (strerror's
// text).
std::pair<gopp::ptr<gopp::net::Conn>, std::string> dialTcp(const std::string& ip, const std::string& port) {
    auto [c, err] = gopp::net::Dial("tcp", gopp::net::JoinHostPort(ip, port));
    if (err) return {nullptr, why(err)};
    return {c, ""};
}

int run(const std::vector<std::string>& a) {
    auto need = [&](std::size_t n) {
        if (a.size() < n) {
            errOut("__jolt-test " + (a.empty() ? std::string() : a[0]) + ": missing arguments\n");
            os::Exit(2);
        }
    };
    need(1);
    const std::string& cmd = a[0];
    if (cmd == "copy") {
        need(3);
        const std::string from = a[1].starts_with("tmp:") ? Join(std::string(os::Getenv("TMPDIR").view()), a[1].substr(4)) : a[1];
        if (auto err = copyFile(from, a[2])) return fail(from, err);
        return 0;
    }
    if (cmd == "fake-perl") {
        // fake-perl <self> <dir> <version> [<privlib>]: a perl a task
        // built (helper.hpp).
        need(4);
        MkdirAll(Join(a[2], "bin"));
        if (auto err = copyFile(a[1], Join(a[2], "bin", "fake-perl"))) return fail(a[1], err);
        if (auto err = os::Chmod(Join(a[2], "bin", "fake-perl"), 0755)) return fail(a[2], err);
        WriteFile(Join(a[2], "lib", "perl5", "version"), a[3]);
        if (a.size() > 4) WriteFile(Join(a[2], "bin", "fake-perl.privlib"), a[4]);
        return 0;
    }
    if (cmd == "exists") {
        need(2);
        out(Exists(a[1]) ? "visible\n" : "missing\n");
        return 0;
    }
#if defined(__APPLE__)  // SANDBOX-001 S32
    if (cmd == "access") {
        need(2);
        out(gopp::unix::Access(a[1], gopp::unix::F_OK_) ? "missing\n" : "there\n");
        return 0;
    }
#endif
    if (cmd == "write") {
        // --stamp: when it started, before any --sleep, after text.
        const auto startedAt = gopp::time::Now().UnixNano();
        bool append = false, stamp = false;
        int status = 0;  // --exit <status>: exits with it once written
        std::size_t k = 1;
        for (; k < a.size() && a[k].starts_with("--"); ++k) {
            if (a[k] == "--append") append = true;
            else if (a[k] == "--stamp") stamp = true;
            else if (a[k] == "--sleep" && k + 1 < a.size()) gopp::time::Sleep(seconds(a[++k]));
            else if (a[k] == "--exit" && k + 1 < a.size()) status = std::stoi(a[++k]);
        }
        if (k + 2 > a.size()) {
            errOut("__jolt-test write: missing arguments\n");
            return 2;
        }
        auto [f, err] = os::OpenFile(a[k], os::O_WRONLY_ | os::O_CREATE_ | (append ? os::O_APPEND_ : os::O_TRUNC_), 0644);
        if (err) return fail(a[k], err);
        auto [n, werr] = f->WriteString(a[k + 1] + (stamp ? std::format(" started {}", startedAt) : std::string()) + "\n");
        auto cerr = f->Close();
        if (werr) return fail(a[k], werr);
        return cerr ? fail(a[k], cerr) : status;
    }
    if (cmd == "merge") {
        need(2);
        std::string merged;
        for (std::size_t k = 2; k < a.size(); ++k) {
            auto [data, err] = os::ReadFile(a[k]);
            if (err) merged += "absent " + filepath::Base(a[k]).str() + "\n";
            else merged += std::string(gopp::asStringView(data));
        }
        if (auto err = os::WriteFile(a[1], merged, 0644)) return fail(a[1], err);
        return 0;
    }
    if (cmd == "split") {
        // split [--exit <status>] <listing> <dir>: a test program's
        // listing of its suites (DSL-031): each line <suite>=<case>,<case>
        // of listing becomes <dir>/<suite>.txt, its cases one per line; then
        // exits with status.
        int status = 0;
        std::size_t k = 1;
        if (k + 1 < a.size() && a[k] == "--exit") {
            status = std::stoi(a[k + 1]);
            k += 2;
        }
        if (k + 2 > a.size()) {
            errOut("__jolt-test split: missing arguments\n");
            return 2;
        }
        auto [data, err] = os::ReadFile(a[k]);
        if (err) return fail(a[k], err);
        MkdirAll(a[k + 1]);
        std::string_view text = gopp::asStringView(data);
        while (!text.empty()) {
            std::size_t nl = text.find('\n');
            std::string line(text.substr(0, nl));
            text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
            std::size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string cases = line.substr(eq + 1);
            for (auto& c : cases) {
                if (c == ',') c = '\n';
            }
            WriteFile(Join(a[k + 1], line.substr(0, eq) + ".txt"), cases + "\n");
        }
        return status;
    }
    if (cmd == "read") {
        need(2);
        auto [data, err] = os::ReadFile(a[1]);
        if (err) return fail(a[1], err);
        out(gopp::asStringView(data));
        return 0;
    }
    if (cmd == "try-read") {
        need(2);
        auto [data, err] = os::ReadFile(a[1]);
        out(err ? "error: " + why(err) + "\n" : std::string("read\n"));
        return 0;
    }
    if (cmd == "try-list") {
        need(2);
        auto [entries, err] = os::ReadDir(a[1]);
        out(err ? "error: " + why(err) + "\n" : std::format("{} entries\n", entries.size()));
        return 0;
    }
    if (cmd == "try-exec") {
        need(2);
        std::vector<gopp::string> args;
        for (std::size_t k = 2; k < a.size(); ++k) args.push_back(gopp::string(a[k]));
        auto c = gopp::os::exec::Command(a[1], args);
        gopp::error err = c->Run();
        out(err ? "error: " + err.Error().str() + "\n" : std::string("ran\n"));
        return 0;
    }
    // Commands of some systems only: Windows has no exec
    // (docs/windows-port.md), and neither it nor macOS has io_uring, /proc or
    // sched_getaffinity.
#if defined(__linux__)
    const std::vector<std::string> others;
#elif defined(__APPLE__)
    const std::vector<std::string> others = {"uring-setup", "procs", "nproc"};
#else
    const std::vector<std::string> others = {"exec-each", "uring-setup", "procs", "nproc"};
#endif
    if (std::find(others.begin(), others.end(), cmd) != others.end()) {
        errOut(std::format("error: this system has no helper command {}\n", cmd));
        return 2;
    }
#if !defined(_WIN32)
    if (cmd == "exec-each") {
        // exec-each <path>... -- <arg>...: runs each path in turn in this
        // process, with the args, as execvp tries each directory of PATH;
        // the first that runs replaces it (SANDBOX-001 rule 6).
        need(3);
        std::size_t dash = 1;
        while (dash < a.size() && a[dash] != "--") ++dash;
        std::vector<gopp::string> env;
        for (const auto& e : os::Environ()) env.push_back(e);
        for (std::size_t k = 1; k < dash; ++k) {
            std::vector<gopp::string> args = {gopp::string(a[k])};
            for (std::size_t j = dash + 1; j < a.size(); ++j) args.push_back(gopp::string(a[j]));
            (void)gopp::syscall::Exec(a[k], args, env);
        }
        out("error: none ran\n");
        return 0;
    }
#endif
#if defined(__linux__)
    if (cmd == "uring-setup") {
        // io_uring_setup(2) with one entry and no flags.
        std::array<gopp::byte, 120> params{};
        auto [fd, r2, err] = gopp::unix::Syscall(SYS_io_uring_setup, 1, reinterpret_cast<gopp::uintptr>(params.data()), 0);
        if (!err) gopp::unix::Close(static_cast<int>(fd));
        out(!err ? std::string("ok\n") : err == gopp::unix::ENOSYS_ ? std::string("ENOSYS\n") : "error: " + why(err) + "\n");
        return 0;
    }
#endif
    // Its own host name, looked up as a program that reports it does
    // (SANDBOX-002 rule 9): the name and the addresses it resolves to.
    if (cmd == "lookup-self") {
        auto [name, herr] = gopp::os::Hostname();
        if (herr) {
            out("error: " + herr.Error().str() + "\n");
            return 1;
        }
        auto [addrs, err] = gopp::net::LookupHost(name.str());
        std::string text = name.str() + ":";
        if (err) {
            text += " error: " + err.Error().str();
        } else {
            std::vector<std::string> sorted;
            for (const auto& x : addrs) sorted.push_back(std::string(x.view()));
            std::sort(sorted.begin(), sorted.end());
            for (const auto& x : sorted) text += " " + x;
        }
        out(text + "\n");
        return 0;
    }
    if (cmd == "lookup") {
        need(2);
        auto [addrs, err] = gopp::net::LookupHost(a[1]);
        out(err ? "error: " + err.Error().str() + "\n" : std::format("{} addresses\n", addrs.size()));
        return 0;
    }
    if (cmd == "exit") {
        need(4);
        out(a[1] + "\n");
        errOut(a[2] + "\n");
        return std::stoi(a[3]);
    }
    if (cmd == "env") {
        std::string text;
        for (const auto& e : os::Environ()) text += std::string(e.view()) + "\n";
        out(text);
        if (a.size() > 1) WriteFile(a[1], "");  // an output to declare
        return 0;
    }
    if (cmd == "getenv") {
        // Writes a variable's value to a file, or "unset" (SANDBOX-007).
        need(3);
        auto [v, ok] = os::LookupEnv(a[1]);
        WriteFile(a[2], ok ? std::string(v.view()) : std::string("unset"));
        return 0;
    }
    if (cmd == "open") {
        // Opens a path for reading and writing, as a program that uses a
        // device does (SANDBOX-005, SANDBOX-006), and writes "opened" or
        // "error: <why>" to a file.
        need(3);
        auto [f, err] = os::OpenFile(a[1], os::O_RDWR_ | gopp::syscall::O_NOCTTY_ | gopp::syscall::O_NONBLOCK_, 0);
        std::string what = err ? "error: " + why(err) : std::string("opened");
        if (!err && a.size() > 3) {
            if (auto [n, werr] = f->WriteString(a[3] + "\n"); werr) what = "error: " + why(werr);
        }
        if (!err) f->Close();
        WriteFile(a[2], what + "\n");
        return 0;
    }
    if (cmd == "interval") {
        // Sleeps, and writes when it started and ended, in nanoseconds of
        // the machine's monotonic clock: "<start> <end>".
        need(3);
        long long start = gopp::runtime::nanotime();
        gopp::time::Sleep(seconds(a[2]));
        long long end = gopp::runtime::nanotime();
        WriteFile(a[1], std::format("{} {}\n", start, end));
        return 0;
    }
    if (cmd == "jobserver") {
        // As make inside a job (ENGINE-005): writes MAKEFLAGS to the file,
        // and, if it names a jobserver fifo:<path>, takes a slot from it
        // and gives it back, writing "token" then.
        need(2);
        std::string flags(os::Getenv("MAKEFLAGS").view());
        std::string text = "MAKEFLAGS=" + flags + "\n";
        auto at = flags.find("--jobserver-auth=fifo:");
        if (at == std::string::npos) return WriteFile(a[1], text), 0;
        std::string path = flags.substr(at + std::strlen("--jobserver-auth=fifo:"));
        path = path.substr(0, path.find(' '));
        WriteFile(a[1], text);
        auto [f, err] = os::OpenFile(path, os::O_RDWR_ | gopp::syscall::O_NONBLOCK_, 0);
        if (err) return fail(path, err);
        // The FIFO is on the poller: the read parks until a token comes,
        // for at most 10 s.
        f->SetReadDeadline(gopp::time::Now().Add(10 * gopp::time::Second));
        std::array<gopp::byte, 1> byte{};
        if (auto [n, rerr] = f->Read(byte); n != 1) {
            f->Close();
            return fail("no token from " + path, rerr);
        }
        auto [n, werr] = f->Write(byte);
        f->Close();
        AppendFile(a[1], "token\n");
        return werr ? fail(path, werr) : 0;
    }
    if (cmd == "ids") {
        out(std::format("{}\n{}\n", os::Getuid(), os::Getgid()));
        return 0;
    }
    if (cmd == "chown" && a.size() >= 3) {
        const int id = std::stoi(a[1]);
        for (std::size_t i = 2; i < a.size(); ++i) {
            if (auto err = os::Lchown(a[i], id, id)) return fail(a[i], err);
        }
        return 0;
    }
#if defined(__linux__)
    if (cmd == "procs") {
        int n = 0;
        for (const auto& name : ReadDirNames("/proc")) {
            if (!name.empty() && std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; })) ++n;
        }
        out(std::format("{}\n", n));
        return 0;
    }
    if (cmd == "nproc") {
        gopp::unix::CPUSet set;
        if (auto err = gopp::unix::SchedGetaffinity(0, &set)) return fail("sched_getaffinity", err);
        out(std::format("{}\n", set.Count()));
        return 0;
    }
#endif
#if defined(_WIN32)
    if (cmd == "session") {
        // What a job's logon session shows (SANDBOX-002 rule 15), and below
        // it a process that this one starts, with NUL for its streams.
        need(3);
        std::vector<gopp::ptr<os::File>> open;
        for (int k = 0; k < 60; ++k) {  // all open at once
            auto [f, err] = os::OpenFile("NUL", os::O_RDWR_ | os::O_CREATE_ | os::O_TRUNC_, 0644);
            if (err) return fail(std::format("NUL {}", k), err);
            open.push_back(f);
        }
        const std::string much(200000, 'x');
        for (auto& f : open) {
            std::array<gopp::byte, 16> buf{};
            if (auto [n, err] = f->Read(buf); n != 0) return fail("NUL read", err);
            if (auto [n, err] = f->WriteString(much); err) return fail("NUL write", err);
            if (auto [n, err] = f->Read(buf); n != 0) return fail("NUL read again", err);
            f->Close();
        }
        for (int k = 0; k < 2000; ++k) {  // one after another
            auto [f, err] = os::OpenFile("NUL", os::O_WRONLY_, 0);
            if (err) return fail(std::format("NUL again {}", k), err);
            if (auto [n, werr] = f->WriteString("x"); werr) return fail("NUL write", werr);
            f->Close();
        }
        // Read at once, before the end is there, and more often than once.
        for (int k = 0; k < 300; ++k) {
            auto [f, err] = os::Open("NUL");
            if (err) return fail(std::format("NUL to read {}", k), err);
            for (int m = 0; m < (k % 100 ? 1 : 30); ++m) {
                std::array<gopp::byte, 16> buf{};
                if (auto [n, rerr] = f->Read(buf); n != 0) return fail("NUL read at once", rerr);
            }
            f->Close();
        }
        namespace windows = gopp::windows;
        auto [pipe, perr] = windows::CreateNamedPipe(std::format("\\\\.\\pipe\\jolt-test-{}", os::Getpid()), windows::PIPE_ACCESS_DUPLEX_, windows::PIPE_TYPE_BYTE_, 1, 0, 0, 0, nullptr);
        if (perr) return fail("pipe", perr);
        (void)windows::CloseHandle(pipe);
        auto [names, derr] = os::ReadDir("J:\\");
        if (derr) return fail("J:", derr);
        std::string line = a[1] + ":";
        for (const auto& e : names) line += " " + e->Name().str();
        if (auto err = os::WriteFile(a[2], line + "\n", 0644)) return fail(a[2], err);
        if (a[1] == "0") return 0;
        auto [exe, xerr] = os::Executable();
        if (xerr) return fail("executable", xerr);
        auto child = os::exec::Command(exe, helperArg, "session", std::to_string(std::stoi(a[1]) - 1), a[2] + "-child");
        child->Dir = "J:\\";
        if (auto err = child->Run()) return fail("child", err);
        return 0;
    }
#endif
    if (cmd == "devices") {
        // As a shell's > opens them: with O_CREAT (SANDBOX-002).
        for (const char* dev : {"/dev/null", "/dev/zero"}) {
            auto [f, err] = os::OpenFile(dev, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0644);
            if (err) return fail(dev, err);
            auto [n, werr] = f->WriteString("x\n");
            f->Close();
            if (werr) return fail(dev, werr);
        }
        auto [f, err] = os::Open("/dev/urandom");
        if (err) return fail("/dev/urandom", err);
        std::array<gopp::byte, 16> buf{};
        auto [n, rerr] = f->Read(buf);
        f->Close();
        out(std::format("{}\n", rerr ? -1 : n));
        return n == 16 ? 0 : 1;
    }
    if (cmd == "connect") {
        need(3);
        auto [c, e] = dialTcp(a[1], a[2]);
        if (c) {
            c->Close();
            out("connected\n");
            return 0;
        }
        out(e + "\n");
        return 1;
    }
    if (cmd == "fetch" || cmd == "probe") {
        need(4);
        // What the server sends, or why connecting failed (SANDBOX-004).
        std::string got;
        auto [c, e] = dialTcp(a[1], a[2]);
        if (c) {
            auto [data, rerr] = gopp::io::ReadAll(*c);
            got = gopp::asStringView(data);
            c->Close();
        } else {
            got = "error: " + e + "\n";
        }
        WriteFile(a[3], got);
        if (!c && cmd == "fetch") {
            out("can't connect to " + a[1] + ":" + a[2] + ": " + e + "\n");
            return 1;
        }
        return 0;
    }
    if (cmd == "link") {
        need(2);
        if (IsSymlink(a[1])) out("link\n");
        out(Canonical(a[1]) + "\n" + ReadFile(a[1]));
        return 0;
    }
    if (cmd == "tree") {
        // tree <dir> <entry>...: "path=text" writes a file, "path->target"
        // makes a symbolic link, "path/" a directory; parents are made.
        need(2);
        for (std::size_t k = 2; k < a.size(); ++k) {
            const std::string& e = a[k];
            if (auto arrow = e.find("->"); arrow != std::string::npos) {
                std::string to = Join(a[1], e.substr(0, arrow));
                MkdirAll(Dir(to));
                if (auto err = os::Symlink(e.substr(arrow + 2), to)) return fail(to, err);
            } else if (auto eq = e.find('='); eq != std::string::npos) {
                WriteFile(Join(a[1], e.substr(0, eq)), e.substr(eq + 1));
            } else {
                MkdirAll(Join(a[1], e));
            }
        }
        return 0;
    }
    if (cmd == "readlink") {
        // readlink <out> <path> [<rel>]: writes "link -> <target>: <content>"
        // or "file: <content>" of path (or path/rel) to out.
        need(3);
        std::string p = a.size() > 3 ? Join(a[2], a[3]) : a[2];
        if (IsSymlink(p)) WriteFile(a[1], "link -> " + Readlink(p) + ": " + ReadFile(p) + "\n");
        else WriteFile(a[1], "file: " + ReadFile(p) + "\n");
        return 0;
    }
    if (cmd == "lsdirs") {
        // lsdirs <out> <dir>...: each dir by its name, and every entry
        // below it as name/path, sorted; "path/" for a directory,
        // "path/ (empty)" for an empty one (CACHE-005).
        need(2);
        std::vector<std::string> lines;
        auto dirLine = [](const std::string& p, std::string line) {
            if (LstatIsDir(p)) line += IsEmptyDir(p) ? "/ (empty)" : "/";
            return line;
        };
        for (std::size_t k = 2; k < a.size(); ++k) {
            std::string top(filepath::Clean(a[k]).view());
            const std::string name = Base(top);
            lines.push_back(dirLine(top, name));
            for (const auto& rel : WalkTree(top)) lines.push_back(dirLine(Join(top, rel), name + "/" + rel));
        }
        std::sort(lines.begin(), lines.end());
        std::string text;
        for (const auto& l : lines) text += l + "\n";
        WriteFile(a[1], text);
        return 0;
    }
    if (cmd == "inotify-limit") {
        // In a user namespace of its own, where it is root: lowers the
        // namespace's limit of inotify watches, then runs the program
        // (ENGINE-017 S11).
        need(3);
#if !defined(__linux__)
        errOut("inotify-limit: Linux only\n");
        return 1;
#else
        if (auto e = os::WriteFile("/proc/sys/user/max_inotify_watches", a[1] + "\n", 0644)) return fail("inotify-limit", e);
        std::vector<gopp::string> argv(a.begin() + 2, a.end());
        auto environ = os::Environ();
        std::vector<gopp::string> env(environ.begin(), environ.end());
        return fail("inotify-limit", gopp::syscall::Exec(a[2], argv, env));
#endif
    }
    if (cmd == "sleep") {
        need(2);
        gopp::time::Sleep(seconds(a[1]));
        return 0;
    }
    if (cmd == "say") {
        // Each "out:<text>" or "err:<text>" with a newline on its stream,
        // 100 ms apart (ENGINE-006 rule 8).
        for (std::size_t k = 1; k < a.size(); ++k) {
            if (k > 1) gopp::time::Sleep(gopp::time::Millisecond * 100);
            if (a[k].starts_with("err:")) {
                errOut(a[k].substr(4) + "\n");
            } else if (a[k].starts_with("file:")) {
                WriteFile(a[k].substr(5), "said\n");
            } else {
                out(a[k].substr(a[k].starts_with("out:") ? 4 : 0) + "\n");
            }
        }
        return 0;
    }
    if (cmd == "drip") {
        // Each text with a newline, <ms> apart; written unbuffered, so
        // at once (ENGINE-006 rule 29).
        need(3);
        const auto ms = gopp::time::Millisecond * std::stoi(a[1]);
        for (std::size_t k = 2; k < a.size(); ++k) {
            if (k > 2) gopp::time::Sleep(ms);
            if (a[k].starts_with("err:")) {
                errOut(a[k].substr(4) + "\n");
            } else if (a[k].starts_with("nonl:")) {
                out(a[k].substr(5));
            } else {
                out(a[k] + "\n");
            }
        }
        return 0;
    }
    if (cmd == "print-sleep") {
        need(3);
        out(a[1] + "\n");
        gopp::time::Sleep(seconds(a[2]));
        return 0;
    }
    if (cmd == "ignore-term" || cmd == "on-term") {
        need(2);
        // The request to terminate (SANDBOX-003 rule 3): SIGTERM, and on
        // Windows CTRL_BREAK_EVENT, which go++ gives as SIGINT, as Go does.
#if defined(_WIN32)
        const auto request = gopp::syscall::SIGINT_;
#else
        const auto request = gopp::syscall::SIGTERM_;
#endif
        const bool ignored = cmd == "ignore-term";
        auto c = gopp::make_chan<os::Signal>(1);
        os::signal::Notify(c, request);
        gopp::go([c, ignored] {
            c.recv();
            if (ignored) return;
            out("terminating\n");
            os::Exit(0);
        });
        out("started\n");
        gopp::time::Sleep(seconds(a[1]));
        return 0;
    }
    if (cmd == "service") {
        // service <dir>: as jolt worker runs as a Windows service (DIST-002
        // rule 11): writes <dir>/is, whether it is one; connects to the
        // SCM and writes <dir>/running; waits for SIGTERM, which a service
        // stop is, writes <dir>/stopped, and reports the service stopped.
        need(2);
#if defined(_WIN32)
        auto c = gopp::make_chan<os::Signal>(1);
        os::signal::Notify(c, gopp::syscall::SIGTERM_);
        auto [is, ierr] = gopp::svc::IsWindowsService();
        WriteFile(a[1] + "/is", is ? "service\n" : ierr ? "error: " + why(ierr) + "\n" : "not a service\n");
        if (!is) return 1;
        if (auto err = gopp::svc::Start()) {
            WriteFile(a[1] + "/running", "error: " + why(err) + "\n");
            return 1;
        }
        WriteFile(a[1] + "/running", "running\n");
        c.recv();
        WriteFile(a[1] + "/stopped", "SIGTERM\n");
        gopp::svc::Stopped(0);
        return 0;
#else
        return 2;
#endif
    }
    if (cmd == "interrupts") {
        // Takes SIGINT and SIGTERM as jolt build does (ENGINE-003 rule 10),
        // which on Windows are Ctrl-C and Ctrl-Break: prints "interrupted"
        // for each of the first two, then exits with 130.
        auto c = gopp::make_chan<int>(4);
        jolt::engine::SetInterruptHandler([c] { c.trySend(1); });
        out("ready\n");
        for (int k = 0; k < 2; ++k) {
            c.recv();
            out("interrupted\n");
        }
        return 130;
    }
    if (cmd == "spawn-sleep") {
        // Leaves "sleep <seconds>" running, with this process's stdout and
        // stderr, and returns; with <own seconds>, after sleeping that long
        // itself.
        need(2);
        const std::string self = HelperProgram();
        auto c = os::exec::Command(self, helperArg, "sleep", a[1]);
        c->Stdout = gopp::ptr<os::File>(&os::Stdout);
        c->Stderr = gopp::ptr<os::File>(&os::Stderr);
        if (auto err = c->Start()) return fail("fork", err);
        out("started\n");
        if (a.size() > 2) gopp::time::Sleep(seconds(a[2]));
        return 0;
    }
    if (cmd == "pass") {
        // pass <options> <capture> <program> <args>...: runs program with
        // ident::Output as a Jolt helper does (ENGINE-006 rules 7 and 28),
        // each of the comma-separated options setting one of its own
        // (out: pass_stdout, err: pass_stderr, only: pass_only, merged:
        // with_stderr, text: stderr_text); writes the output to capture and
        // stderr_text to capture.err, and exits with the program's code.
        need(4);
        jolt::ident::OutputOptions o;
        o.with_stderr = false;
        std::string errText, failed;
        int status = -1;
        o.wait_status = &status;
        o.failed_output = &failed;
        for (std::size_t at = 0; at <= a[1].size();) {
            std::size_t comma = std::min(a[1].find(',', at), a[1].size());
            const std::string opt = a[1].substr(at, comma - at);
            at = comma + 1;
            if (opt == "out") o.pass_stdout = true;
            else if (opt == "err") o.pass_stderr = true;
            else if (opt == "only") o.pass_only = true;
            else if (opt == "merged") o.with_stderr = true;
            else if (opt == "text") o.stderr_text = &errText;
        }
        const std::vector<std::string> argv(a.begin() + 3, a.end());
        auto text = jolt::ident::Output(argv, o);
        WriteFile(a[2], text ? *text : failed);
        WriteFile(a[2] + ".err", errText);
        if (status == -1) return 127;
#if defined(_WIN32)
        return status;
#else
        const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
        return ws.Exited() ? ws.ExitStatus() : 128;
#endif
    }
    if (cmd == "hold-device") {
        // hold-device <locks> <device> <seconds>: takes the device as a
        // build does (SANDBOX-006), prints "held", keeps it for seconds,
        // prints when it gives it back (nanoseconds of the monotonic clock)
        // and gives it back.
        need(4);
        auto held = engine::DeviceLock::TryAcquire(a[1], a[2]);
        if (!std::holds_alternative<engine::DeviceLock>(held)) {
            errOut("hold-device: " + a[2] + " isn't free\n");
            return 1;
        }
        out("held\n");
        gopp::time::Sleep(seconds(a[3]));
        out(std::format("{}\n", gopp::runtime::nanotime()));
        return 0;
    }
    if (cmd == "hold-cpus") {
        // hold-cpus <dir> <limit> <n> <seconds> <after>: takes n CPUs of
        // the machine's slots in dir, with the limit limit, as a build
        // does (ENGINE-005), prints "held", keeps them for seconds, prints
        // when it gives them back (nanoseconds of the monotonic clock),
        // gives them back, and exits after another after seconds.
        need(6);
        {
            engine::CpuSlots slots(a[1], std::stoi(a[2]));
            engine::CpuGrant grant = slots.Acquire(std::stoi(a[3]));
            out("held\n");
            gopp::time::Sleep(seconds(a[4]));
            out(std::format("{}\n", gopp::runtime::nanotime()));
        }
        gopp::time::Sleep(seconds(a[5]));
        return 0;
    }
    if (cmd == "stage") {
        // stage <cache> <path> <seconds>: makes a job's staging directory
        // at path in the local cache in <cache>, as a build does
        // (CACHE-001), with the file out/f, prints "staged" and keeps it
        // for seconds.
        need(4);
        auto opened = cache::LocalCache::Open(a[1]);
        if (auto* e = std::get_if<std::string>(&opened)) {
            errOut("stage: " + *e + "\n");
            return 1;
        }
        auto made = std::get<std::unique_ptr<cache::LocalCache>>(opened)->NewStage(a[2], {"out"});
        if (auto* e = std::get_if<std::string>(&made)) {
            errOut("stage: " + a[2] + ": " + *e + "\n");
            return 1;
        }
        WriteFile(Join(a[2], "out", "f"), "staged\n");
        out("staged\n");
        gopp::time::Sleep(seconds(a[3]));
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
    if (cmd == "errors-exit") {
        need(2);
        return errorsExit(std::stoi(a[1]));
    }
    if (cmd == "throws-exit") {
        need(2);
        return throwsExit(std::stoi(a[1]));
    }
    if (cmd == "session") {
        need(4);
        engine::SessionOptions o;
        o.cwd = a[1];
        o.cache_dir = a[2];
        o.requests = {a[3]};
        o.run_jobs = true;
        o.audit = true;  // jolt build --audit (SANDBOX-011)
        o.print = [](const std::string& s) { out(s); };
        auto r = engine::RunSession(o);
        for (const auto& e : r.errors) out("error: " + e + "\n");
        return r.exit_code;
    }
    errOut("__jolt-test: unknown command " + cmd + "\n");
    return 2;
}

}  // namespace

namespace {

// The lines of a fake shell file, with those of the files it imports in
// place of their import lines.
std::vector<std::string> fakeShellLines(const std::string& file, int depth = 0) {
    std::vector<std::string> out;
    for (const auto& line : ReadLines(file)) {
        if (line.starts_with("import ") && depth < 8) {
            auto more = fakeShellLines(Join(Dir(file), line.substr(7)), depth + 1);
            out.insert(out.end(), more.begin(), more.end());
        } else {
            out.push_back(line);
        }
    }
    return out;
}

void logFakeCall(const std::string& file, const std::string& program) {
    std::string calls = os::Getenv("JOLT_FAKE_NIX_CALLS").str();
    AppendFile(calls.empty() ? file + ".calls" : calls, program + "\n");
}

// Examines each directory an absolute path passes through, from the root,
// without following a final link, as Nix does when it makes a path
// canonical.
void passThrough(const std::string& path) {
    for (std::size_t at = path.find('/', 1); at != std::string::npos; at = path.find('/', at + 1)) (void)LstatExists(path.substr(0, at));
    (void)LstatExists(path);
}

std::vector<std::pair<std::string, std::string>> ownEnvironment() {
    std::vector<std::pair<std::string, std::string>> env;
    for (const auto& e : os::Environ()) {
        std::string kv(e.view());
        auto eq = kv.find('=');
        if (eq != std::string::npos) env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    std::sort(env.begin(), env.end());
    return env;
}

// PATH without the directory the fake programs are in.
std::string withoutDir(const std::string& path, const std::string& dir) {
    auto [dirInfo, derr] = os::Stat(dir);
    std::string out;
    for (std::size_t a = 0; a <= path.size();) {
        std::size_t c = path.find(':', a);
        if (c == std::string::npos) c = path.size();
        std::string part = path.substr(a, c - a);
        bool same = false;
        if (!part.empty() && !derr) {
            auto [fi, err] = os::Stat(part);
            same = !err && os::SameFile(fi, dirInfo);
        }
        if (!part.empty() && !same) out += (out.empty() ? "" : ":") + part;
        a = c + 1;
    }
    return out;
}

// nix-instantiate <file>, faked (helper.hpp).
int fakeNixInstantiate(int argc, char** argv) {
    if (argc != 2) {
        errOut("fake nix-instantiate: expected one file\n");
        return 2;
    }
    std::string file = argv[1];
    logFakeCall(file, "nix-instantiate");
    if (!IsRegular(file)) {
        errOut("error: getting status of '" + file + "': No such file or directory\n");
        return 1;
    }
    std::string home = os::Getenv("HOME").str(), xdg = os::Getenv("XDG_CONFIG_HOME").str();
    // The shell file's directories and the home directory, passed through
    // as Nix does, without listing them.
    if (file.starts_with('/')) passThrough(file);
    if (home.starts_with('/')) passThrough(home);
    std::string text;
    for (const auto& line : fakeShellLines(file)) {
        if (line.starts_with("fail-instantiate ")) {
            errOut("error: " + line.substr(17) + "\nsecond line\n");
            return 1;
        }
        if (line == "inherit") {
            // Its variables come from the environment it runs in, which is
            // then part of the derivation.
            for (const auto& [k, v] : ownEnvironment()) text += k + "=" + v + '\0';
        }
        if (line.starts_with("list ")) {
            // A directory whose entries are part of the derivation, as
            // builtins.readDir's.
            auto [entries, err] = os::ReadDir(Join(Dir(file), line.substr(5)));
            for (const auto& e : entries) text += "entry " + e->Name().str() + "\n";
        }
        if (line.starts_with("cache ")) {
            // A cache of its own, as Nix's in ~/.cache/nix: looked at, then
            // written anew on every run.
            const std::string cache = line.substr(6);
            std::string before = IsRegular(cache) ? std::string("was there\n") : std::string();
            WriteFile(cache, before + std::format("{} {}\n", os::Getpid(), gopp::time::Now().UnixNano()));
        }
        text += line + "\n";
    }
    // nixpkgs' configuration, as import <nixpkgs> {} looks for it: part of
    // the derivation if it exists.
    if (!home.empty() || !xdg.empty()) {
        std::string config = Join(xdg.empty() ? Join(home, ".config") : xdg, "nixpkgs/config.nix");
        if (IsRegular(config)) {
            for (const auto& line : ReadLines(config)) text += "config " + line + "\n";
        }
    }
    errOut("warning: you did not specify '--add-root'; the result might be removed by the garbage collector\n");
    const std::string name = ident::Hex(ident::HashBytes(text)).substr(0, 32) + "-fake-shell.drv";
    // With JOLT_FAKE_NIX_STORE, the derivation file is written there, so
    // that it exists, as a real one does in /nix/store.
    if (std::string store = os::Getenv("JOLT_FAKE_NIX_STORE").str(); !store.empty()) {
        WriteFile(Join(store, name), text);
        out(Join(store, name) + "\n");
        return 0;
    }
    out("/nix/store/" + name + "\n");
    return 0;
}

// nix-shell --pure <file> --run 'env -0', faked (helper.hpp).
int fakeNixShell(int argc, char** argv) {
    std::vector<std::string> a(argv + 1, argv + argc);
    if (a.size() != 4 || a[0] != "--pure" || a[2] != "--run" || a[3] != "env -0") {
        errOut("fake nix-shell: expected --pure <file> --run 'env -0'\n");
        return 2;
    }
    std::string file = a[1];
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
            errOut("error: " + line.substr(5) + "\nsecond line\n");
            return 1;
        }
        if (line.starts_with("echo ")) {
            before += line.substr(5) + "\n";  // a shellHook's output
        } else if (line == "inherit") {
            auto [abs, aerr] = filepath::Abs(argv[0]);
            std::string self = Dir(abs);
            for (auto [k, v] : ownEnvironment()) {
                if (k == "PATH") v = withoutDir(v, self);
                vars.emplace_back(k, v);
            }
        } else if (auto eq = line.find('='); eq != std::string::npos && eq > 0 && !line.starts_with("#")) {
            vars.emplace_back(line.substr(0, eq), line.substr(eq + 1));
        }
    }
    std::string text = before;
    for (const auto& [k, v] : vars) text += k + "=" + v + '\0';
    out(text);
    return 0;
}

}  // namespace

namespace {

// rustc and cargo, faked for a toolchain's discovery (helper.hpp).
int fakeRust(int argc, char** argv) {
    if (Base(argv[0]) == "rustc") {
        for (int k = 1; k < argc; ++k) {
            if (!std::strcmp(argv[k], "-vV")) {
                out("rustc 1.80.0 (fake)\nbinary: rustc\nhost: x86_64-unknown-linux-gnu\nrelease: 1.80.0\n");
                return 0;
            }
            if (!std::strcmp(argv[k], "--print") && k + 1 < argc && !std::strcmp(argv[k + 1], "sysroot")) {
                out(filepath::Dir(filepath::Dir(argv[0])).str() + "\n");
                return 0;
            }
        }
    }
    errOut(std::string("fake ") + Base(argv[0]) + ": unsupported\n");
    return 1;
}

// A perl a task built, faked (helper.hpp).
int fakePerl(int argc, char** argv) {
    const std::string bin = filepath::Dir(argv[0]).str();
    std::string privlib = Join(filepath::Dir(bin).str(), "lib", "perl5");
    if (auto [d, err] = os::ReadFile(Join(bin, "fake-perl.privlib")); !err) privlib = std::string(gopp::asStringView(d));
    if (argc >= 3 && !std::strcmp(argv[1], "-e")) {
        out("=\n" + privlib + "\n" + privlib + "/x86_64-linux\n");
        return 0;
    }
    if (argc >= 3) {
        auto [v, err] = os::ReadFile(Join(privlib, "version"));
        if (err) return fail(Join(privlib, "version"), err);
        WriteFile(argv[argc - 1], std::string(gopp::asStringView(v)) + " built");
        return 0;
    }
    errOut("fake perl: unsupported\n");
    return 2;
}

// fake-clang++ and fake-clang, faked for a toolchain's discovery and for
// compiles and links that need its library directories (helper.hpp).
int fakeClang(int argc, char** argv) {
    const std::string root = filepath::Dir(filepath::Dir(argv[0])).str();
    const bool cross = Base(argv[0]).starts_with("fake-cross-");
    // logged-clang++ and logged-clang append the command line of each run
    // that discovery makes (each has -v, -dumpversion or a -print- option;
    // compiles and links don't, and run in a sandbox that may not write
    // there) to <root>/drivers.log (IDENT-003), and search <root>/libexec
    // for programs after <root>/bin.
    const bool logged = Base(argv[0]).starts_with("logged-");
    bool discovering = false;
    for (int k = 1; k < argc; ++k) {
        const std::string_view a = argv[k];
        discovering = discovering || a == "-v" || a.starts_with("-dump") || a.starts_with("-print-");
    }
    if (logged && discovering) {
        std::string line = Base(argv[0]);
        for (int k = 1; k < argc; ++k) line += std::string(" ") + argv[k];
        auto [f, err] = os::OpenFile(Join(root, "drivers.log"), os::O_WRONLY_ | os::O_APPEND_ | os::O_CREATE_, 0666);
        if (!err) {
            (void)f->WriteString(line + "\n");
            (void)f->Close();
        }
    }
    const std::string gcc = Join(root, cross ? "lib/gcc-cross/aarch64-linux-gnu/14" : "lib/gcc/x86_64-linux-gnu/16");
    const std::string up = cross ? std::string(FakeCrossLibDir) : Join(root, "lnk") + "/../lib64";
    bool compileOnly = false, trace = false;
    for (int k = 1; k < argc; ++k) {
        if (!std::strcmp(argv[k], "-dumpversion") || !std::strcmp(argv[k], "-dumpfullversion")) {
            out("21.1.0\n");
            return 0;
        }
        if (!std::strcmp(argv[k], "-print-search-dirs")) {
            out("programs: =" + root + "/bin" + (logged ? ":" + root + "/libexec" : std::string()) + "\nlibraries: =" + gcc + ":" + up + "\n");
            return 0;
        }
        if (!std::strcmp(argv[k], "-E")) {
            errOut(std::string("Target: ") + (cross ? "aarch64-unknown-linux-gnu" : "x86_64-unknown-linux-gnu") +
                   "\n#include <...> search starts here:\n " + root + "/include\nEnd of search list.\n");
            return 0;
        }
        if (!std::strcmp(argv[k], "-c")) compileOnly = true;
        if (!std::strcmp(argv[k], "-Wl,--trace")) trace = true;
    }
    // A static link needs libc.a (SANDBOX-001 rule 3).
    for (int k = 1; k < argc; ++k) {
        if (!std::strcmp(argv[k], "-static") && !Exists(gcc + "/libc.a") && !Exists(up + "/libc.a")) {
            errOut("fake clang: cannot find -lc\n");
            return 1;
        }
    }
    // As clang selects a GCC installation by its crtbegin.o.
    std::vector<std::string> needs = {gcc + "/crtbegin.o"};
    needs.push_back(cross ? (compileOnly ? gcc + "/crtbegin.o" : up + "/crt1.o") : up + "/libfake.a");
    if (cross && !compileOnly) needs.push_back(up + "/libc.so");
    for (const auto& need : needs) {
        if (!Exists(need)) {
            errOut("fake clang: " + need + " isn't found\n");
            return 1;
        }
    }
    // A cross link finds each -l<name> in its library directories, as
    // lib<name>.so or lib<name>.a, and names what it reads with --trace.
    if (cross && !compileOnly) {
        std::vector<std::string> read = {up + "/crt1.o", up + "/libc.so"};
        for (int k = 1; k < argc; ++k) {
            if (std::strncmp(argv[k], "-l", 2) != 0) continue;
            const std::string name = argv[k] + 2;
            std::optional<std::string> found;
            for (const auto& d : {gcc, up}) {
                for (const auto& f : {d + "/lib" + name + ".so", d + "/lib" + name + ".a"}) {
                    if (!found && Exists(f)) found = f;
                }
            }
            if (!found) {
                errOut("fake clang: cannot find -l" + name + "\n");
                return 1;
            }
            read.push_back(*found);
        }
        if (trace) {
            for (const auto& f : read) out(f + "\n");
        }
    }
    for (int k = 1; k + 1 < argc; ++k) {
        if (!std::strcmp(argv[k], "-MF")) WriteFile(argv[k + 1], "");
    }
    for (int k = 1; k + 1 < argc; ++k) {
        if (!std::strcmp(argv[k], "-o")) return WriteFile(argv[k + 1], "fake output\n", 0777) ? 0 : 1;
    }
    errOut("fake clang: no -o\n");
    return 1;
}

// fake-g++ and fake-gcc, a gcc whose library directories go through its bin
// and a link with ".." (helper.hpp).
int fakeGcc(int argc, char** argv) {
    const std::string bin = filepath::Dir(argv[0]).str(), root = filepath::Dir(bin).str();
    const std::string gcc = bin + "/../lib/gcc/x86_64-linux-gnu/16", sys = bin + "/../sysroot/usr/lib/../lib64";
    bool compileOnly = false;
    for (int k = 1; k < argc; ++k) {
        const std::string_view a = argv[k];
        if (a == "-dumpversion" || a == "-dumpfullversion") {
            out("16.2.0\n");
            return 0;
        }
        if (a == "-print-search-dirs") {
            out("programs: =" + root + "/libexec\nlibraries: =" + gcc + ":" + sys + "\n");
            return 0;
        }
        if (a == "-E") {
            errOut("Target: x86_64-linux-gnu\n#include <...> search starts here:\n " + root + "/include\nEnd of search list.\n");
            return 0;
        }
        if (a == "-c") compileOnly = true;
    }
    std::vector<std::string> needs = {gcc + "/crtbegin.o", sys + "/libfake.a"};
    if (!compileOnly) {
        for (const auto& lib : ReadLines(gcc + "/plugin-needs")) needs.push_back(lib);
    }
    for (const auto& need : needs) {
        if (!Exists(need)) {
            errOut("fake gcc: " + need + " isn't found\n");
            return 1;
        }
    }
    for (int k = 1; k + 1 < argc; ++k) {
        if (!std::strcmp(argv[k], "-MF")) WriteFile(argv[k + 1], "");
    }
    for (int k = 1; k + 1 < argc; ++k) {
        if (!std::strcmp(argv[k], "-o")) return WriteFile(argv[k + 1], "fake output\n", 0777) ? 0 : 1;
    }
    errOut("fake gcc: no -o\n");
    return 1;
}

// ---- sh, in the images of Dockerfile RUN tests (DOCKER-004)

// The words of a shell command line, with '...' and "..." quoting, and the
// operators &&, ||, ;, newline, > and >> as words of their own.
std::vector<std::string> shWords(const std::string& s) {
    std::vector<std::string> out;
    std::string w;
    bool in = false;
    auto end = [&] {
        if (in) out.push_back(w);
        w.clear();
        in = false;
    };
    for (std::size_t k = 0; k < s.size(); ++k) {
        char c = s[k];
        if (c == '\'' || c == '"') {
            std::size_t e = s.find(c, k + 1);
            if (e == std::string::npos) e = s.size();
            w += s.substr(k + 1, e - k - 1);
            in = true;
            k = e;
        } else if (c == ' ' || c == '\t') {
            end();
        } else if (c == '\n' || c == ';') {
            end();
            out.push_back(";");
        } else if ((c == '&' || c == '|') && k + 1 < s.size() && s[k + 1] == c) {
            end();
            out.push_back(std::string(2, c));
            ++k;
        } else if (c == '>') {
            end();
            if (k + 1 < s.size() && s[k + 1] == '>') {
                out.push_back(">>");
                ++k;
            } else {
                out.push_back(">");
            }
        } else if (c == '$' && k + 1 < s.size() && (s[k + 1] == '{' || s[k + 1] == '_' || std::isalpha(static_cast<unsigned char>(s[k + 1])))) {
            // $NAME and ${NAME}, unquoted, from the environment.
            const bool braced = s[k + 1] == '{';
            std::size_t b = k + (braced ? 2 : 1), e = b;
            while (e < s.size() && (s[e] == '_' || std::isalnum(static_cast<unsigned char>(s[e])))) ++e;
            w += std::string(os::Getenv(s.substr(b, e - b)).view());
            in = true;
            k = braced && e < s.size() && s[e] == '}' ? e : e - 1;
        } else {
            w += c;
            in = true;
        }
    }
    end();
    return out;
}

// The rows of /etc/passwd or /etc/group.
std::vector<std::vector<std::string>> idTable(const std::string& file) {
    std::vector<std::vector<std::string>> rows;
    auto [b, err] = os::ReadFile(file);
    if (err) return rows;
    std::string text(gopp::asStringView(b));
    std::size_t a = 0;
    while (a < text.size()) {
        std::size_t nl = text.find('\n', a);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(a, nl - a);
        a = nl + 1;
        std::vector<std::string> f;
        for (std::size_t i = 0; i <= line.size();) {
            std::size_t c = line.find(':', i);
            if (c == std::string::npos) c = line.size();
            f.push_back(line.substr(i, c - i));
            i = c + 1;
        }
        rows.push_back(std::move(f));
    }
    return rows;
}

std::optional<int> idOf(const std::string& name, const std::string& file) {
    if (!name.empty() && name.find_first_not_of("0123456789") == std::string::npos) return std::stoi(name);
    for (const auto& r : idTable(file)) {
        if (r.size() >= 3 && r[0] == name) return std::stoi(r[2]);
    }
    return std::nullopt;
}

// One simple command, its output to out; its exit code.
int shCommand(const std::vector<std::string>& a, std::string& out) {
    const std::string& c = a[0];
    auto arg = [&](std::size_t k) { return k < a.size() ? a[k] : std::string(); };
    if (c == "true" || c == ":") return 0;
    if (c == "false") return 1;
    if (c == "echo") {
        for (std::size_t k = 1; k < a.size(); ++k) out += (k > 1 ? " " : "") + a[k];
        out += "\n";
        return 0;
    }
    if (c == "cat") {
        for (std::size_t k = 1; k < a.size(); ++k) {
            auto [b, err] = os::ReadFile(a[k]);
            if (err) return fail("cat: " + a[k], err);
            out += std::string(gopp::asStringView(b));
        }
        return 0;
    }
    if (c == "test") {
        auto [fi, err] = os::Stat(arg(2));
        if (arg(1) == "-e") return err ? 1 : 0;
        if (arg(1) == "-f") return !err && fi->Mode().IsRegular() ? 0 : 1;
        if (arg(1) == "-d") return !err && fi->IsDir() ? 0 : 1;
        if (arg(1) == "-s") return !err && fi->Size() > 0 ? 0 : 1;
        return 2;
    }
    if (c == "touch") {
        for (std::size_t k = 1; k < a.size(); ++k) {
            auto [f, err] = os::OpenFile(a[k], os::O_WRONLY_ | os::O_CREATE_, 0644);
            if (err) return fail("touch: " + a[k], err);
            f->Close();
        }
        return 0;
    }
    if (c == "mkdir") {
        for (std::size_t k = 1; k < a.size(); ++k) {
            if (a[k] == "-p") continue;
            if (auto err = os::MkdirAll(a[k], 0755)) return fail("mkdir: " + a[k], err);
        }
        return 0;
    }
    if (c == "rm") {
        for (std::size_t k = 1; k < a.size(); ++k) {
            if (a[k].starts_with("-")) continue;
            if (auto err = os::RemoveAll(a[k])) return fail("rm: " + a[k], err);
        }
        return 0;
    }
    if (c == "ln" && arg(1) == "-s") return os::Symlink(arg(2), arg(3)) ? 1 : 0;
    if (c == "mv") return os::Rename(arg(1), arg(2)) ? 1 : 0;
    if (c == "chmod") {
        int mode = std::stoi(arg(1), nullptr, 8);
        if (auto err = gopp::syscall::Chmod(arg(2), static_cast<gopp::uint32>(mode))) return fail("chmod: " + arg(2), err);
        return 0;
    }
    if (c == "chown") {
        std::string spec = arg(1);
        std::string user = spec.substr(0, spec.find(':'));
        std::string group = spec.find(':') == std::string::npos ? std::string() : spec.substr(spec.find(':') + 1);
        auto uid = idOf(user, "/etc/passwd");
        auto gid = group.empty() ? std::optional<int>(-1) : idOf(group, "/etc/group");
        if (!uid || !gid) {
            errOut("chown: invalid user: " + spec + "\n");
            return 1;
        }
        if (auto err = os::Lchown(arg(2), *uid, *gid)) return fail("chown: " + arg(2), err);
        return 0;
    }
    if (c == "useradd") {
        bool home = false;
        std::optional<int> uid;
        std::string name;
        for (std::size_t k = 1; k < a.size(); ++k) {
            if (a[k] == "-m") home = true;
            else if (a[k] == "-u") uid = std::stoi(arg(++k));
            else name = a[k];
        }
        if (!uid) {
            int next = 1000;
            for (const auto& r : idTable("/etc/passwd")) {
                if (r.size() >= 3 && std::stoi(r[2]) >= next && std::stoi(r[2]) < 60000) next = std::stoi(r[2]) + 1;
            }
            uid = next;
        }
        const std::string dir = "/home/" + name;
        auto append = [&](const std::string& file, const std::string& line) {
            auto [f, err] = os::OpenFile(file, os::O_WRONLY_ | os::O_APPEND_ | os::O_CREATE_, 0644);
            if (err) return fail("useradd: " + file, err);
            f->WriteString(line);
            f->Close();
            return 0;
        };
        if (append("/etc/passwd", std::format("{}:x:{}:{}::{}:/bin/sh\n", name, *uid, *uid, dir)) || append("/etc/group", std::format("{}:x:{}:\n", name, *uid))) return 1;
        if (home) {
            if (auto err = os::MkdirAll(dir, 0755)) return fail("useradd: " + dir, err);
            if (auto err = os::Lchown(dir, *uid, *uid)) return fail("useradd: " + dir, err);
        }
        return 0;
    }
    if (c == "id") {
        if (arg(1) == "-u") out += std::to_string(os::Getuid()) + "\n";
        else if (arg(1) == "-g") out += std::to_string(os::Getgid()) + "\n";
        else if (arg(1) == "-G") {
            auto [groups, err] = os::Getgroups();
            for (std::size_t k = 0; k < groups.size(); ++k) out += (k ? " " : "") + std::to_string(groups[k]);
            out += "\n";
        } else return 2;
        return 0;
    }
    if (c == "pwd") {
        auto [wd, err] = os::Getwd();
        out += wd.str() + "\n";
        return 0;
    }
    if (c == "env") {
        for (const auto& e : os::Environ()) out += e.str() + "\n";
        return 0;
    }
    if (c == "exit") return arg(1).empty() ? 0 : std::stoi(arg(1));
    // A program of the image's, by its path.
    if (c.find('/') != std::string::npos) {
        std::vector<gopp::string> rest;
        for (std::size_t k = 1; k < a.size(); ++k) rest.push_back(gopp::string(a[k]));
        auto cmd = gopp::os::exec::Command(c, std::span<const gopp::string>(rest));
        auto [o, err] = cmd->CombinedOutput();
        out += std::string(gopp::asStringView(o));
        if (err) return cmd->ProcessState ? cmd->ProcessState->ExitCode() : 127;
        return 0;
    }
    // The test program's own commands, such as fetch.
    return run(a);
}

// sh -c <script>: runs commands of the shell's grammar this test program
// knows: lists with &&, || and ;, and > and >> redirections.
int fakeSh(int argc, char** argv) {
    std::string script;
    for (int k = 1; k < argc; ++k) {
        std::string s = argv[k];
        if (s.starts_with("-") && s.find('c') != std::string::npos && k + 1 < argc) {
            script = argv[k + 1];
            break;
        }
    }
    std::vector<std::string> words = shWords(script);
    int status = 0;
    std::string op = ";";
    for (std::size_t k = 0; k < words.size();) {
        std::vector<std::string> cmd;
        std::string redirect, mode;
        while (k < words.size() && words[k] != "&&" && words[k] != "||" && words[k] != ";") {
            if ((words[k] == ">" || words[k] == ">>") && k + 1 < words.size()) {
                mode = words[k];
                redirect = words[k + 1];
                k += 2;
                continue;
            }
            cmd.push_back(words[k++]);
        }
        std::string next = k < words.size() ? words[k++] : ";";
        const bool skip = (op == "&&" && status != 0) || (op == "||" && status == 0);
        op = next;
        if (skip || cmd.empty()) continue;
        std::string printed;
        status = shCommand(cmd, printed);
        if (redirect.empty()) {
            out(printed);
        } else {
            auto [f, err] = os::OpenFile(redirect, os::O_WRONLY_ | os::O_CREATE_ | (mode == ">>" ? os::O_APPEND_ : os::O_TRUNC_), 0644);
            if (err) {
                status = fail("sh: " + redirect, err);
                continue;
            }
            f->WriteString(printed);
            f->Close();
        }
        if (cmd[0] == "exit") return status;
    }
    return status;
}

// vswhere.exe, cl.exe, lib.exe and link.exe, faked for the search for an
// installed msvc and for the jobs that use one (helper.hpp, CXX-009).
int fakeMsvc(int argc, char** argv) {
    const std::string self = Base(argv[0]);
    const std::string dir = filepath::Dir(argv[0]).str();
    auto contents = [](const std::string& p) -> std::optional<std::string> {
        auto [d, err] = os::ReadFile(p);
        if (err) return std::nullopt;
        return std::string(gopp::asStringView(d));
    };
    if (self == "vswhere.exe") {
        std::string args;
        for (int k = 1; k < argc; ++k) args += std::string(k > 1 ? " " : "") + argv[k];
        WriteFile(Join(dir, "vswhere.args"), args);
        out(contents(Join(dir, "vswhere.json")).value_or("[]"));
        return 0;
    }
    if (self == "cl.exe" && argc == 1) {
        // Counted, one character a run, in cl.runs beside it (CXX-009 rule 8).
        WriteFile(Join(dir, "cl.runs"), contents(Join(dir, "cl.runs")).value_or("") + "x");
        std::string v = contents(Join(dir, "cl.version")).value_or("0.0");
        while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.pop_back();
        errOut("Microsoft (R) C/C++ Optimizing Compiler Version " + v + " for x64\nCopyright (C) Microsoft Corporation.  All rights reserved.\n\n");
        out("usage: cl [ option... ] filename... [ /link linkoption... ]\n");
        return 0;
    }
    // A compile, archive or link: its command line, one argument a line,
    // and the contents of the files it names, to its output.
    const std::string option = self == "cl.exe" ? "/Fo" : "/OUT:";
    std::string text = std::string(argv[0]) + "\n", output;
    for (int k = 1; k < argc; ++k) {
        const std::string a = argv[k];
        text += a + "\n";
        if (a.starts_with(option)) output = a.substr(option.size());
    }
    for (int k = 1; k < argc; ++k) {
        if (argv[k][0] == '/') {
            if (auto c = contents(argv[k]); c && !std::string(argv[k]).starts_with(option)) text += *c;
        }
    }
    if (output.empty()) {
        errOut("fake " + self + ": no " + option + "\n");
        return 2;
    }
    WriteFile(output, text);
    return 0;
}

}  // namespace

namespace {

// old-g++ and old-gcc: a gcc that reports 14.2.0 and otherwise runs the
// real driver its link's .real file names (CXX-014).
int oldGcc(int argc, char** argv) {
    for (int k = 1; k < argc; ++k) {
        const std::string_view a(argv[k]);
        if (a == "-dumpversion" || a == "-dumpfullversion") {
            out("14.2.0\n");
            return 0;
        }
    }
    auto [named, rerr] = os::ReadFile(std::string(argv[0]) + ".real");
    if (rerr) return fail(std::string(argv[0]) + ".real", rerr);
    std::string real(gopp::asStringView(named));
    while (!real.empty() && (real.back() == '\n' || real.back() == '\r')) real.pop_back();
    std::vector<gopp::string> args;
    for (int k = 1; k < argc; ++k) args.push_back(gopp::string(argv[k]));
    auto cmd = os::exec::Command(real, std::span<const gopp::string>(args));
    auto stdoutBuf = gopp::make_ptr<gopp::bytes::Buffer>();
    auto stderrBuf = gopp::make_ptr<gopp::bytes::Buffer>();
    cmd->Stdout = stdoutBuf;
    cmd->Stderr = stderrBuf;
    gopp::error err = cmd->Run();
    out(std::string(gopp::asStringView(stdoutBuf->Bytes())));
    errOut(std::string(gopp::asStringView(stderrBuf->Bytes())));
    if (err) return cmd->ProcessState ? cmd->ProcessState->ExitCode() : 127;
    return 0;
}

}  // namespace

std::optional<int> HelperMain(int argc, char** argv) {
    if (argc >= 1 && (Base(argv[0]) == "old-g++" || Base(argv[0]) == "old-gcc")) return oldGcc(argc, argv);
    // As /bin/sh of the images the tests of Dockerfile RUN steps build on
    // (DOCKER-004), with -c; as sh without it, the helper (SANDBOX-001 S28).
    if (argc >= 3 && Base(argv[0]) == "sh" && std::string(argv[1]).starts_with("-") && std::string(argv[1]).find('c') != std::string::npos) return fakeSh(argc, argv);
    if (argc >= 1 && (Base(argv[0]) == "rustc" || Base(argv[0]) == "cargo")) return fakeRust(argc, argv);
    if (argc >= 1 && Base(argv[0]) == "fake-perl") return fakePerl(argc, argv);
    if (argc >= 1 && (Base(argv[0]) == "vswhere.exe" || Base(argv[0]) == "cl.exe" || Base(argv[0]) == "lib.exe" || Base(argv[0]) == "link.exe")) {
        return fakeMsvc(argc, argv);
    }
    if (argc >= 1 && (Base(argv[0]) == "fake-clang++" || Base(argv[0]) == "fake-clang" || Base(argv[0]) == "fake-cross-clang++" ||
                      Base(argv[0]) == "fake-cross-clang" || Base(argv[0]) == "logged-clang++" || Base(argv[0]) == "logged-clang")) {
        return fakeClang(argc, argv);
    }
    if (argc >= 1 && (Base(argv[0]) == "fake-g++" || Base(argv[0]) == "fake-gcc")) return fakeGcc(argc, argv);
    // As "ld", "as" or "ar": another assembler, linker or archiver than the
    // toolchain's, on the client's PATH (IDENT-001 rule 9).
    if (argc >= 1 && (Base(argv[0]) == "ld" || Base(argv[0]) == "as" || Base(argv[0]) == "ar")) {
        errOut("fake " + Base(argv[0]) + ": not the toolchain's\n");
        return 1;
    }
    // As "nix-store": one that fails, for DIST-005's error (S13).
    if (argc >= 1 && Base(argv[0]) == "nix-store") {
        errOut("error: fake nix-store failure\nsecond line\n");
        return 3;
    }
    // As "jolt": Jolt's command line, for the tests that run it from a
    // shell, as its completion scripts do (CLI-001), and in a container of
    // Jolt's image (DIST-009), where jolt __jolt-test runs the helper.
    if (argc >= 1 && Base(argv[0]) == "jolt" && !(argc >= 2 && std::strcmp(argv[1], helperArg) == 0)) {
        auto [cwd, err] = os::Getwd();
        if (err) return 2;
        return jolt::cli::Main(std::vector<std::string>(argv + 1, argv + argc), cwd.str(), os::Stdout, os::Stderr);
    }
    if (argc >= 1 && Base(argv[0]) == "nix-instantiate") return fakeNixInstantiate(argc, argv);
    if (argc >= 1 && Base(argv[0]) == "nix-shell") return fakeNixShell(argc, argv);
    if (argc < 2 || std::strcmp(argv[1], helperArg) != 0) return std::nullopt;
    std::vector<std::string> a(argv + 2, argv + argc);
    return run(a);
}

bool NixStoreReadOnly() {
#if defined(_WIN32)
    return false;  // no Nix on Windows
#else
    using gopp::unix::Access;
    return !Access("/nix/var/nix/db", gopp::unix::R_OK_) && Access("/nix/var/nix/db", gopp::unix::W_OK_) &&
           !Exists("/nix/var/nix/daemon-socket/socket");
#endif
}

std::optional<std::string> OnPath(const std::string& name) {
#if defined(_WIN32)
    // With the extensions of PATHEXT: g++.exe, npm.cmd.
    return ident::FindOnPath(name, os::Getenv("PATH").str());
#else
#if defined(__APPLE__)
    // macOS' /usr/bin/g++ and gcc are Apple's clang, which isn't a gcc
    // toolchain (docs/macos-port.md): jolt finds no gcc on such a PATH.
    const bool gcc = name == "g++" || name == "gcc";
#else
    const bool gcc = false;
#endif
    std::string p(os::Getenv("PATH").view());
    for (std::size_t a = 0; a <= p.size();) {
        std::size_t c = p.find(':', a);
        if (c == std::string::npos) c = p.size();
        if (c > a) {
            // As std::filesystem::path's /: not cleaned.
            std::string dir = p.substr(a, c - a);
            std::string cand = dir + (dir.ends_with('/') ? "" : "/") + name;
            if (IsRegular(cand)) return gcc && dir == "/usr/bin" ? std::nullopt : std::optional(cand);
        }
        a = c + 1;
    }
    return std::nullopt;
#endif
}

std::string OnThisOs(std::string workspace) {
#if defined(_WIN32)
    const std::string from = "  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n";
    for (std::size_t k = workspace.find(from); k != std::string::npos; k = workspace.find(from, k + 1)) {
        workspace.replace(workspace.find("linux", k), 5, "windows");
    }
    for (const std::string rm : {"    use host.rm\n", "host rm\n"}) {
        for (std::size_t k = workspace.find(rm); k != std::string::npos; k = workspace.find(rm, k)) workspace.erase(k, rm.size());
    }
#endif
    return workspace;
}

std::string UnixLines(std::string text) {
    std::erase(text, '\r');
    return text;
}

bool HasShell() {
#if defined(_WIN32)
    return true;
#else
    return Exists("/bin/sh");
#endif
}

std::string HelperProgram() {
#if !defined(__linux__)
    auto [self, err] = os::Executable();
    return err ? std::string() : Canonical(self.str());
#else
    return Canonical("/proc/self/exe");
#endif
}

std::vector<std::string> Helper(std::vector<std::string> command) {
    command.insert(command.begin(), {HelperProgram(), helperArg});
    return command;
}

std::vector<sandbox::Mount> HelperMounts() {
    std::vector<sandbox::Mount> out = {{HelperProgram(), false}};
    for (const auto& lib : ident::SharedLibraries(HelperProgram())) out.push_back({lib, false});
    if (Exists("/etc/ld.so.cache")) out.push_back({"/etc/ld.so.cache", false});
    return out;
}

namespace {
// HelperOnPath's directory, made once, under a sync::Once: making it parks
// (ADR-0021), which a function-local static's initializer must not.
gopp::sync::Once helperOnPathOnce;
std::string helperOnPathDir;
}  // namespace

std::string HelperOnPath() {
    helperOnPathOnce.Do([] {
        std::string home(os::Getenv("HOME").view());
        helperOnPathDir = Join(home.empty() ? std::string(".") : home, ".cache/jolt-tests", "bin-" + std::to_string(os::Getpid()));
        RemoveAll(helperOnPathDir);
        MkdirAll(helperOnPathDir);
        Symlink(HelperProgram(), Join(helperOnPathDir, std::string("jolttest") + ExeSuffix));
        std::string path(os::Getenv("PATH").view());
        os::Setenv("PATH", helperOnPathDir + (path.empty() ? std::string() : PathSep + path));
    });
    return helperOnPathDir;
}

void RemoveHelperOnPath() {
    if (!helperOnPathDir.empty()) RemoveAll(helperOnPathDir);
}

std::string FakeNixPrograms(const std::string& dir) {
    MkdirAll(dir);
    for (const char* p : {"nix-instantiate", "nix-shell"}) {
        Remove(Join(dir, p));
        Symlink(HelperProgram(), Join(dir, p));
    }
    return dir;
}

std::string FakeRustToolchain(const std::string& sysroot, const std::vector<std::string>& targets) {
    const std::string bin = Join(sysroot, "bin");
    MkdirAll(bin);
    for (const char* p : {"rustc", "cargo"}) {
        Remove(Join(bin, p));
        Symlink(HelperProgram(), Join(bin, p));
    }
    for (const auto& t : targets) WriteFile(Join(sysroot, "lib/rustlib/" + t + "/lib/marker"), "\n");
    return bin;
}

std::string FakeClangToolchain(const std::string& root) {
    const std::string bin = Join(root, "bin");
    MkdirAll(bin);
    for (const char* p : {"fake-clang++", "fake-clang"}) {
        Remove(Join(bin, p));
        Symlink(HelperProgram(), Join(bin, p));
    }
    // Its archiver beside its drivers, where a toolchain outside the Nix
    // store finds it (IDENT-001 rule 9).
    WriteFile(Join(bin, "ar"), "", 0777);
    MkdirAll(Join(root, "include"));
    WriteFile(Join(root, "lib/gcc/x86_64-linux-gnu/16/crtbegin.o"), "crtbegin\n");
    MkdirAll(Join(root, "sub/dir"));
    Remove(Join(root, "lnk"));
    Symlink("sub/dir", Join(root, "lnk"));
    WriteFile(Join(root, "sub/lib64/libfake.a"), "!<arch>\n");
    return bin;
}

std::string FakeGccToolchain(const std::string& root) {
    const std::string bin = Join(root, "bin");
    MkdirAll(bin);
    for (const char* p : {"fake-g++", "fake-gcc"}) {
        Remove(Join(bin, p));
        Symlink(HelperProgram(), Join(bin, p));
    }
    WriteFile(Join(bin, "ar"), "", 0777);
    MkdirAll(Join(root, "include"));
    WriteFile(Join(root, "lib/gcc/x86_64-linux-gnu/16/crtbegin.o"), "crtbegin\n");
    WriteFile(Join(root, "sysroot/usr/lib64/libfake.a"), "!<arch>\n");
    Remove(Join(root, "sysroot/usr/lib"));
    Symlink("lib64", Join(root, "sysroot/usr/lib"));
    return bin;
}

std::string OldGccToolchain(const std::string& root, const std::string& cxx, const std::string& cc, const std::string& as, const std::string& ld,
                            const std::string& ar) {
    const std::string bin = Join(root, "bin");
    MkdirAll(bin);
    for (const auto& [name, real] : {std::pair<std::string, std::string>{"old-g++", cxx}, {"old-gcc", cc}}) {
        Remove(Join(bin, name));
        Symlink(HelperProgram(), Join(bin, name));
        WriteFile(Join(bin, name + ".real"), real + "\n");
    }
    // Its as, ld and ar beside its drivers, where a toolchain outside the
    // Nix store finds them (IDENT-001 rule 9).
    for (const auto& [name, real] : {std::pair<std::string, std::string>{"as", as}, {"ld", ld}, {"ar", ar}}) {
        Remove(Join(bin, name));
        Symlink(real, Join(bin, name));
    }
    return bin;
}

std::string FakeLoggedClangToolchain(const std::string& root) {
    const std::string bin = FakeClangToolchain(root);
    for (const char* p : {"logged-clang++", "logged-clang"}) {
        Remove(Join(bin, p));
        Symlink(HelperProgram(), Join(bin, p));
    }
    // Its as and ld, in its second program directory.
    WriteFile(Join(root, "libexec/as"), "as\n", 0777);
    WriteFile(Join(root, "libexec/ld"), "ld\n", 0777);
    return bin;
}

std::string FakeCrossClangToolchain(const std::string& root, const std::string& sysdir) {
    const std::string bin = Join(root, "bin");
    MkdirAll(bin);
    for (const char* p : {"fake-cross-clang++", "fake-cross-clang"}) {
        Remove(Join(bin, p));
        Symlink(HelperProgram(), Join(bin, p));
    }
    // An archiver to be found on PATH, which an executable's build never runs.
    WriteFile(Join(bin, "ar"), "", 0777);
    MkdirAll(Join(root, "include"));
    WriteFile(Join(root, "lib/gcc-cross/aarch64-linux-gnu/14/crtbegin.o"), "crtbegin\n");
    WriteFile(Join(sysdir, "crt1.o"), "crt1\n");
    WriteFile(Join(sysdir, "libc.so"), "libc\n");
    WriteFile(Join(sysdir, "libz.so"), "libz\n");
    return bin;
}

std::string FakeBinutils(const std::string& dir) {
    MkdirAll(dir);
    for (const char* p : {"as", "ld", "ar"}) {
        Remove(Join(dir, p));
        Symlink(HelperProgram(), Join(dir, p));
    }
    return dir;
}

std::vector<std::pair<std::string, std::string>> EnvironmentWithPath(const std::string& dir) {
    std::vector<std::pair<std::string, std::string>> env;
    bool found = false;
    for (const auto& e : os::Environ()) {
        std::string kv(e.view());
        auto eq = kv.find('=');
        if (eq == std::string::npos) continue;
        std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
        if (k == "PATH") {
            v = dir + (v.empty() ? "" : ":" + v);
            found = true;
        }
        env.emplace_back(k, v);
    }
    if (!found) env.emplace_back("PATH", dir);
    return env;
}

std::vector<std::string> FakeNixCalls(const std::string& file) { return ReadLines(file + ".calls"); }

std::string WithoutClientWork(const std::string& printed) {
    std::string out;
    bool dropError = false;
    for (std::size_t at = 0; at < printed.size();) {
        std::size_t end = printed.find('\n', at);
        end = end == std::string::npos ? printed.size() : end + 1;
        const std::string line = printed.substr(at, end - at);
        at = end;
        // A failed download's or upload's error follows its line.
        if (dropError && !line.starts_with("succeeded ") && !line.starts_with("failed ")) {
            dropError = false;
            continue;
        }
        dropError = false;
        bool work = false;
        for (const char* state : {"succeeded ", "failed "}) {
            if (!line.starts_with(state)) continue;
            for (const char* kind : {"nix.prepare ", "index ", "toolchain.discover ", "image.unpack ", "stage ", "download ", "upload "}) {
                if (line.compare(std::strlen(state), std::strlen(kind), kind) == 0) {
                    work = true;
                    dropError = std::string(state) == "failed " && (std::string(kind) == "download " || std::string(kind) == "upload ");
                }
            }
        }
        if (!work) out += line;
    }
    return out;
}

// Files and paths (helper.hpp).

std::string Dir(std::string_view path) { return std::string(jolt::paths::Dir(path).view()); }
std::string Base(std::string_view path) { return std::string(jolt::paths::Base(path).view()); }

std::string TempDir() { return std::string(jolt::paths::FromOS(os::TempDir()).view()); }

bool MkdirAll(std::string_view path) { return !os::MkdirAll(path, 0777); }

void RemoveAll(std::string_view path) { os::RemoveAll(path); }

bool Remove(std::string_view path) { return !os::Remove(path); }

std::string ReadFile(std::string_view path) {
    auto [data, err] = os::ReadFile(path);
    return err ? std::string() : std::string(gopp::asStringView(data));
}

bool WriteFile(std::string_view path, std::string_view text, unsigned perm) {
    MkdirAll(Dir(path));
    return !os::WriteFile(path, text, perm);
}

bool AppendFile(std::string_view path, std::string_view text) {
    MkdirAll(Dir(path));
    auto [f, err] = os::OpenFile(path, os::O_WRONLY_ | os::O_CREATE_ | os::O_APPEND_, 0666);
    if (err) return false;
    auto [n, werr] = f->WriteString(text);
    auto cerr = f->Close();
    return !werr && !cerr;
}

std::vector<std::string> ReadLines(std::string_view path) {
    std::vector<std::string> lines;
    std::string text = ReadFile(path);
    for (std::size_t a = 0; a < text.size();) {
        std::size_t nl = text.find('\n', a);
        if (nl == std::string::npos) nl = text.size();
        lines.push_back(text.substr(a, nl - a));
        a = nl + 1;
    }
    return lines;
}

bool Exists(std::string_view path) { return !os::Stat(path).second; }

bool IsDir(std::string_view path) {
    auto [fi, err] = os::Stat(path);
    return !err && fi->IsDir();
}

bool IsRegular(std::string_view path) {
    auto [fi, err] = os::Stat(path);
    return !err && fi->Mode().IsRegular();
}

bool IsExecutable(const std::string& path) {
#if defined(_WIN32)
    return IsRegular(path);
#else
    return IsRegular(path) && !gopp::unix::Access(path, gopp::unix::X_OK_);
#endif
}

bool IsSymlink(std::string_view path) {
    auto [fi, err] = os::Lstat(path);
    return !err && (fi->Mode() & gopp::fs::ModeSymlink);
}

bool LstatExists(std::string_view path) { return !os::Lstat(path).second; }

bool LstatIsDir(std::string_view path) {
    auto [fi, err] = os::Lstat(path);
    return !err && fi->IsDir();
}

bool LstatIsRegular(std::string_view path) {
    auto [fi, err] = os::Lstat(path);
    return !err && fi->Mode().IsRegular();
}

std::string Readlink(std::string_view path) {
    auto [target, err] = jolt::paths::Readlink(path);  // Jolt's form (DSL-002 rule 10)
    return err ? std::string() : std::string(target.view());
}

bool Symlink(std::string_view target, std::string_view link) { return !os::Symlink(target, link); }

std::string Canonical(std::string_view path) {
    auto [abs, err] = jolt::paths::Abs(path);
    if (err) return {};
    auto [real, rerr] = jolt::paths::EvalSymlinks(abs);
    return rerr ? std::string() : std::string(real.view());
}

unsigned Perm(std::string_view path) {
    auto [fi, err] = os::Stat(path);
    return err ? 0u : static_cast<unsigned>(static_cast<gopp::uint32>(fi->Mode().Perm()));
}

bool Chmod(std::string_view path, unsigned perm) { return !os::Chmod(path, perm); }

long long ModTime(std::string_view path) {
    auto [fi, err] = os::Stat(path);
    return err ? 0 : fi->ModTime().UnixNano();
}

bool SetModTime(std::string_view path, long long ns) {
    return !os::Chtimes(path, gopp::time::Time{}, gopp::time::Unix(ns / 1000000000, ns % 1000000000));
}

bool CopyFile(std::string_view from, std::string_view to) { return !copyFile(from, to); }

std::vector<std::string> ReadDirNames(std::string_view dir) {
    std::vector<std::string> names;
    auto [entries, err] = os::ReadDir(dir);
    for (const auto& e : entries) names.emplace_back(e->Name().view());
    return names;
}

std::vector<std::string> WalkTree(std::string_view dir) {
    std::vector<std::string> out;
    std::string top(dir);
    filepath::WalkDir(top, [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>&, gopp::error err) -> gopp::error {
        if (err) return err;
        if (path == top) return nullptr;
        auto [rel, rerr] = filepath::Rel(top, path);
        if (!rerr) out.emplace_back(filepath::ToSlash(rel).view());
        return nullptr;
    });
    return out;
}

void MakeTreeWritable(std::string_view dir) {
    std::string top(dir);
    filepath::WalkDir(top, [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        // A directory is made searchable before WalkDir reads it.
        if (err || path == top || (d->Type() & gopp::fs::ModeSymlink)) return nullptr;
        auto [fi, ierr] = d->Info();
        if (!ierr) os::Chmod(path, fi->Mode().Perm() | 0700);
        return nullptr;
    });
}

bool IsEmptyDir(std::string_view dir) {
    auto [f, err] = os::Open(dir);
    if (err) return false;
    auto [entries, rerr] = f->ReadDir(1);
    f->Close();
    return entries.empty();
}

}  // namespace jolt::testing
