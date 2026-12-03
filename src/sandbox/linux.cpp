// The Linux sandbox (ADR-0008). The client starts its own executable again
// as the sandbox's PID 1 ("__jolt-sandbox-init"), in new user, mount, PID,
// network, UTS, IPC and cgroup namespaces. That fresh process sets up the file
// system with ordinary code, then forks and execs the command, waits for
// it, and exits with its exit code; when it exits, the kernel kills every
// process left in the namespace.
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>

#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace jolt::sandbox {

namespace fs = std::filesystem;

namespace {

constexpr const char* initArg = "__jolt-sandbox-init";
constexpr int setupFailed = 125;  // the init's exit code when the sandbox couldn't be set up

// ---- the spec, written by the client and read by the init

void put(std::ostream& o, const std::string& s) { o << s.size() << ':' << s << '\n'; }

std::string get(std::istream& in) {
    std::size_t n = 0;
    char colon = 0;
    in >> n >> colon;
    std::string s(n, '\0');
    in.read(s.data(), static_cast<std::streamsize>(n));
    in.get();  // '\n'
    return s;
}

void writeSpec(const fs::path& file, const Spec& s, const std::string& prog) {
    std::ofstream o(file, std::ios::binary);
    put(o, prog);
    put(o, std::to_string(s.argv.size()));
    for (const auto& a : s.argv) put(o, a);
    put(o, std::to_string(s.env.size()));
    for (const auto& [k, v] : s.env) {
        put(o, k);
        put(o, v);
    }
    put(o, s.cwd);
    put(o, std::to_string(s.mounts.size()));
    for (const auto& m : s.mounts) {
        put(o, m.path);
        put(o, m.writable ? "1" : "0");
        put(o, m.at);
    }
    put(o, s.tmp);
    put(o, s.home);
    put(o, s.scratch);
    put(o, std::to_string(s.cpus.size()));
    for (int c : s.cpus) put(o, std::to_string(c));
    put(o, std::to_string(s.timeout ? s.timeout->count() : -1));
    put(o, std::to_string(s.grace.count()));
    put(o, s.network ? "1" : "0");
}

struct ReadSpec {
    Spec spec;
    std::string prog;
};

ReadSpec readSpec(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    ReadSpec r;
    r.prog = get(in);
    for (std::size_t n = std::stoul(get(in)); n; --n) r.spec.argv.push_back(get(in));
    for (std::size_t n = std::stoul(get(in)); n; --n) {
        std::string k = get(in);
        r.spec.env.emplace_back(k, get(in));
    }
    r.spec.cwd = get(in);
    for (std::size_t n = std::stoul(get(in)); n; --n) {
        std::string p = get(in);
        bool writable = get(in) == "1";
        r.spec.mounts.push_back(Mount{p, writable, get(in)});
    }
    r.spec.tmp = get(in);
    r.spec.home = get(in);
    r.spec.scratch = get(in);
    for (std::size_t n = std::stoul(get(in)); n; --n) r.spec.cpus.push_back(std::stoi(get(in)));
    if (long long t = std::stoll(get(in)); t >= 0) r.spec.timeout = std::chrono::milliseconds(t);
    r.spec.grace = std::chrono::milliseconds(std::stoll(get(in)));
    r.spec.network = get(in) == "1";
    return r;
}

// ---- the init

struct SetupError {
    std::string message;
};

[[noreturn]] void fail(std::string what) { throw SetupError{what + ": " + std::strerror(errno)}; }

void check(int r, std::string what) {
    if (r != 0) fail(std::move(what));
}

// The flags of the mount that holds path, which an unprivileged bind mount
// must keep when it is remounted read-only.
unsigned long lockedFlags(const fs::path& path) {
    struct statvfs st;
    if (::statvfs(path.c_str(), &st) != 0) return 0;
    unsigned long f = 0;
    if (st.f_flag & ST_NOSUID) f |= MS_NOSUID;
    if (st.f_flag & ST_NODEV) f |= MS_NODEV;
    if (st.f_flag & ST_NOEXEC) f |= MS_NOEXEC;
    if (st.f_flag & ST_NOATIME) f |= MS_NOATIME;
    if (st.f_flag & ST_NODIRATIME) f |= MS_NODIRATIME;
    if (st.f_flag & ST_RELATIME) f |= MS_RELATIME;
    return f;
}

// The id of the host mount that holds path; nothing if the kernel can't say.
std::optional<std::uint64_t> mountId(const fs::path& path) {
    struct statx st;
    if (::statx(AT_FDCWD, path.c_str(), 0, STATX_MNT_ID, &st) != 0 || !(st.stx_mask & STATX_MNT_ID)) return std::nullopt;
    return st.stx_mnt_id;
}

void makeDirs(const fs::path& p) {
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec && !fs::is_directory(p)) {
        errno = ec.value();
        fail("can't create the directory " + p.string() + " in the sandbox");
    }
}

// Mounts host path at root/at (root/path if at is empty), read-only unless
// writable.
void bind(const fs::path& root, const fs::path& path, bool writable, const fs::path& at = {}) {
    fs::path target = root / (at.empty() ? path : at).relative_path();
    std::error_code ec;
    if (fs::is_directory(path, ec)) {
        makeDirs(target);
    } else {
        makeDirs(target.parent_path());
        // Read-only, so that a mount point that already exists in a
        // read-only mount above it can be used as it is.
        int fd = ::open(target.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) fail("can't create the mount point " + path.string() + " in the sandbox");
        ::close(fd);
    }
    check(::mount(path.c_str(), target.c_str(), nullptr, MS_BIND, nullptr), "can't mount " + path.string() + " into the sandbox");
    unsigned long flags = MS_REMOUNT | MS_BIND | MS_NOSUID | lockedFlags(path) | (writable ? 0UL : static_cast<unsigned long>(MS_RDONLY));
    check(::mount(nullptr, target.c_str(), nullptr, flags, nullptr), "can't make the mount of " + path.string() + " read-only");
}

void setUp(const Spec& s) {
    fs::path root = fs::path(s.scratch) / "root";
    makeDirs(root);
    // A private mount tree, so nothing propagates to the host.
    check(::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr), "can't make the mounts private");
    check(::mount("tmpfs", root.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, nullptr), "can't mount the sandbox's root");

    // /tmp and /var/tmp are the private temp directory. They come first, so
    // that allowed paths below /tmp on the host are mounted on top of them.
    for (const char* t : {"/tmp", "/var/tmp"}) {
        fs::path target = root / fs::path(t).relative_path();
        makeDirs(target);
        check(::mount(s.tmp.c_str(), target.c_str(), nullptr, MS_BIND, nullptr), "can't mount the temp directory");
    }
    // Then every allowed path, parents before the paths below them.
    std::vector<Mount> all = s.mounts;
    all.push_back(Mount{s.tmp, true});
    all.push_back(Mount{s.home, true});
    // With the machine's network, what name resolution and TLS trust read
    // (SANDBOX-004).
    if (s.network) {
        for (const auto& f : NetworkFiles()) all.push_back(Mount{f, false});
    }
    // A symbolic link is a symbolic link in the sandbox too, to the file it
    // resolves to, which is mounted instead: programs such as a relocatable
    // compiler find their files through the path they really are at.
    for (auto& m : all) {
        std::error_code ec;
        if (!fs::is_symlink(m.path, ec)) continue;
        fs::path target = fs::canonical(m.path, ec);
        if (ec) continue;
        // One shown at a fixed path is the file it resolves to there.
        if (!m.at.empty()) {
            m.path = target;
            continue;
        }
        fs::path link = root / fs::path(m.path).relative_path();
        makeDirs(link.parent_path());
        if (!fs::exists(fs::symlink_status(link, ec))) {
            check(::symlink(target.c_str(), link.c_str()), "can't create the link " + m.path + " in the sandbox");
        }
        m.path = target;
    }
    // By where they appear in the sandbox.
    auto depth = [](const Mount& m) {
        fs::path shown = m.at.empty() ? m.path : m.at;
        return std::distance(shown.begin(), shown.end());
    };
    std::stable_sort(all.begin(), all.end(), [&](const Mount& a, const Mount& b) { return depth(a) < depth(b); });
    // A path that a directory mounted above it already shows, from the same
    // mount of the host and as writable or not, isn't mounted again: fewer
    // mounts, and none below a directory's mount, which a sandbox started
    // inside this one couldn't bind (the kernel refuses a bind that would
    // uncover what a locked mount hides).
    std::map<fs::path, std::pair<std::uint64_t, bool>> mounted;  // path -> mount id, writable
    // Devices below /dev, such as a jobserver (ENGINE-005), go into the
    // sandbox's own /dev, once it is there.
    std::vector<Mount> devices;
    auto inDev = [](const Mount& m) {
        fs::path rel = fs::path(m.path).lexically_normal().lexically_relative("/dev");
        return m.at.empty() && fs::path(m.path).is_absolute() && !rel.empty() && *rel.begin() != ".." && rel != ".";
    };
    for (const auto& m : all) {
        if (inDev(m)) {
            devices.push_back(m);
            continue;
        }
        if (!m.at.empty()) {
            bind(root, fs::path(m.path), m.writable, fs::path(m.at));
            continue;
        }
        auto id = mountId(m.path);
        bool shown = false;
        for (fs::path p = fs::path(m.path).parent_path(); id && !p.empty(); p = p.parent_path()) {
            if (auto it = mounted.find(p); it != mounted.end()) {
                shown = it->second.first == *id && it->second.second == m.writable;
                break;
            }
            if (p == p.root_path()) break;
        }
        if (shown) continue;
        bind(root, fs::path(m.path), m.writable);
        mounted[fs::path(m.path).lexically_normal()] = {id.value_or(0), m.writable};
    }

    // /proc of the new PID namespace, and a minimal /dev (SANDBOX-002).
    makeDirs(root / "proc");
    check(::mount("proc", (root / "proc").c_str(), "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, nullptr), "can't mount /proc");
    makeDirs(root / "dev");
    // Not sticky and world-writable, tmpfs's default, as the host's /dev
    // isn't either: in such a directory the kernel refuses an O_CREAT open,
    // as a shell's > makes, of a device the job doesn't own.
    check(::mount("tmpfs", (root / "dev").c_str(), "tmpfs", MS_NOSUID | MS_NOEXEC, "mode=755"), "can't mount /dev");
    for (const char* dev : {"/dev/null", "/dev/zero", "/dev/random", "/dev/urandom"}) {
        fs::path target = root / fs::path(dev).relative_path();
        std::ofstream(target).close();
        check(::mount(dev, target.c_str(), nullptr, MS_BIND, nullptr), std::string("can't mount ") + dev + " into the sandbox");
    }
    for (auto [link, to] : {std::pair{"/dev/fd", "/proc/self/fd"}, std::pair{"/dev/stdin", "/proc/self/fd/0"},
                            std::pair{"/dev/stdout", "/proc/self/fd/1"}, std::pair{"/dev/stderr", "/proc/self/fd/2"}}) {
        check(::symlink(to, (root / fs::path(link).relative_path()).c_str()), std::string("can't create ") + link);
    }
    makeDirs(root / "dev/shm");
    check(::mount("tmpfs", (root / "dev/shm").c_str(), "tmpfs", MS_NOSUID | MS_NODEV, nullptr), "can't mount /dev/shm");
    for (const auto& m : devices) bind(root, fs::path(m.path), m.writable);

    // /etc/hosts holds only localhost (SANDBOX-002), unless the job has the
    // machine's network, which mounted the machine's (SANDBOX-004).
    if (!s.network) {
        makeDirs(fs::path(s.scratch) / "etc");
        std::ofstream(fs::path(s.scratch) / "etc/hosts") << "127.0.0.1 localhost\n::1 localhost\n";
        makeDirs(root / "etc");
        std::ofstream(root / "etc/hosts").close();
        check(::mount((fs::path(s.scratch) / "etc/hosts").c_str(), (root / "etc/hosts").c_str(), nullptr, MS_BIND, nullptr), "can't mount /etc/hosts");
    }

    // The working directory exists even if nothing in it is allowed: an
    // empty directory then (CXX-001).
    makeDirs(root / fs::path(s.cwd).relative_path());

    // Into the new root, read-only.
    check(::chdir(root.c_str()), "can't enter the sandbox's root");
    check(static_cast<int>(::syscall(SYS_pivot_root, ".", ".")), "can't switch to the sandbox's root");
    check(::umount2(".", MNT_DETACH), "can't detach the host's root");
    check(::chdir("/"), "can't enter the sandbox's root");
    check(::mount(nullptr, "/", nullptr, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, nullptr),
          "can't make the sandbox's root read-only");

    // The private loopback (SANDBOX-001); a job with the machine's network
    // has the machine's interfaces instead (SANDBOX-004).
    if (!s.network) {
        int sock = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (sock < 0) fail("can't bring up the sandbox's loopback");
        struct ifreq ifr;
        std::memset(&ifr, 0, sizeof(ifr));
        std::memcpy(ifr.ifr_name, "lo", 3);
        check(::ioctl(sock, SIOCGIFFLAGS, &ifr), "can't bring up the sandbox's loopback");
        ifr.ifr_flags = static_cast<short>(ifr.ifr_flags | IFF_UP | IFF_RUNNING);
        check(::ioctl(sock, SIOCSIFFLAGS, &ifr), "can't bring up the sandbox's loopback");
        ::close(sock);
    }

    check(::chdir(s.cwd.c_str()), "can't enter the working directory " + s.cwd);
}

// Writes text to a file with system calls only, as a forked child may.
bool writeFile(const char* path, const char* text) {
    int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::size_t n = std::strlen(text);
    bool ok = ::write(fd, text, n) == static_cast<ssize_t>(n);
    ::close(fd);
    return ok;
}

int init(const fs::path& specFile) {
    ReadSpec rs = readSpec(specFile);
    const Spec& s = rs.spec;
    // Setup errors go to a file in the scratch directory, opened before the
    // host's file system disappears.
    int errFd = ::open((fs::path(s.scratch) / "setup-error").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    // Where it says that the command passed its time limit (SANDBOX-003).
    int timeoutFd = ::open((fs::path(s.scratch) / "timed-out").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    auto report = [&](const std::string& msg) {
        if (errFd >= 0) {
            ssize_t r = ::write(errFd, msg.data(), msg.size());
            (void)r;
        }
    };
    try {
        setUp(s);
    } catch (const SetupError& e) {
        report(e.message);
        return setupFailed;
    }

    // Everything the command needs, prepared before fork: after it, the
    // child only makes system calls until it execs.
    std::vector<std::string> argStore = s.argv;
    argStore[0] = rs.prog;
    std::vector<char*> argv;
    for (auto& a : argStore) argv.push_back(a.data());
    argv.push_back(nullptr);
    std::vector<std::string> envStore;
    for (const auto& [k, v] : s.env) envStore.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& e : envStore) envp.push_back(e.data());
    envp.push_back(nullptr);
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    for (int c : s.cpus) CPU_SET(c, &cpus);
    std::string execFailed = std::format("can't run {}, which isn't in the sandbox or isn't a program: ", rs.prog);

    // SIGCHLD stays blocked here, so that waiting for it can time out; the
    // command gets an empty signal mask.
    sigset_t chld;
    ::sigemptyset(&chld);
    ::sigaddset(&chld, SIGCHLD);
    ::sigprocmask(SIG_BLOCK, &chld, nullptr);

    pid_t cmd = ::fork();
    if (cmd < 0) {
        report(std::string("can't start the command: ") + std::strerror(errno));
        return setupFailed;
    }
    if (cmd == 0) {
        // Default signal handling and nothing blocked, whatever this
        // process inherited.
        for (int sig = 1; sig < NSIG; ++sig) {
            if (sig != SIGKILL && sig != SIGSTOP) ::signal(sig, SIG_DFL);
        }
        sigset_t none;
        ::sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        // uid and gid 1000, which are the client's outside (SANDBOX-002).
        if (::unshare(CLONE_NEWUSER) != 0) ::_exit(setupFailed);
        if (!writeFile("/proc/self/setgroups", "deny") || !writeFile("/proc/self/uid_map", "1000 0 1") ||
            !writeFile("/proc/self/gid_map", "1000 0 1")) {
            ::_exit(setupFailed);
        }
        // Only the CPUs the job was given (ENGINE-005, SANDBOX-002).
        if (!s.cpus.empty() && ::sched_setaffinity(0, sizeof(cpus), &cpus) != 0) ::_exit(setupFailed);
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0 && devnull != 0) {
            ::dup2(devnull, 0);
            ::close(devnull);
        }
        // stdin, stdout and stderr, and nothing else, reach the command.
        ::syscall(SYS_close_range, 3U, ~0U, 0);
        ::execve(argv[0], argv.data(), envp.data());
        int e = errno;
        ssize_t r = ::write(2, execFailed.data(), execFailed.size());
        const char* text = std::strerror(e);
        r = ::write(2, text, std::strlen(text));
        r = ::write(2, "\n", 1);
        (void)r;
        ::_exit(127);
    }
    // PID 1 reaps every process until the command exits. Past its time
    // limit, every process of the job gets SIGTERM, and those still running
    // grace later SIGKILL (SANDBOX-003); kill(-1) from PID 1 reaches each
    // process of the namespace but itself.
    using clock = std::chrono::steady_clock;
    std::optional<clock::time_point> deadline;
    if (s.timeout) deadline = clock::now() + *s.timeout;
    enum { running, terminating, killing } phase = running;
    for (;;) {
        int status = 0;
        for (pid_t w; (w = ::waitpid(-1, &status, WNOHANG)) != 0;) {
            if (w < 0) {
                if (errno == EINTR) continue;
                return setupFailed;
            }
            if (w == cmd) return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
        if (deadline && clock::now() >= *deadline) {
            if (phase == running) {
                if (timeoutFd >= 0 && ::write(timeoutFd, "1", 1) != 1) {}
                ::kill(-1, SIGTERM);
                phase = terminating;
                deadline = clock::now() + s.grace;
            } else if (phase == terminating) {
                ::kill(-1, SIGKILL);
                phase = killing;
                deadline.reset();
            }
            continue;
        }
        if (!deadline) {
            ::sigwaitinfo(&chld, nullptr);
            continue;
        }
        auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(*deadline - clock::now());
        if (left.count() < 0) left = std::chrono::nanoseconds(0);
        timespec ts{static_cast<time_t>(left.count() / 1000000000), static_cast<long>(left.count() % 1000000000)};
        ::sigtimedwait(&chld, nullptr, &ts);
    }
}

std::optional<std::string> findOnPath(const std::string& prog, const std::vector<std::pair<std::string, std::string>>& env) {
    if (prog.find('/') != std::string::npos) return prog;
    for (const auto& [k, v] : env) {
        if (k != "PATH") continue;
        std::size_t start = 0;
        while (start <= v.size()) {
            std::size_t colon = v.find(':', start);
            if (colon == std::string::npos) colon = v.size();
            fs::path cand = fs::path(v.substr(start, colon - start)) / prog;
            std::error_code ec;
            if (colon > start && fs::is_regular_file(cand, ec)) return cand.string();
            start = colon + 1;
        }
    }
    return std::nullopt;
}

}  // namespace

std::vector<std::string> NetworkFiles() {
    std::vector<fs::path> out;
    std::set<fs::path> seen;
    auto add = [&](const fs::path& p) {
        if (seen.insert(p).second) out.push_back(p);
    };
    for (const char* f : {"/etc/resolv.conf", "/etc/hosts", "/etc/nsswitch.conf", "/etc/ssl/certs"}) {
        std::error_code ec;
        if (!fs::exists(f, ec)) continue;
        add(f);
        if (!fs::is_directory(f, ec)) continue;
        // The files the directory's symbolic links name, as the system's
        // CA bundle's certificates, wherever they are.
        const fs::path dir = fs::canonical(f, ec);
        if (ec) continue;
        for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            std::error_code e;
            if (!it->is_symlink(e)) continue;
            fs::path target = fs::canonical(it->path(), e);
            if (e) continue;
            auto rel = target.lexically_relative(dir);
            if (!rel.empty() && *rel.begin() != "..") continue;  // inside the directory, mounted with it
            add(target);
        }
    }
    return {out.begin(), out.end()};
}

std::optional<int> InitMain(int argc, char** argv) {
    if (argc < 3 || std::strcmp(argv[1], initArg) != 0) return std::nullopt;
    return init(argv[2]);
}

namespace {

// A file below the directory dir, written whole; errno says why not.
bool writeFileAt(int dir, const char* path, const char* text) {
    int fd = ::openat(dir, path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::size_t n = std::strlen(text);
    ssize_t w = ::write(fd, text, n);
    int e = errno;
    ::close(fd);
    if (w == static_cast<ssize_t>(n)) return true;
    errno = w < 0 ? e : EIO;
    return false;
}

template <typename T>
std::optional<T> readSysctl(const char* path) {
    std::ifstream f(path);
    T v{};
    if (f >> v) return v;
    return std::nullopt;
}

const char* describe(ProbeResult::Step s) {
    using S = ProbeResult::Step;
    switch (s) {
        case S::None: return "";
        case S::Fork: return "can't start the process that tries the sandbox";
        case S::UserNamespace: return "can't create a user namespace";
        case S::IdMaps: return "can't map the user to root in a new user namespace";
        case S::Namespaces: return "can't create mount, PID, UTS, IPC, cgroup and network namespaces in a new user namespace";
        case S::PrivateMounts: return "can't make the mounts private in a new mount namespace";
        case S::Tmpfs: return "can't mount a tmpfs in a new mount namespace";
        case S::NestedUserNamespace: return "can't create the command's nested user namespace";
        case S::NestedIdMaps: return "can't map the user in the command's nested user namespace";
    }
    return "";
}

}  // namespace

ProbeResult Probe() {
    using S = ProbeResult::Step;
    // Everything the child needs, prepared before fork: after it, the child
    // only makes system calls, as this process may have other threads.
    const std::string uidMap = std::format("0 {} 1", ::getuid());
    const std::string gidMap = std::format("0 {} 1", ::getgid());
    // Where the tmpfs goes: a directory every machine and sandbox has.
    struct stat st{};
    const char* tmpfsAt = ::stat("/tmp", &st) == 0 && S_ISDIR(st.st_mode) ? "/tmp" : "/dev";
    // /proc, opened before anything covers it.
    int proc = ::open("/proc", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (proc < 0) return {S::Fork, errno};
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        int e = errno;
        ::close(proc);
        return {S::Fork, e};
    }
    pid_t pid = ::fork();
    if (pid < 0) {
        int e = errno;
        ::close(proc);
        ::close(fds[0]);
        ::close(fds[1]);
        return {S::Fork, e};
    }
    if (pid == 0) {
        ::close(fds[0]);
        auto fail = [&](S step) {
            int msg[2] = {static_cast<int>(step), errno};
            ssize_t r = ::write(fds[1], msg, sizeof msg);
            (void)r;
            ::_exit(1);
        };
        // As Run's clone: this user as root in a new user namespace that
        // owns the other namespaces.
        if (::unshare(CLONE_NEWUSER) != 0) fail(S::UserNamespace);
        if (!writeFileAt(proc, "self/setgroups", "deny") || !writeFileAt(proc, "self/uid_map", uidMap.c_str()) ||
            !writeFileAt(proc, "self/gid_map", gidMap.c_str())) {
            fail(S::IdMaps);
        }
        if (::unshare(CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWCGROUP | CLONE_NEWNET) != 0) {
            fail(S::Namespaces);
        }
        // As setUp: a private mount tree, and a tmpfs; the namespace goes
        // away with this process. Not on /: a process whose root a mount
        // covers counts as chrooted, and may create no user namespace.
        if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) fail(S::PrivateMounts);
        if (::mount("tmpfs", tmpfsAt, "tmpfs", MS_NOSUID | MS_NODEV, nullptr) != 0) fail(S::Tmpfs);
        // As init's command: uid and gid 1000 in a nested user namespace.
        if (::unshare(CLONE_NEWUSER) != 0) fail(S::NestedUserNamespace);
        if (!writeFileAt(proc, "self/setgroups", "deny") || !writeFileAt(proc, "self/uid_map", "1000 0 1") ||
            !writeFileAt(proc, "self/gid_map", "1000 0 1")) {
            fail(S::NestedIdMaps);
        }
        ::_exit(0);
    }
    ::close(proc);
    ::close(fds[1]);
    int msg[2] = {0, 0};
    ssize_t got = 0;
    while (got < static_cast<ssize_t>(sizeof msg)) {
        ssize_t r = ::read(fds[0], reinterpret_cast<char*>(msg) + got, sizeof msg - static_cast<std::size_t>(got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += r;
    }
    ::close(fds[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (got == static_cast<ssize_t>(sizeof msg)) return {static_cast<S>(msg[0]), msg[1]};
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return {};
    return {S::Fork, ECHILD};  // it ended without saying which step failed
}

HostFacts ReadHostFacts() {
    HostFacts h;
    h.apparmor_restrict_unprivileged_userns = readSysctl<int>("/proc/sys/kernel/apparmor_restrict_unprivileged_userns");
    h.unprivileged_userns_clone = readSysctl<int>("/proc/sys/kernel/unprivileged_userns_clone");
    h.max_user_namespaces = readSysctl<long>("/proc/sys/user/max_user_namespaces");
    std::error_code ec;
    h.exe = fs::read_symlink("/proc/self/exe", ec);
    return h;
}

std::optional<std::string> Diagnose(const ProbeResult& probe, const HostFacts& host) {
    if (probe.failed == ProbeResult::Step::None) return std::nullopt;
    std::string what = describe(probe.failed);
    if (probe.error != 0) what += std::format(": {}", std::strerror(probe.error));
    if (host.max_user_namespaces && *host.max_user_namespaces == 0) {
        return std::format("user namespaces are disabled ({}); set user.max_user_namespaces to a positive value", what);
    }
    if (host.unprivileged_userns_clone && *host.unprivileged_userns_clone == 0) {
        return std::format("unprivileged user namespaces are disabled ({}); set kernel.unprivileged_userns_clone=1", what);
    }
    if (host.apparmor_restrict_unprivileged_userns && *host.apparmor_restrict_unprivileged_userns != 0) {
        const std::string exe = host.exe.empty() ? std::string("the jolt executable") : host.exe;
        return std::format(
            "unprivileged user namespaces are restricted by AppArmor and no AppArmor profile allows them for {0} ({1}); "
            "install Jolt's AppArmor profile, packaging/apparmor/jolt in Jolt's sources, with the path in it changed to {0}: "
            "sudo install -m 644 jolt /etc/apparmor.d/jolt && sudo apparmor_parser -r /etc/apparmor.d/jolt; "
            "or set kernel.apparmor_restrict_unprivileged_userns=0",
            exe, what);
    }
    return std::format("user namespaces can't be used for the sandbox: {}", what);
}

std::optional<std::string> Unavailable() {
    // Once per process: the machine's answer doesn't change while it runs.
    static const std::optional<std::string> why = Diagnose(Probe(), ReadHostFacts());
    return why;
}

void Cancel::Stop() {
    std::function<void()> kill;
    {
        std::lock_guard lock(mu_);
        stopped_ = true;
        kill = kill_;
    }
    if (kill) kill();
}

bool Cancel::Stopped() const {
    std::lock_guard lock(mu_);
    return stopped_;
}

void Cancel::Attach(std::function<void()> kill) {
    bool now = false;
    {
        std::lock_guard lock(mu_);
        kill_ = kill;
        now = stopped_;
    }
    if (now) kill();
}

void Cancel::Detach() {
    std::lock_guard lock(mu_);
    kill_ = nullptr;
}

Result Run(const Spec& spec) {
    using namespace gopp;
    Result res;
    if (auto why = Unavailable()) {
        res.error = *why;
        return res;
    }
    if (spec.argv.empty()) {
        res.error = "no command";
        return res;
    }
    auto prog = findOnPath(spec.argv[0], spec.env);
    if (!prog) {
        res.error = std::format("{}: not found on the job's PATH", spec.argv[0]);
        return res;
    }
    std::error_code ec;
    fs::create_directories(spec.scratch, ec);
    fs::path specFile = fs::path(spec.scratch) / "spec";
    writeSpec(specFile, spec, *prog);
    fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (ec) {
        res.error = std::format("can't find the jolt executable to start the sandbox: {}", ec.message());
        return res;
    }

    auto cmd = make_ptr<os::exec::Cmd>();
    cmd->Path = string(self.string());
    cmd->Args = {string(self.string()), string(initArg), string(specFile.string())};
    cmd->Env = {string("JOLT_SANDBOX_INIT=1")};  // not the client's environment
    syscall::SysProcAttr attr;
    attr.Cloneflags = syscall::CLONE_NEWUSER_ | syscall::CLONE_NEWNS_ | syscall::CLONE_NEWPID_ | syscall::CLONE_NEWUTS_ |
                      syscall::CLONE_NEWIPC_ | syscall::CLONE_NEWCGROUP_;
    // A network namespace of its own, with only a loopback, unless it has
    // the machine's network (SANDBOX-001, SANDBOX-004).
    if (!spec.network) attr.Cloneflags |= syscall::CLONE_NEWNET_;
    // The init is root in its namespace, so that it keeps the capabilities
    // it sets up the sandbox with across execve; the command runs as 1000
    // in a nested namespace (see init).
    attr.UidMappings = {syscall::SysProcIDMap{0, static_cast<int>(::getuid()), 1}};
    attr.GidMappings = {syscall::SysProcIDMap{0, static_cast<int>(::getgid()), 1}};
    attr.Pdeathsig = syscall::Signal(SIGKILL);  // the sandbox dies with its client
    cmd->SysProcAttr = attr;

    // CombinedOutput, with the process killed if the job is cancelled: the
    // sandbox's PID 1 takes every process of its namespace with it.
    auto buf = make_ptr<bytes::Buffer>();
    cmd->Stdout = buf;
    cmd->Stderr = buf;
    error err = cmd->Start();
    if (!err) {
        if (spec.cancel) {
            ptr<os::Process> proc = cmd->Process;
            spec.cancel->Attach([proc] { proc->Kill(); });
        }
        err = cmd->Wait();
        if (spec.cancel) spec.cancel->Detach();
    }
    res.output = std::string(asStringView(buf->Bytes()));
    if (spec.cancel && spec.cancel->Stopped()) {
        res.cancelled = true;
        res.error = "stopped: the job was cancelled";
        return res;
    }
    if (!cmd->ProcessState) {
        res.error = std::format("can't start the sandbox: {}", err ? err.Error().str() : std::string("unknown error"));
        return res;
    }
    res.exit_code = cmd->ProcessState->ExitCode();
    if (res.exit_code < 0) res.exit_code = 128 + static_cast<int>(cmd->ProcessState->Sys().Signal());
    if (res.exit_code == setupFailed) {
        std::ifstream f(fs::path(spec.scratch) / "setup-error");
        std::stringstream ss;
        ss << f.rdbuf();
        if (!ss.str().empty()) res.error = "the sandbox couldn't be set up: " + ss.str();
    }
    // Stopped for its time limit (SANDBOX-003).
    {
        std::ifstream f(fs::path(spec.scratch) / "timed-out");
        res.timed_out = f.get() == '1';
    }
    // A command that couldn't be executed says so on its output.
    if (res.exit_code == 127 && res.output.starts_with("can't run ")) res.error = res.output.substr(0, res.output.find('\n'));
    return res;
}

}  // namespace jolt::sandbox
