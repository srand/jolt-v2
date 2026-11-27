// The Linux sandbox (ADR-0008). The child made by clone() is a copy of one
// thread of a multithreaded process, so until it execs it may only make
// system calls: no memory allocation, no locks. Everything it needs is
// prepared beforehand as a list of operations on C strings.
#include "sandbox/sandbox.hpp"

#include <gopp/runtime.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <memory>
#include <set>

#include <fcntl.h>
#include <linux/sched.h>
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

struct Op {
    enum Kind { mkdir_, touch, mount_, symlink_, write_file, pivot, remount_root_ro, lo_up, chdir_ } kind;
    const char* a = nullptr;
    const char* b = nullptr;
    const char* c = nullptr;
    unsigned long flags = 0;
    const char* what = "";  // for the error message
};

struct Plan {
    std::vector<std::unique_ptr<std::string>> strings;  // owns every string the operations point to
    std::vector<Op> ops;
    std::vector<char*> argv;
    std::vector<char*> envp;
    std::string uid_map, gid_map;
    const char* exec_what = "can't run the command";
    bool pin = false;
    cpu_set_t cpus;
    int out_fd = -1;  // the write end of the output pipe
    int err_fd = -1;  // the write end of the error pipe

    const char* str(std::string s) {
        strings.push_back(std::make_unique<std::string>(std::move(s)));
        return strings.back()->c_str();
    }
};

// Writes a message and errno to fd, with system calls only.
void report(int fd, const char* what, int err) {
    char buf[32];
    int n = 0;
    unsigned v = static_cast<unsigned>(err);
    char digits[16];
    int d = 0;
    do {
        digits[d++] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v && d < 15);
    buf[n++] = ':';
    buf[n++] = ' ';
    while (d) buf[n++] = digits[--d];
    ssize_t r = ::write(fd, what, std::strlen(what));
    r = ::write(fd, buf, static_cast<std::size_t>(n));
    (void)r;
}

bool writeAll(const char* path, const char* data) {
    int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::size_t len = std::strlen(data);
    bool ok = ::write(fd, data, len) == static_cast<ssize_t>(len);
    ::close(fd);
    return ok;
}

int runOps(Plan* p) {
    for (const Op& op : p->ops) {
        int r = 0;
        switch (op.kind) {
        case Op::mkdir_: r = ::mkdir(op.a, 0755); if (r != 0 && errno == EEXIST) r = 0; break;
        case Op::touch: {
            // Read-only, so that a mount point that already exists in a
            // read-only mount above it can be used as it is.
            int fd = ::open(op.a, O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
            r = fd < 0 ? -1 : ::close(fd);
            break;
        }
        case Op::mount_: r = ::mount(op.a, op.b, op.c, op.flags, nullptr); break;
        case Op::symlink_: r = ::symlink(op.a, op.b); break;
        case Op::write_file: {
            int fd = ::open(op.a, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd < 0) { r = -1; break; }
            std::size_t len = std::strlen(op.b);
            r = ::write(fd, op.b, len) == static_cast<ssize_t>(len) ? 0 : -1;
            ::close(fd);
            break;
        }
        case Op::pivot:
            r = ::chdir(op.a);
            if (r == 0) r = static_cast<int>(::syscall(SYS_pivot_root, ".", "."));
            if (r == 0) r = ::umount2(".", MNT_DETACH);
            if (r == 0) r = ::chdir("/");
            break;
        case Op::remount_root_ro: r = ::mount(nullptr, "/", nullptr, MS_REMOUNT | MS_BIND | MS_RDONLY | op.flags, nullptr); break;
        case Op::lo_up: {
            int s = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (s < 0) { r = -1; break; }
            struct ifreq ifr;
            std::memset(&ifr, 0, sizeof(ifr));
            std::memcpy(ifr.ifr_name, "lo", 3);
            r = ::ioctl(s, SIOCGIFFLAGS, &ifr);
            if (r == 0) {
                ifr.ifr_flags = static_cast<short>(ifr.ifr_flags | IFF_UP | IFF_RUNNING);
                r = ::ioctl(s, SIOCSIFFLAGS, &ifr);
            }
            ::close(s);
            break;
        }
        case Op::chdir_: r = ::chdir(op.a); break;
        }
        if (r != 0) {
            report(p->err_fd, op.what, errno);
            return -1;
        }
    }
    return 0;
}

// The child of clone(): PID 1 of the new PID namespace.
int sandboxInit(void* arg) {
    Plan* p = static_cast<Plan*>(arg);
    // Our own ID mappings: uid and gid 1000 in the sandbox are ours outside.
    if (!writeAll("/proc/self/setgroups", "deny") || !writeAll("/proc/self/uid_map", p->uid_map.c_str()) ||
        !writeAll("/proc/self/gid_map", p->gid_map.c_str())) {
        report(p->err_fd, "can't map the sandbox's user and group IDs", errno);
        return 127;
    }
    if (runOps(p) != 0) return 127;

    pid_t cmd = ::fork();
    if (cmd < 0) {
        report(p->err_fd, "can't start the command", errno);
        return 127;
    }
    if (cmd == 0) {
        // The command starts with default signal handling and nothing
        // blocked, whatever this process inherited from the client.
        for (int sig = 1; sig < NSIG; ++sig) {
            if (sig != SIGKILL && sig != SIGSTOP) ::signal(sig, SIG_DFL);
        }
        sigset_t none;
        ::sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        // Only the CPUs the job was given (ENGINE-005, SANDBOX-002).
        if (p->pin && ::sched_setaffinity(0, sizeof(p->cpus), &p->cpus) != 0) {
            report(p->err_fd, "can't pin the command to its CPUs", errno);
            ::_exit(127);
        }
        int devnull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) ::dup2(devnull, 0);
        ::dup2(p->out_fd, 1);
        ::dup2(p->out_fd, 2);
        ::execve(p->argv[0], p->argv.data(), p->envp.data());
        report(p->err_fd, p->exec_what, errno);
        ::_exit(127);
    }
    ::close(p->out_fd);
    ::close(p->err_fd);
    // PID 1 reaps every process; when it exits, the kernel kills what is left
    // in the namespace (SANDBOX-001).
    int code = 0;
    for (;;) {
        int status = 0;
        pid_t w = ::waitpid(-1, &status, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (w == cmd) {
            code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            break;
        }
    }
    return code;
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

class Planner {
public:
    Planner(Plan& p, fs::path root) : p_(p), root_(std::move(root)) {}

    void dirs(const fs::path& inside) {
        fs::path cur;
        for (const auto& part : inside.relative_path()) {
            cur /= part;
            if (made_.insert(cur.string()).second) {
                add(Op{Op::mkdir_, p_.str((root_ / cur).string()), nullptr, nullptr, 0,
                       p_.str(std::format("can't create the directory /{} in the sandbox", cur.string()))});
            }
        }
    }

    // Mounts host path at the same path in the sandbox.
    void bind(const fs::path& path, bool writable) {
        std::error_code ec;
        bool dir = fs::is_directory(path, ec);
        fs::path target = root_ / path.relative_path();
        if (dir) {
            dirs(path);
        } else {
            dirs(path.parent_path());
            add(Op{Op::touch, p_.str(target.string()), nullptr, nullptr, 0,
                   p_.str(std::format("can't create the mount point {} in the sandbox", path.string()))});
        }
        const char* t = p_.str(target.string());
        add(Op{Op::mount_, p_.str(path.string()), t, nullptr, MS_BIND, p_.str(std::format("can't mount {} into the sandbox", path.string()))});
        unsigned long locked = lockedFlags(path);
        add(Op{Op::mount_, nullptr, t, nullptr, MS_REMOUNT | MS_BIND | locked | (writable ? 0UL : static_cast<unsigned long>(MS_RDONLY)) | MS_NOSUID,
               "can't make a sandbox mount read-only"});
    }

    void add(Op op) { p_.ops.push_back(op); }
    const fs::path& root() const { return root_; }

private:
    Plan& p_;
    fs::path root_;
    std::set<std::string> made_;
};

}  // namespace

std::optional<std::string> Unavailable() {
    std::ifstream f("/proc/sys/kernel/apparmor_restrict_unprivileged_userns");
    int restricted = 0;
    if (f >> restricted && restricted != 0) {
        return std::string("unprivileged user namespaces are restricted by AppArmor; install Jolt's AppArmor profile, or set "
                           "kernel.apparmor_restrict_unprivileged_userns=0");
    }
    std::ifstream m("/proc/sys/user/max_user_namespaces");
    long max = 1;
    if (m >> max && max == 0) return std::string("user namespaces are disabled; set user.max_user_namespaces to a positive value");
    return std::nullopt;
}

Result Run(const Spec& spec) {
    Result res;
    if (auto why = Unavailable()) {
        res.error = *why;
        return res;
    }
    if (spec.argv.empty()) {
        res.error = "no command";
        return res;
    }
    Plan p;
    std::error_code ec;
    fs::path root = spec.scratch / "root";
    fs::create_directories(root, ec);
    fs::create_directories(spec.scratch / "etc", ec);
    if (ec) {
        res.error = std::format("{}: {}", spec.scratch.string(), ec.message());
        return res;
    }
    // Generated files the sandbox shows: only localhost in /etc/hosts.
    std::ofstream(spec.scratch / "etc/hosts") << "127.0.0.1 localhost\n::1 localhost\n";

    uid_t uid = ::getuid();
    gid_t gid = ::getgid();
    p.uid_map = std::format("1000 {} 1\n", uid);
    p.gid_map = std::format("1000 {} 1\n", gid);

    Planner pl(p, root);
    // A private mount tree, so nothing propagates to the host.
    pl.add(Op{Op::mount_, nullptr, p.str("/"), nullptr, MS_REC | MS_PRIVATE, "can't make the mounts private"});
    pl.add(Op{Op::mount_, p.str("tmpfs"), p.str(root.string()), p.str("tmpfs"), MS_NOSUID | MS_NODEV, "can't mount the sandbox's root"});
    // /tmp and /var/tmp are the private temp directory. They come first, so
    // that allowed paths below /tmp on the host are mounted on top of them.
    for (const char* t : {"/tmp", "/var/tmp"}) {
        pl.dirs(t);
        const char* target = p.str((root / fs::path(t).relative_path()).string());
        pl.add(Op{Op::mount_, p.str(spec.tmp.string()), target, nullptr, MS_BIND, "can't mount the temp directory"});
    }
    // Then every allowed path, parents before the paths below them.
    std::vector<Mount> all = spec.mounts;
    all.push_back(Mount{spec.tmp, true});
    all.push_back(Mount{spec.home, true});
    std::stable_sort(all.begin(), all.end(), [](const Mount& a, const Mount& b) {
        return std::distance(a.path.begin(), a.path.end()) < std::distance(b.path.begin(), b.path.end());
    });
    for (const auto& m : all) pl.bind(m.path, m.writable);
    // /proc of the new PID namespace, and a minimal /dev.
    pl.dirs("/proc");
    pl.add(Op{Op::mount_, p.str("proc"), p.str((root / "proc").string()), p.str("proc"), MS_NOSUID | MS_NODEV | MS_NOEXEC, "can't mount /proc"});
    pl.dirs("/dev");
    pl.add(Op{Op::mount_, p.str("tmpfs"), p.str((root / "dev").string()), p.str("tmpfs"), MS_NOSUID | MS_NOEXEC, "can't mount /dev"});
    for (const char* dev : {"/dev/null", "/dev/zero", "/dev/random", "/dev/urandom"}) {
        const char* target = p.str((root / fs::path(dev).relative_path()).string());
        pl.add(Op{Op::touch, target, nullptr, nullptr, 0, "can't create a device in the sandbox"});
        pl.add(Op{Op::mount_, p.str(dev), target, nullptr, MS_BIND, "can't mount a device into the sandbox"});
    }
    for (auto [link, to] : {std::pair{"/dev/fd", "/proc/self/fd"}, std::pair{"/dev/stdin", "/proc/self/fd/0"},
                            std::pair{"/dev/stdout", "/proc/self/fd/1"}, std::pair{"/dev/stderr", "/proc/self/fd/2"}}) {
        pl.add(Op{Op::symlink_, p.str(to), p.str((root / fs::path(link).relative_path()).string()), nullptr, 0, "can't create a link in /dev"});
    }
    pl.dirs("/dev/shm");
    pl.add(Op{Op::mount_, p.str("tmpfs"), p.str((root / "dev/shm").string()), p.str("tmpfs"), MS_NOSUID | MS_NODEV, "can't mount /dev/shm"});
    // /etc/hosts.
    pl.dirs("/etc");
    {
        const char* target = p.str((root / "etc/hosts").string());
        pl.add(Op{Op::touch, target, nullptr, nullptr, 0, "can't create /etc/hosts"});
        pl.add(Op{Op::mount_, p.str((spec.scratch / "etc/hosts").string()), target, nullptr, MS_BIND, "can't mount /etc/hosts"});
    }
    pl.add(Op{Op::pivot, p.str(root.string()), nullptr, nullptr, 0, "can't switch to the sandbox's root"});
    pl.add(Op{Op::remount_root_ro, nullptr, nullptr, nullptr, MS_NOSUID | MS_NODEV, "can't make the sandbox's root read-only"});
    pl.add(Op{Op::lo_up, nullptr, nullptr, nullptr, 0, "can't bring up the sandbox's loopback"});
    pl.add(Op{Op::chdir_, p.str(spec.cwd.string()), nullptr, nullptr, 0, "can't enter the working directory"});

    auto prog = findOnPath(spec.argv[0], spec.env);
    if (!prog) {
        res.error = std::format("{}: not found on the job's PATH", spec.argv[0]);
        return res;
    }
    p.argv.push_back(const_cast<char*>(p.str(*prog)));
    p.exec_what = p.str(std::format("can't run {}, which isn't in the sandbox or isn't a program", *prog));
    for (std::size_t k = 1; k < spec.argv.size(); ++k) p.argv.push_back(const_cast<char*>(p.str(spec.argv[k])));
    p.argv.push_back(nullptr);
    for (const auto& [k, v] : spec.env) p.envp.push_back(const_cast<char*>(p.str(k + "=" + v)));
    p.envp.push_back(nullptr);

    if (!spec.cpus.empty()) {
        p.pin = true;
        CPU_ZERO(&p.cpus);
        for (int c : spec.cpus) CPU_SET(c, &p.cpus);
    }

    int out[2], err[2];
    if (::pipe2(out, O_CLOEXEC) != 0 || ::pipe2(err, O_CLOEXEC) != 0) {
        res.error = std::format("can't create pipes: {}", std::strerror(errno));
        return res;
    }
    p.out_fd = out[1];
    p.err_fd = err[1];

    constexpr std::size_t stackSize = 1 << 20;
    std::unique_ptr<char[]> stack(new char[stackSize]);
    int flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWUTS | CLONE_NEWIPC | SIGCHLD;
    pid_t pid = ::clone(sandboxInit, stack.get() + stackSize, flags, &p);
    ::close(out[1]);
    ::close(err[1]);
    if (pid < 0) {
        ::close(out[0]);
        ::close(err[0]);
        res.error = std::format("can't create the sandbox: {}", std::strerror(errno));
        return res;
    }
    // Reading and waiting block this thread only, not the other fibers.
    gopp::runtime::blocking([&] {
        char buf[65536];
        for (;;) {
            ssize_t n = ::read(out[0], buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            res.output.append(buf, static_cast<std::size_t>(n));
        }
        std::string setup;
        for (;;) {
            ssize_t n = ::read(err[0], buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            setup.append(buf, static_cast<std::size_t>(n));
        }
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (!setup.empty()) {
            // "<what>: <errno>" from the child, with the number as text.
            if (auto colon = setup.rfind(": "); colon != std::string::npos) {
                int err = std::atoi(setup.c_str() + colon + 2);
                if (err > 0) setup = setup.substr(0, colon + 2) + std::strerror(err);
            }
            res.error = setup.starts_with("can't run ") ? setup : "the sandbox couldn't be set up: " + setup;
        }
        return 0;
    });
    ::close(out[0]);
    ::close(err[0]);
    return res;
}

}  // namespace jolt::sandbox
