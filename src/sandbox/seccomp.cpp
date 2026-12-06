// The detection of a job's sandbox violations on Linux (ADR-0008,
// "Detecting violations" and "Network"), on go++ only (ADR-0021).
#include "sandbox/seccomp.hpp"

#include <gopp/errors.hpp>
#include <gopp/net/netip.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <sys/syscall.h>  // the SYS_ numbers of this architecture

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <format>
#include <optional>

namespace jolt::sandbox::seccomp {

using namespace gopp;
namespace unix = gopp::unix;

namespace {

#if defined(__x86_64__)
constexpr uint32 nativeArch = unix::AUDIT_ARCH_X86_64_;
#elif defined(__aarch64__)
constexpr uint32 nativeArch = unix::AUDIT_ARCH_AARCH64_;
#else
#error "the sandbox's seccomp filter knows x86-64 and AArch64"
#endif

// How a call uses a path.
enum class Kind {
    read,     // reads it, or its status
    list,     // opens a directory to list it
    execute,  // runs it
    write,    // changes it
    create,   // creates it: no violation if it is already there
    open,     // open(2)'s flags say which (see openKind)
};

// The path calls the filter sends to the supervisor, and the network
// calls.
std::vector<long> pathCalls() {
    return {
#ifdef SYS_open
        SYS_open,
#endif
#ifdef SYS_creat
        SYS_creat,
#endif
        SYS_openat,
#ifdef SYS_openat2
        SYS_openat2,
#endif
#ifdef SYS_stat
        SYS_stat,
#endif
#ifdef SYS_lstat
        SYS_lstat,
#endif
#ifdef SYS_newfstatat
        SYS_newfstatat,
#endif
#ifdef SYS_fstatat64
        SYS_fstatat64,
#endif
        SYS_statx,
#ifdef SYS_access
        SYS_access,
#endif
        SYS_faccessat,
#ifdef SYS_faccessat2
        SYS_faccessat2,
#endif
        SYS_execve,
        SYS_execveat,
#ifdef SYS_readlink
        SYS_readlink,
#endif
        SYS_readlinkat,
        SYS_getxattr,
        SYS_lgetxattr,
        SYS_listxattr,
        SYS_llistxattr,
        SYS_setxattr,
        SYS_lsetxattr,
        SYS_removexattr,
        SYS_lremovexattr,
#ifdef SYS_link
        SYS_link,
#endif
        SYS_linkat,
#ifdef SYS_symlink
        SYS_symlink,
#endif
        SYS_symlinkat,
#ifdef SYS_rename
        SYS_rename,
#endif
#ifdef SYS_renameat
        SYS_renameat,
#endif
        SYS_renameat2,
#ifdef SYS_unlink
        SYS_unlink,
#endif
        SYS_unlinkat,
#ifdef SYS_rmdir
        SYS_rmdir,
#endif
#ifdef SYS_mkdir
        SYS_mkdir,
#endif
        SYS_mkdirat,
#ifdef SYS_mknod
        SYS_mknod,
#endif
        SYS_mknodat,
        SYS_truncate,
#ifdef SYS_chmod
        SYS_chmod,
#endif
        SYS_fchmodat,
#ifdef SYS_fchmodat2
        SYS_fchmodat2,
#endif
#ifdef SYS_chown
        SYS_chown,
#endif
#ifdef SYS_lchown
        SYS_lchown,
#endif
        SYS_fchownat,
#ifdef SYS_utime
        SYS_utime,
#endif
#ifdef SYS_utimes
        SYS_utimes,
#endif
#ifdef SYS_futimesat
        SYS_futimesat,
#endif
        SYS_utimensat,
        SYS_chdir,
        SYS_chroot,
        SYS_statfs,
        SYS_name_to_handle_at,
    };
}

std::vector<long> networkCalls() { return {SYS_connect, SYS_sendto, SYS_sendmsg, SYS_sendmmsg}; }

constexpr int atFdcwd = -100;
constexpr uint64 oAccmode = 3, oCreat = 0100, oExcl = 0200, oTrunc = 01000, oDirectory = 0200000, oNofollow = 0400000,
                 oPath = 010000000;
constexpr uint64 atSymlinkNofollow = 0x100, atSymlinkFollow = 0x400;

// Reads the NUL-terminated string at addr of the process pid, up to 4096
// bytes; nothing if it can't, or there is none.
std::optional<std::string> readString(int pid, uint64 addr) {
    if (addr == 0) return std::nullopt;
    std::string out;
    std::array<byte, 4096> buf;
    while (out.size() < 4096) {
        // To the end of the page at most: a read stops at the first
        // remote buffer that isn't wholly mapped.
        std::size_t chunk = 4096 - (addr % 4096);
        unix::Iovec local[] = {{.Base = buf.data(), .Len = chunk}};
        unix::RemoteIovec remote[] = {{.Base = static_cast<uintptr>(addr), .Len = static_cast<int>(chunk)}};
        auto [n, err] = unix::ProcessVMReadv(pid, local, remote, 0);
        if (err || n <= 0) return std::nullopt;
        const auto* p = buf.data();
        if (const void* nul = std::memchr(p, 0, static_cast<std::size_t>(n))) {
            out.append(reinterpret_cast<const char*>(p), static_cast<std::size_t>(static_cast<const byte*>(nul) - p));
            return out;
        }
        out.append(reinterpret_cast<const char*>(p), static_cast<std::size_t>(n));
        addr += static_cast<uint64>(n);
    }
    return std::nullopt;
}

// Reads len bytes at addr of the process pid; fewer if they aren't all mapped.
std::string readBytes(int pid, uint64 addr, std::size_t len) {
    std::string out(len, '\0');
    if (addr == 0 || len == 0) return {};
    unix::Iovec local[] = {{.Base = reinterpret_cast<byte*>(out.data()), .Len = len}};
    unix::RemoteIovec remote[] = {{.Base = static_cast<uintptr>(addr), .Len = static_cast<int>(len)}};
    auto [n, err] = unix::ProcessVMReadv(pid, local, remote, 0);
    if (err || n <= 0) return {};
    out.resize(static_cast<std::size_t>(n));
    return out;
}

bool under(const std::string& path, const std::string& dir) {
    if (dir == "/") return true;
    return path == dir || (path.starts_with(dir) && path.size() > dir.size() && path[dir.size()] == '/');
}

// Whether err says that the path isn't there.
bool missing(const error& err) {
    if (!err) return false;
    const auto* e = errors::As<syscall::Errno>(err);
    return e && (e->Code == ENOENT || e->Code == ENOTDIR);
}

// Whether path exists in the job's sandbox, which is this process's root.
bool inSandbox(const std::string& path, bool follow) {
    return !missing(syscall::Faccessat(atFdcwd, path, 0, follow ? 0 : static_cast<int>(atSymlinkNofollow)));
}

std::string escape(std::string_view s) {
    std::string o;
    for (char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '\n') o += "\\n";
        else if (c == '\t') o += "\\t";
        else o += c;
    }
    return o;
}

std::string unescape(std::string_view s) {
    std::string o;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 == s.size()) {
            o += s[i];
            continue;
        }
        char c = s[++i];
        o += c == 'n' ? '\n' : c == 't' ? '\t' : c;
    }
    return o;
}

uint16 be16(const std::string& b, std::size_t at) {
    return static_cast<uint16>((static_cast<byte>(b[at]) << 8) | static_cast<byte>(b[at + 1]));
}

// The calls that list a directory's entries, by its descriptor.
std::vector<long> listCalls() {
    return {
#ifdef SYS_getdents
        SYS_getdents,
#endif
        SYS_getdents64,
    };
}

// A filter that sends the calls of notify to the listener (see Program).
std::vector<unix::SockFilter> filterOf(const std::vector<long>& notify) {
    using unix::SockFilter;
    const std::vector<long> refuse = {SYS_io_uring_setup, SYS_open_by_handle_at};
    // The instructions, with the jumps to the three returns at the end
    // filled in once their places are known.
    enum Target : uint8 { none, toNotify, toRefuse };
    struct Insn {
        SockFilter f;
        Target onTrue = none, onFalse = none;
    };
    std::vector<Insn> p;
    auto ld = [&](uint32 off) { p.push_back({SockFilter{unix::BPF_LD_ | unix::BPF_W_ | unix::BPF_ABS_, 0, 0, off}}); };
    ld(static_cast<uint32>(offsetof(unix::SeccompData, Arch)));
    // Another architecture's calls (i386's int 0x80 on x86-64) have other
    // numbers: refused.
    p.push_back({SockFilter{unix::BPF_JMP_ | unix::BPF_JEQ_ | unix::BPF_K_, 0, 0, nativeArch}, none, toRefuse});
    ld(static_cast<uint32>(offsetof(unix::SeccompData, Nr)));
#if defined(__x86_64__)
    // The x32 ABI's numbers have bit 30 set: refused too.
    p.push_back({SockFilter{unix::BPF_JMP_ | unix::BPF_JGE_ | unix::BPF_K_, 0, 0, 0x40000000}, toRefuse, none});
#endif
    for (long nr : notify) p.push_back({SockFilter{unix::BPF_JMP_ | unix::BPF_JEQ_ | unix::BPF_K_, 0, 0, static_cast<uint32>(nr)}, toNotify, none});
    for (long nr : refuse) p.push_back({SockFilter{unix::BPF_JMP_ | unix::BPF_JEQ_ | unix::BPF_K_, 0, 0, static_cast<uint32>(nr)}, toRefuse, none});
    p.push_back({SockFilter{unix::BPF_RET_ | unix::BPF_K_, 0, 0, unix::SECCOMP_RET_ALLOW_}});
    const std::size_t notifyAt = p.size();
    p.push_back({SockFilter{unix::BPF_RET_ | unix::BPF_K_, 0, 0, unix::SECCOMP_RET_USER_NOTIF_}});
    const std::size_t refuseAt = p.size();
    p.push_back({SockFilter{unix::BPF_RET_ | unix::BPF_K_, 0, 0, unix::SECCOMP_RET_ERRNO_ | static_cast<uint32>(ENOSYS)}});
    std::vector<SockFilter> out;
    for (std::size_t i = 0; i < p.size(); ++i) {
        SockFilter f = p[i].f;
        auto offset = [&](Target t) -> uint8 {
            if (t == none) return 0;
            return static_cast<uint8>((t == toNotify ? notifyAt : refuseAt) - i - 1);
        };
        f.Jt = offset(p[i].onTrue);
        f.Jf = offset(p[i].onFalse);
        out.push_back(f);
    }
    return out;
}

}  // namespace

std::vector<unix::SockFilter> Program(bool network, bool detect) {
    std::vector<long> notify;
    if (detect) notify = pathCalls();
    if (detect && !network) {
        auto n = networkCalls();
        notify.insert(notify.end(), n.begin(), n.end());
    }
    return filterOf(notify);
}

std::vector<unix::SockFilter> RecordProgram() {
    std::vector<long> notify = pathCalls();
    auto l = listCalls();
    notify.insert(notify.end(), l.begin(), l.end());
    return filterOf(notify);
}

std::string Encode(const Violation& v) { return escape(v.access) + "\t" + escape(v.target) + "\n"; }

std::vector<Violation> Decode(std::string_view report) {
    std::vector<Violation> out;
    while (!report.empty()) {
        std::size_t nl = report.find('\n');
        std::string_view line = report.substr(0, nl);
        report.remove_prefix(nl == std::string_view::npos ? report.size() : nl + 1);
        std::size_t tab = line.find('\t');
        if (tab == std::string_view::npos) continue;
        out.push_back({unescape(line.substr(0, tab)), unescape(line.substr(tab + 1))});
    }
    return out;
}

std::vector<std::string> WritablePaths(const Spec& s) {
    std::vector<std::string> out = {"/tmp",       "/var/tmp",   "/dev/shm",    "/proc",       "/dev/null",  "/dev/zero",
                                    "/dev/random", "/dev/urandom", "/dev/fd", "/dev/stdin", "/dev/stdout", "/dev/stderr"};
    auto add = [&](const std::string& p) {
        if (p.empty()) return;
        std::string c = filepath::Clean(p).str();
        out.push_back(c);
        // The file it resolves to, which the sandbox shows at its own path.
        auto [real, err] = filepath::EvalSymlinks(c);
        if (!err && real.str() != c) out.push_back(real.str());
    };
    if (s.tmp_at.empty()) add(s.tmp);
    else out.push_back(filepath::Clean(s.tmp_at).str());
    if (s.home_at.empty()) add(s.home);
    else out.push_back(filepath::Clean(s.home_at).str());
    for (const auto& m : s.mounts) {
        if (!m.writable) continue;
        if (m.at.empty()) add(m.path);
        else out.push_back(filepath::Clean(m.at).str());
    }
    return out;
}

std::vector<std::string> WatchedPaths(const Spec& s) {
    std::vector<std::string> out;
    for (const auto& w : s.watched) {
        if (w.empty() || !filepath::IsAbs(w)) continue;
        std::string c = filepath::Clean(w).str();
        out.push_back(c);
        auto [real, err] = filepath::EvalSymlinks(c);
        if (!err && real.str() != c) out.push_back(real.str());
    }
    return out;
}

// ---- the supervisor

struct Supervisor::Use {
    int dirfd = atFdcwd;
    uint64 path = 0;
    Kind kind = Kind::read;
    bool follow = true;
    uint64 flags = 0;  // open(2)'s
};

Supervisor::Supervisor(int listener, int hostRoot, std::vector<std::string> writable, std::vector<std::string> watched,
                       std::function<void(const Violation&)> record)
    : listener_(listener), hostRoot_(hostRoot), writable_(std::move(writable)), watched_(std::move(watched)), record_(std::move(record)) {}

bool Supervisor::watched(const std::string& path) const {
    return std::any_of(watched_.begin(), watched_.end(), [&](const std::string& w) { return under(path, w); });
}

Supervisor::~Supervisor() { Flush(); }

void Supervisor::Flush() {
    auto held = std::move(held_);
    held_.clear();
    for (auto& [pid, path] : held) report("execute", std::move(path));
}

void Supervisor::report(std::string access, std::string target) {
    if (!seen_.insert({access, target}).second) return;
    record_(Violation{std::move(access), std::move(target)});
}

bool Supervisor::writable(const std::string& path) const {
    for (const auto& w : writable_) {
        if (under(path, w)) return true;
    }
    // Through a symbolic link on the way: where its directory really is in
    // the sandbox.
    std::string dir = filepath::Dir(path).str();
    auto [fd, err] = syscall::Open(dir, unix::O_PATH_ | syscall::O_DIRECTORY_ | syscall::O_CLOEXEC_, 0);
    if (err) return false;
    auto [real, rerr] = os::Readlink("/proc/self/fd/" + std::to_string(fd));
    syscall::Close(fd);
    if (rerr || real.str() == dir) return false;
    std::string resolved = filepath::Join(real.str(), filepath::Base(path).str()).str();
    for (const auto& w : writable_) {
        if (under(resolved, w)) return true;
    }
    return false;
}

void Supervisor::check(int pid, const Use& u) {
    auto raw = readString(pid, u.path);
    if (!raw || raw->empty()) return;  // no path, or AT_EMPTY_PATH: a call on a descriptor
    std::string path;
    if (raw->starts_with('/')) {
        path = filepath::Clean(*raw).str();
    } else {
        // Relative to the process's working directory, or to dirfd, as the
        // job sees them.
        std::string from = u.dirfd == atFdcwd ? std::format("/proc/{}/cwd", pid) : std::format("/proc/{}/fd/{}", pid, u.dirfd);
        auto [base, err] = os::Readlink(from);
        if (err || !base.str().starts_with('/')) return;
        path = filepath::Join(base.str(), *raw).str();
    }
    // What SANDBOX-002 allows, which writable_ lists, is never a violation;
    // and /proc and /dev/fd are the job's own, whatever this process sees
    // of them.
    Kind kind = u.kind;
    bool follow = u.follow;
    if (kind == Kind::open) {
        const uint64 f = u.flags;
        follow = (f & oNofollow) == 0;
        if (f & oPath) kind = Kind::read;
        // Opening for writing what the job can't see, without creating
        // it, writes nothing: reading it (SANDBOX-001 rule 6), as bash's
        // open of /dev/tty.
        else if (((f & oAccmode) != 0 || (f & oTrunc)) && !(f & oCreat) && !inSandbox(path, follow)) kind = Kind::read;
        else if ((f & oAccmode) != 0 || (f & oTrunc)) kind = Kind::write;
        else if (f & oCreat) kind = inSandbox(path, follow) ? Kind::read : Kind::write;
        else if (f & oDirectory) kind = Kind::list;
        else kind = Kind::read;
        // An exclusive create of what is there already fails with EEXIST.
        if (kind == Kind::write && (f & oCreat) && (f & oExcl)) kind = Kind::create;
    }
    if (kind == Kind::write || kind == Kind::create) {
        if (writable(path)) return;
        if (kind == Kind::create && inSandbox(path, false)) return;
        report("write", path);
        return;
    }
    // Running a program the job may run, and that is there, settles the
    // tries of its process to run one of that name that it can't (a search
    // of PATH, as execvp does): they aren't violations (SANDBOX-001 rule 6).
    auto ran = [&] {
        if (kind != Kind::execute) return;
        const std::string name = filepath::Base(path).str();
        std::erase_if(held_, [&](const auto& h) { return h.first == pid && filepath::Base(h.second).str() == name; });
    };
    for (const auto& w : writable_) {
        if (!under(path, w)) continue;
        if (kind == Kind::execute && inSandbox(path, follow)) ran();
        return;
    }
    // Reading, listing or checking a path is a violation only below the
    // workspace, the local cache or the user's home; running one is
    // anywhere (SANDBOX-001 rules 6 and 7).
    if (kind != Kind::execute && !watched(path)) return;
    if (inSandbox(path, follow)) return ran();
    // Not in the sandbox: a violation if it exists outside it (SANDBOX-001
    // rule 7). The machine's root, where symbolic links resolve as the
    // client's do.
    unix::OpenHow how{.Flags = static_cast<uint64>(unix::O_PATH_ | syscall::O_CLOEXEC_) | (follow ? 0 : oNofollow),
                      .Resolve = unix::RESOLVE_IN_ROOT_ | unix::RESOLVE_NO_MAGICLINKS_};
    auto [fd, err] = unix::Openat2(hostRoot_, path, &how);
    if (err) return;
    syscall::Stat_t st;
    bool dir = !syscall::Fstat(fd, &st) && (st.Mode & syscall::S_IFMT_) == syscall::S_IFDIR_;
    syscall::Close(fd);
    switch (kind) {
    // Held until its process runs a program of that name or the command
    // ends (Flush).
    case Kind::execute:
        if (std::find(held_.begin(), held_.end(), std::pair{pid, path}) == held_.end()) held_.emplace_back(pid, path);
        break;
    case Kind::list: report("list", path); break;
    default: report(u.kind == Kind::open && dir ? "list" : "read", path); break;
    }
}

void Supervisor::checkAddress(int pid, uint64 addr, uint64 len) {
    std::string sa = readBytes(pid, addr, std::min<uint64>(len, 128));
    if (sa.size() < 2) return;
    const uint16 family = static_cast<uint16>(static_cast<byte>(sa[0]) | (static_cast<byte>(sa[1]) << 8));
    netip::Addr ip;
    uint16 port = 0;
    if (family == syscall::AF_INET_ && sa.size() >= 8) {
        std::array<byte, 4> a;
        std::memcpy(a.data(), sa.data() + 4, 4);
        ip = netip::AddrFrom4(a);
        port = be16(sa, 2);
    } else if (family == syscall::AF_INET6_ && sa.size() >= 24) {
        std::array<byte, 16> a;
        std::memcpy(a.data(), sa.data() + 8, 16);
        ip = netip::AddrFrom16(a);
        port = be16(sa, 2);
    } else {
        return;  // a Unix socket, or another family: no network
    }
    // Its private loopback, and the unspecified address, which is this
    // machine's (SANDBOX-001 rule 8).
    netip::Addr u = ip.Unmap();
    if (u.IsLoopback() || u.IsUnspecified()) return;
    report("connect", netip::AddrPortFrom(u, port).String().str());
}

void Supervisor::checkMsghdr(int pid, uint64 msg) {
    // struct msghdr: msg_name, then msg_namelen.
    std::string h = readBytes(pid, msg, 16);
    if (h.size() < 12) return;
    uint64 name = 0;
    uint32 namelen = 0;
    std::memcpy(&name, h.data(), 8);
    std::memcpy(&namelen, h.data() + 8, 4);
    if (name) checkAddress(pid, name, namelen);
}

namespace {

// The path arguments of a call the filter sent of the process pid: at is
// called with each one's dirfd, address, how the call uses it, whether it
// follows a final symbolic link and, for the open family, open(2)'s flags.
// False for a call that has none (the network calls).
template <typename At>
bool forEachPath(int pid, const unix::SeccompNotif& req, At&& at) {
    const auto& a = req.Data.Args;
    auto fd = [](uint64 v) { return static_cast<int>(static_cast<int32>(v)); };
    switch (req.Data.Nr) {
#ifdef SYS_open
    case SYS_open: at(atFdcwd, a[0], Kind::open, true, a[1]); break;
#endif
#ifdef SYS_creat
    case SYS_creat: at(atFdcwd, a[0], Kind::write, true, 0); break;
#endif
    case SYS_openat: at(fd(a[0]), a[1], Kind::open, true, a[2]); break;
#ifdef SYS_openat2
    case SYS_openat2: {
        // struct open_how: flags first.
        std::string how = readBytes(pid, a[2], 8);
        uint64 flags = 0;
        if (how.size() == 8) std::memcpy(&flags, how.data(), 8);
        at(fd(a[0]), a[1], Kind::open, true, flags);
        break;
    }
#endif
#ifdef SYS_stat
    case SYS_stat: at(atFdcwd, a[0], Kind::read, true, 0); break;
#endif
#ifdef SYS_lstat
    case SYS_lstat: at(atFdcwd, a[0], Kind::read, false, 0); break;
#endif
#ifdef SYS_newfstatat
    case SYS_newfstatat: at(fd(a[0]), a[1], Kind::read, (a[3] & atSymlinkNofollow) == 0, 0); break;
#endif
#ifdef SYS_fstatat64
    case SYS_fstatat64: at(fd(a[0]), a[1], Kind::read, (a[3] & atSymlinkNofollow) == 0, 0); break;
#endif
    case SYS_statx: at(fd(a[0]), a[1], Kind::read, (a[2] & atSymlinkNofollow) == 0, 0); break;
#ifdef SYS_access
    case SYS_access: at(atFdcwd, a[0], Kind::read, true, 0); break;
#endif
    case SYS_faccessat: at(fd(a[0]), a[1], Kind::read, true, 0); break;
#ifdef SYS_faccessat2
    case SYS_faccessat2: at(fd(a[0]), a[1], Kind::read, (a[3] & atSymlinkNofollow) == 0, 0); break;
#endif
    case SYS_execve: at(atFdcwd, a[0], Kind::execute, true, 0); break;
    case SYS_execveat: at(fd(a[0]), a[1], Kind::execute, (a[4] & atSymlinkNofollow) == 0, 0); break;
#ifdef SYS_readlink
    case SYS_readlink: at(atFdcwd, a[0], Kind::read, false, 0); break;
#endif
    case SYS_readlinkat: at(fd(a[0]), a[1], Kind::read, false, 0); break;
    case SYS_getxattr:
    case SYS_listxattr: at(atFdcwd, a[0], Kind::read, true, 0); break;
    case SYS_lgetxattr:
    case SYS_llistxattr: at(atFdcwd, a[0], Kind::read, false, 0); break;
    case SYS_setxattr:
    case SYS_removexattr:
    case SYS_truncate:
#ifdef SYS_chmod
    case SYS_chmod:
#endif
#ifdef SYS_chown
    case SYS_chown:
#endif
#ifdef SYS_utime
    case SYS_utime:
#endif
#ifdef SYS_utimes
    case SYS_utimes:
#endif
        at(atFdcwd, a[0], Kind::write, true, 0);
        break;
    case SYS_lsetxattr:
    case SYS_lremovexattr:
#ifdef SYS_lchown
    case SYS_lchown:
#endif
#ifdef SYS_unlink
    case SYS_unlink:
#endif
#ifdef SYS_rmdir
    case SYS_rmdir:
#endif
        at(atFdcwd, a[0], Kind::write, false, 0);
        break;
#ifdef SYS_link
    case SYS_link:
        at(atFdcwd, a[0], Kind::read, false, 0);
        at(atFdcwd, a[1], Kind::create, false, 0);
        break;
#endif
    case SYS_linkat:
        at(fd(a[0]), a[1], Kind::read, (a[4] & atSymlinkFollow) != 0, 0);
        at(fd(a[2]), a[3], Kind::create, false, 0);
        break;
#ifdef SYS_symlink
    case SYS_symlink: at(atFdcwd, a[1], Kind::create, false, 0); break;
#endif
    case SYS_symlinkat: at(fd(a[1]), a[2], Kind::create, false, 0); break;
#ifdef SYS_rename
    case SYS_rename:
        at(atFdcwd, a[0], Kind::write, false, 0);
        at(atFdcwd, a[1], Kind::write, false, 0);
        break;
#endif
#ifdef SYS_renameat
    case SYS_renameat:
#endif
    case SYS_renameat2:
        at(fd(a[0]), a[1], Kind::write, false, 0);
        at(fd(a[2]), a[3], Kind::write, false, 0);
        break;
    case SYS_unlinkat: at(fd(a[0]), a[1], Kind::write, false, 0); break;
#ifdef SYS_mkdir
    case SYS_mkdir:
#endif
#ifdef SYS_mknod
    case SYS_mknod:
#endif
        at(atFdcwd, a[0], Kind::create, false, 0);
        break;
    case SYS_mkdirat:
    case SYS_mknodat: at(fd(a[0]), a[1], Kind::create, false, 0); break;
    case SYS_fchmodat:
#ifdef SYS_fchmodat2
    case SYS_fchmodat2:
#endif
#ifdef SYS_futimesat
    case SYS_futimesat:
#endif
        at(fd(a[0]), a[1], Kind::write, true, 0);
        break;
    case SYS_fchownat: at(fd(a[0]), a[1], Kind::write, (a[4] & atSymlinkNofollow) == 0, 0); break;
    case SYS_utimensat: at(fd(a[0]), a[1], Kind::write, (a[3] & atSymlinkNofollow) == 0, 0); break;
    case SYS_chdir: at(atFdcwd, a[0], Kind::list, true, 0); break;
    case SYS_chroot:
    case SYS_statfs: at(atFdcwd, a[0], Kind::read, true, 0); break;
    case SYS_name_to_handle_at: at(fd(a[0]), a[1], Kind::read, (a[4] & atSymlinkFollow) != 0, 0); break;
    default: return false;
    }
    return true;
}

// The path argument at addr of the process pid, absolute: relative to its
// working directory or to dirfd as the process sees them; nothing if there
// is none (a call on a descriptor) or it can't be read.
std::optional<std::string> absolutePath(int pid, int dirfd, uint64 addr) {
    auto raw = readString(pid, addr);
    if (!raw || raw->empty()) return std::nullopt;
    if (raw->starts_with('/')) return raw;
    std::string from = dirfd == atFdcwd ? std::format("/proc/{}/cwd", pid) : std::format("/proc/{}/fd/{}", pid, dirfd);
    auto [base, err] = os::Readlink(from);
    if (err || !base.str().starts_with('/')) return std::nullopt;
    return base.str() == "/" ? "/" + *raw : base.str() + "/" + *raw;
}

}  // namespace

bool Supervisor::Handle() {
    unix::SeccompNotif req;
    if (error err = unix::IoctlSeccompNotifRecv(listener_, &req)) {
        // ENOENT: the call went away (its process got a signal) before it
        // was received.
        const auto* e = errors::As<syscall::Errno>(err);
        return e && e->Code == ENOENT;
    }
    ++count_;
    const int pid = static_cast<int>(req.Pid);
    const auto& a = req.Data.Args;
    // The process waits for the answer, so its pid stays its own while
    // this reads its memory.
    bool path = forEachPath(pid, req, [&](int dirfd, uint64 addr, Kind kind, bool follow, uint64 flags) {
        check(pid, Use{dirfd, addr, kind, follow, flags});
    });
    if (!path) {
        switch (req.Data.Nr) {
        case SYS_connect: checkAddress(pid, a[1], a[2]); break;
        case SYS_sendto: checkAddress(pid, a[4], a[5]); break;
        case SYS_sendmsg: checkMsghdr(pid, a[1]); break;
        case SYS_sendmmsg:
            // struct mmsghdr: a msghdr and the length sent, 64 bytes.
            for (uint64 i = 0; i < std::min<uint64>(a[2], 64); ++i) checkMsghdr(pid, a[1] + i * 64);
            break;
        default: break;
        }
    }
    unix::SeccompNotifResp resp{.Id = req.Id, .Flags = unix::SECCOMP_USER_NOTIF_FLAG_CONTINUE_};
    unix::IoctlSeccompNotifSend(listener_, &resp);  // ENOENT if the call went away meanwhile
    return true;
}

// ---- the recorder

Recorder::Recorder(int listener, std::function<void(const PathUse&)> record) : listener_(listener), record_(std::move(record)) {}

bool Recorder::Handle() {
    unix::SeccompNotif req;
    if (error err = unix::IoctlSeccompNotifRecv(listener_, &req)) {
        const auto* e = errors::As<syscall::Errno>(err);
        return e && e->Code == ENOENT;
    }
    ++count_;
    const int pid = static_cast<int>(req.Pid);
    // A directory whose entries it lists (getdents64): the descriptor's
    // path, as the kernel names it, its symbolic links resolved. Only
    // these calls say that a directory was listed; opening one, even with
    // O_DIRECTORY, doesn't, as a program may open it only to resolve paths
    // from it or examine it.
    const auto calls = listCalls();
    if (std::find(calls.begin(), calls.end(), static_cast<long>(req.Data.Nr)) != calls.end()) {
        const int fd = static_cast<int>(static_cast<int32>(req.Data.Args[0]));
        auto [dir, err] = os::Readlink(std::format("/proc/{}/fd/{}", pid, fd));
        if (!err && dir.str().starts_with('/') && !dir.str().ends_with(" (deleted)")) {
            record_(PathUse{.path = dir.str(), .follow = true, .changes = false, .lists = true});
        }
    }
    // Each path as the process names it, while the call waits: what it
    // reads, examines, opens or runs, or changes.
    forEachPath(pid, req, [&](int dirfd, uint64 addr, Kind kind, bool follow, uint64 flags) {
        auto path = absolutePath(pid, dirfd, addr);
        if (!path) return;
        PathUse u;
        // ".." after a symbolic link isn't the lexical parent: such a path
        // is kept as the process named it, so that it resolves as the
        // call's did.
        const bool dotdot = path->find("/../") != std::string::npos || path->ends_with("/..");
        u.path = dotdot ? *path : filepath::Clean(*path).str();
        u.follow = follow;
        if (kind == Kind::open) {
            u.follow = (flags & oNofollow) == 0;
            u.changes = !(flags & oPath) && ((flags & oAccmode) != 0 || (flags & (oTrunc | oCreat)) != 0);
        } else {
            u.changes = kind == Kind::write || kind == Kind::create;
        }
        record_(u);
    });
    // Every call goes ahead as it would without the recorder.
    unix::SeccompNotifResp resp{.Id = req.Id, .Flags = unix::SECCOMP_USER_NOTIF_FLAG_CONTINUE_};
    unix::IoctlSeccompNotifSend(listener_, &resp);  // ENOENT if the call went away meanwhile
    return true;
}

// ---- the DNS trap

DnsTrap::DnsTrap(std::function<void(const Violation&)> record) : record_(std::move(record)) {}

DnsTrap::~DnsTrap() {
    for (int fd : fds_) syscall::Close(fd);
}

std::optional<std::string> DnsTrap::Open() {
    std::string why;
    auto bindTo = [&](int family, const syscall::Sockaddr& at) {
        auto [fd, err] = syscall::Socket(family, syscall::SOCK_DGRAM_ | syscall::SOCK_CLOEXEC_, 0);
        if (!err) err = syscall::Bind(fd, at);
        if (err) {
            if (fd >= 0) syscall::Close(fd);
            why = err.Error().str();
            return;
        }
        fds_.push_back(fd);
    };
    syscall::SockaddrInet4 v4;
    v4.Port = 53;
    v4.Addr = {127, 0, 0, 1};
    bindTo(syscall::AF_INET_, v4);
    syscall::SockaddrInet6 v6;
    v6.Port = 53;
    v6.Addr[15] = 1;
    bindTo(syscall::AF_INET6_, v6);  // fails where IPv6 is off, which libc then doesn't use
    if (fds_.empty()) return "can't listen for DNS queries on the sandbox's loopback: " + why;
    return std::nullopt;
}

void DnsTrap::Handle(int fd) {
    std::array<byte, 1500> buf;
    auto [n, from, err] = syscall::Recvfrom(fd, buf, 0);
    if (err || n < 12 || !from) return;
    std::string q(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
    // The first question's name, label by label.
    std::string name;
    std::size_t at = 12;
    bool ok = be16(q, 4) > 0;
    while (ok && at < q.size()) {
        std::size_t len = static_cast<byte>(q[at]);
        if (len == 0) break;
        if (len > 63 || at + 1 + len >= q.size()) {
            ok = false;
            break;
        }
        if (!name.empty()) name += '.';
        name.append(q, at + 1, len);
        at += 1 + len;
    }
    std::size_t end = at + 1 + 4;  // the root label, QTYPE and QCLASS
    if (!ok || end > q.size()) end = 12;
    if (ok && !name.empty() && seen_.insert(name).second) record_(Violation{"lookup", name});
    // REFUSED (RCODE 5), with the query's id, opcode, RD and question.
    std::string r = q.substr(0, end);
    r[2] = static_cast<char>(0x80 | (static_cast<byte>(q[2]) & 0x79));
    r[3] = 5;
    r[4] = 0;
    r[5] = end > 12 ? 1 : 0;
    for (std::size_t i = 6; i < 12; ++i) r[i] = 0;
    syscall::Sendto(fd, as_bytes(std::string_view(r)), 0, *from);
}

}  // namespace jolt::sandbox::seccomp
