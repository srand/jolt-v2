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
// AArch32's (EM_ARM, 40, little-endian): not among go++'s.
constexpr uint32 auditArchArm = 0x40000028;

// How a call uses a path.
enum class Kind {
    read,     // reads it, or its status
    list,     // opens a directory to list it
    execute,  // runs it
    write,    // changes it
    create,   // creates it: no violation if it is already there
    open,     // open(2)'s flags say which (see openKind)
};

// A call the supervisor inspects, whatever its number in the ABI it is
// made in: the path calls, the calls that list a directory by its
// descriptor, and the network calls. A call of an older ABI whose path
// arguments are where a newer one's are (i386's stat64, chown32, ...) is
// that one.
enum class Call : uint8 {
    open, creat, openat, openat2, stat, lstat, fstatat, statx, access, faccessat, faccessat2, execve, execveat, readlink,
    readlinkat, getxattr, lgetxattr, listxattr, llistxattr, setxattr, lsetxattr, removexattr, lremovexattr, link, linkat,
    symlink, symlinkat, rename, renameat, renameat2, unlink, unlinkat, rmdir, mkdir, mkdirat, mknod, mknodat, truncate,
    chmod, fchmodat, fchmodat2, chown, lchown, fchownat, utime, futimesat, utimensat, chdir, chroot, statfs,
    name_to_handle_at,
    // Lists a directory by its descriptor: getdents, getdents64, i386's readdir.
    getdents,
    // The network calls; socketcall is i386's multiplexer of the socket
    // calls, whose first argument says which (SYS_CONNECT, ...).
    connect, sendto, sendmsg, sendmmsg, socketcall,
};

bool listing(Call c) { return c == Call::getdents; }
bool networking(Call c) { return c >= Call::connect; }
bool pathCall(Call c) { return !listing(c) && !networking(c); }

// A system call ABI whose calls the filter accepts (SANDBOX-010 rule 1,
// ADR-0008): the machine's own, and the 32-bit one its CPU runs (i386 on
// x86-64, AArch32 on AArch64), each with its own call numbers.
struct Abi {
    uint32 arch;  // seccomp_data.arch
    bool wide;    // 64-bit: arguments and pointers of 64 bits
    // open(2)'s flags that differ between architectures: O_DIRECTORY and
    // O_NOFOLLOW (x86's are the generic ones, ARM's and AArch64's not).
    uint64 oDirectory, oNofollow;
    std::vector<std::pair<uint32, Call>> calls;  // number, call
    std::vector<uint32> refuse;                  // io_uring_setup, open_by_handle_at: fail with ENOSYS
};

constexpr uint64 x86ODirectory = 0200000, x86ONofollow = 0400000;
constexpr uint64 armODirectory = 040000, armONofollow = 0100000;

// The machine's own ABI, its numbers the C library's SYS_ constants.
Abi nativeAbi() {
#if defined(__x86_64__)
    Abi a{nativeArch, true, x86ODirectory, x86ONofollow, {}, {SYS_io_uring_setup, SYS_open_by_handle_at}};
#else
    Abi a{nativeArch, true, armODirectory, armONofollow, {}, {SYS_io_uring_setup, SYS_open_by_handle_at}};
#endif
    auto add = [&](long nr, Call c) { a.calls.emplace_back(static_cast<uint32>(nr), c); };
#ifdef SYS_open
    add(SYS_open, Call::open);
#endif
#ifdef SYS_creat
    add(SYS_creat, Call::creat);
#endif
    add(SYS_openat, Call::openat);
#ifdef SYS_openat2
    add(SYS_openat2, Call::openat2);
#endif
#ifdef SYS_stat
    add(SYS_stat, Call::stat);
#endif
#ifdef SYS_lstat
    add(SYS_lstat, Call::lstat);
#endif
#ifdef SYS_newfstatat
    add(SYS_newfstatat, Call::fstatat);
#endif
#ifdef SYS_fstatat64
    add(SYS_fstatat64, Call::fstatat);
#endif
    add(SYS_statx, Call::statx);
#ifdef SYS_access
    add(SYS_access, Call::access);
#endif
    add(SYS_faccessat, Call::faccessat);
#ifdef SYS_faccessat2
    add(SYS_faccessat2, Call::faccessat2);
#endif
    add(SYS_execve, Call::execve);
    add(SYS_execveat, Call::execveat);
#ifdef SYS_readlink
    add(SYS_readlink, Call::readlink);
#endif
    add(SYS_readlinkat, Call::readlinkat);
    add(SYS_getxattr, Call::getxattr);
    add(SYS_lgetxattr, Call::lgetxattr);
    add(SYS_listxattr, Call::listxattr);
    add(SYS_llistxattr, Call::llistxattr);
    add(SYS_setxattr, Call::setxattr);
    add(SYS_lsetxattr, Call::lsetxattr);
    add(SYS_removexattr, Call::removexattr);
    add(SYS_lremovexattr, Call::lremovexattr);
#ifdef SYS_link
    add(SYS_link, Call::link);
#endif
    add(SYS_linkat, Call::linkat);
#ifdef SYS_symlink
    add(SYS_symlink, Call::symlink);
#endif
    add(SYS_symlinkat, Call::symlinkat);
#ifdef SYS_rename
    add(SYS_rename, Call::rename);
#endif
#ifdef SYS_renameat
    add(SYS_renameat, Call::renameat);
#endif
    add(SYS_renameat2, Call::renameat2);
#ifdef SYS_unlink
    add(SYS_unlink, Call::unlink);
#endif
    add(SYS_unlinkat, Call::unlinkat);
#ifdef SYS_rmdir
    add(SYS_rmdir, Call::rmdir);
#endif
#ifdef SYS_mkdir
    add(SYS_mkdir, Call::mkdir);
#endif
    add(SYS_mkdirat, Call::mkdirat);
#ifdef SYS_mknod
    add(SYS_mknod, Call::mknod);
#endif
    add(SYS_mknodat, Call::mknodat);
    add(SYS_truncate, Call::truncate);
#ifdef SYS_chmod
    add(SYS_chmod, Call::chmod);
#endif
    add(SYS_fchmodat, Call::fchmodat);
#ifdef SYS_fchmodat2
    add(SYS_fchmodat2, Call::fchmodat2);
#endif
#ifdef SYS_chown
    add(SYS_chown, Call::chown);
#endif
#ifdef SYS_lchown
    add(SYS_lchown, Call::lchown);
#endif
    add(SYS_fchownat, Call::fchownat);
#ifdef SYS_utime
    add(SYS_utime, Call::utime);
#endif
#ifdef SYS_utimes
    add(SYS_utimes, Call::utime);
#endif
#ifdef SYS_futimesat
    add(SYS_futimesat, Call::futimesat);
#endif
    add(SYS_utimensat, Call::utimensat);
    add(SYS_chdir, Call::chdir);
    add(SYS_chroot, Call::chroot);
    add(SYS_statfs, Call::statfs);
    add(SYS_name_to_handle_at, Call::name_to_handle_at);
#ifdef SYS_getdents
    add(SYS_getdents, Call::getdents);
#endif
    add(SYS_getdents64, Call::getdents);
    add(SYS_connect, Call::connect);
    add(SYS_sendto, Call::sendto);
    add(SYS_sendmsg, Call::sendmsg);
    add(SYS_sendmmsg, Call::sendmmsg);
    return a;
}

#if defined(__x86_64__)
// i386's numbers, from the kernel's arch/x86/entry/syscalls/syscall_32.tbl:
// the C library of an x86-64 machine has only its own. Its old stat and
// lstat (18, 84), stat64 and lstat64, truncate64, statfs64, the 16-bit
// chown and lchown and the 32-bit ones, and utimensat_time64 take their
// paths where the calls they are take them.
Abi i386Abi() {
    return Abi{unix::AUDIT_ARCH_I386_,
               false,
               x86ODirectory,
               x86ONofollow,
               {
                   {5, Call::open},           {8, Call::creat},          {9, Call::link},          {10, Call::unlink},
                   {11, Call::execve},        {12, Call::chdir},         {14, Call::mknod},        {15, Call::chmod},
                   {16, Call::lchown},        {18, Call::stat},          {30, Call::utime},        {33, Call::access},
                   {38, Call::rename},        {39, Call::mkdir},         {40, Call::rmdir},        {61, Call::chroot},
                   {83, Call::symlink},       {84, Call::lstat},         {85, Call::readlink},     {89, Call::getdents},
                   {92, Call::truncate},      {99, Call::statfs},        {102, Call::socketcall},  {106, Call::stat},
                   {107, Call::lstat},        {141, Call::getdents},     {182, Call::chown},       {193, Call::truncate},
                   {195, Call::stat},         {196, Call::lstat},        {198, Call::lchown},      {212, Call::chown},
                   {220, Call::getdents},     {226, Call::setxattr},     {227, Call::lsetxattr},   {229, Call::getxattr},
                   {230, Call::lgetxattr},    {232, Call::listxattr},    {233, Call::llistxattr},  {235, Call::removexattr},
                   {236, Call::lremovexattr}, {268, Call::statfs},       {271, Call::utime},       {295, Call::openat},
                   {296, Call::mkdirat},      {297, Call::mknodat},      {298, Call::fchownat},    {299, Call::futimesat},
                   {300, Call::fstatat},      {301, Call::unlinkat},     {302, Call::renameat},    {303, Call::linkat},
                   {304, Call::symlinkat},    {305, Call::readlinkat},   {306, Call::fchmodat},    {307, Call::faccessat},
                   {320, Call::utimensat},    {341, Call::name_to_handle_at}, {345, Call::sendmmsg}, {353, Call::renameat2},
                   {358, Call::execveat},     {362, Call::connect},      {369, Call::sendto},      {370, Call::sendmsg},
                   {383, Call::statx},        {412, Call::utimensat},    {437, Call::openat2},     {439, Call::faccessat2},
                   {452, Call::fchmodat2},
               },
               {425, 342}};  // io_uring_setup, open_by_handle_at
}
#else
// AArch32's (EABI) numbers, from the kernel's arch/arm/tools/syscall.tbl:
// the C library of an AArch64 machine has only its own. EABI has no
// socketcall: its socket calls have numbers of their own.
Abi armAbi() {
    return Abi{auditArchArm,
               false,
               armODirectory,
               armONofollow,
               {
                   {5, Call::open},           {8, Call::creat},          {9, Call::link},          {10, Call::unlink},
                   {11, Call::execve},        {12, Call::chdir},         {14, Call::mknod},        {15, Call::chmod},
                   {16, Call::lchown},        {33, Call::access},        {38, Call::rename},       {39, Call::mkdir},
                   {40, Call::rmdir},         {61, Call::chroot},        {83, Call::symlink},      {85, Call::readlink},
                   {92, Call::truncate},      {99, Call::statfs},        {106, Call::stat},        {107, Call::lstat},
                   {141, Call::getdents},     {182, Call::chown},        {193, Call::truncate},    {195, Call::stat},
                   {196, Call::lstat},        {198, Call::lchown},       {212, Call::chown},       {217, Call::getdents},
                   {226, Call::setxattr},     {227, Call::lsetxattr},    {229, Call::getxattr},    {230, Call::lgetxattr},
                   {232, Call::listxattr},    {233, Call::llistxattr},   {235, Call::removexattr}, {236, Call::lremovexattr},
                   {266, Call::statfs},       {269, Call::utime},        {283, Call::connect},     {290, Call::sendto},
                   {296, Call::sendmsg},      {322, Call::openat},       {323, Call::mkdirat},     {324, Call::mknodat},
                   {325, Call::fchownat},     {326, Call::futimesat},    {327, Call::fstatat},     {328, Call::unlinkat},
                   {329, Call::renameat},     {330, Call::linkat},       {331, Call::symlinkat},   {332, Call::readlinkat},
                   {333, Call::fchmodat},     {334, Call::faccessat},    {348, Call::utimensat},   {370, Call::name_to_handle_at},
                   {374, Call::sendmmsg},     {382, Call::renameat2},    {387, Call::execveat},    {397, Call::statx},
                   {412, Call::utimensat},    {437, Call::openat2},      {439, Call::faccessat2},  {452, Call::fchmodat2},
               },
               {425, 371}};  // io_uring_setup, open_by_handle_at
}
#endif

// The ABIs the filter accepts, the machine's first; every other
// architecture's calls, and x32's, fail with ENOSYS.
const std::vector<Abi>& abis() {
#if defined(__x86_64__)
    static const std::vector<Abi> all = {nativeAbi(), i386Abi()};
#else
    static const std::vector<Abi> all = {nativeAbi(), armAbi()};
#endif
    return all;
}

const Abi* abiOf(uint32 arch) {
    for (const auto& a : abis()) {
        if (a.arch == arch) return &a;
    }
    return nullptr;
}

// socketcall's numbers of the calls that send to an address (linux/net.h):
// SYS_CONNECT, SYS_SENDTO, SYS_SENDMSG and SYS_SENDMMSG.
constexpr uint32 socketcallConnect = 3, socketcallSendto = 11, socketcallSendmsg = 16, socketcallSendmmsg = 20;

// A call the filter sent, as its ABI makes it: what it is, if the
// supervisor knows it, and its arguments, of 32 bits in a 32-bit ABI
// (SANDBOX-010 rule 1).
struct Made {
    const Abi* abi = nullptr;
    std::optional<Call> call;
    std::array<uint64, 6> args{};
};

Made decode(const unix::SeccompNotif& req) {
    Made m;
    m.abi = abiOf(req.Data.Arch);
    for (std::size_t i = 0; i < 6; ++i) m.args[i] = req.Data.Args[i];
    if (!m.abi) return m;
    if (!m.abi->wide) {
        for (auto& a : m.args) a &= 0xffffffffu;
    }
    const uint32 nr = static_cast<uint32>(req.Data.Nr);
    for (const auto& [n, c] : m.abi->calls) {
        if (n == nr) {
            m.call = c;
            break;
        }
    }
    return m;
}

constexpr int atFdcwd = -100;
constexpr uint64 oAccmode = 3, oCreat = 0100, oExcl = 0200, oTrunc = 01000, oPath = 010000000;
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

// A classic BPF program, with forward jumps to labels resolved once every
// instruction is in place.
class Assembler {
public:
    using Label = std::size_t;
    Label NewLabel() {
        at_.push_back(npos);
        return at_.size() - 1;
    }
    void Place(Label l) { at_[l] = p_.size(); }
    // A = the 32-bit word at off of seccomp_data.
    void Load(uint32 off) { p_.push_back({unix::SockFilter{unix::BPF_LD_ | unix::BPF_W_ | unix::BPF_ABS_, 0, 0, off}}); }
    // To onTrue if A == k (or A >= k), on to the next instruction if not.
    void JumpIfEqual(uint32 k, Label onTrue) { p_.push_back({unix::SockFilter{unix::BPF_JMP_ | unix::BPF_JEQ_ | unix::BPF_K_, 0, 0, k}, onTrue}); }
    void JumpIfAtLeast(uint32 k, Label onTrue) { p_.push_back({unix::SockFilter{unix::BPF_JMP_ | unix::BPF_JGE_ | unix::BPF_K_, 0, 0, k}, onTrue}); }
    void Jump(Label to) { p_.push_back({unix::SockFilter{unix::BPF_JMP_ | unix::BPF_JA_, 0, 0, 0}, npos, to}); }
    void Return(uint32 k) { p_.push_back({unix::SockFilter{unix::BPF_RET_ | unix::BPF_K_, 0, 0, k}}); }

    std::vector<unix::SockFilter> Done() const {
        std::vector<unix::SockFilter> out;
        for (std::size_t i = 0; i < p_.size(); ++i) {
            unix::SockFilter f = p_[i].f;
            if (p_[i].onTrue != npos) {
                const std::size_t d = at_[p_[i].onTrue] - i - 1;
                // A conditional jump has 8 bits: the blocks are short.
                if (d > 255) panic("seccomp filter: a jump too far");
                f.Jt = static_cast<uint8>(d);
            }
            if (p_[i].always != npos) f.K = static_cast<uint32>(at_[p_[i].always] - i - 1);
            out.push_back(f);
        }
        return out;
    }

private:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
    struct Insn {
        unix::SockFilter f;
        Label onTrue = npos, always = npos;
    };
    std::vector<Insn> p_;
    std::vector<std::size_t> at_;
};

// A filter that sends the calls wanted says yes to, in each ABI the filter
// accepts, to the listener (see Program): each ABI has a block of its own,
// with its numbers.
std::vector<unix::SockFilter> filterOf(const std::function<bool(Call)>& wanted) {
    Assembler a;
    a.Load(static_cast<uint32>(offsetof(unix::SeccompData, Arch)));
    std::vector<Assembler::Label> blocks;
    for (const auto& abi : abis()) {
        blocks.push_back(a.NewLabel());
        Assembler::Label no = a.NewLabel();
        // A conditional jump reaches only so far: to an unconditional one.
        a.JumpIfEqual(abi.arch, no);
        Assembler::Label next = a.NewLabel();
        a.Jump(next);
        a.Place(no);
        a.Jump(blocks.back());
        a.Place(next);
    }
    // Another architecture's calls: refused.
    a.Return(unix::SECCOMP_RET_ERRNO_ | static_cast<uint32>(ENOSYS));
    const uint32 nrAt = static_cast<uint32>(offsetof(unix::SeccompData, Nr));
    const uint32 arg0At = static_cast<uint32>(offsetof(unix::SeccompData, Args));  // its low half: little-endian
    for (std::size_t k = 0; k < abis().size(); ++k) {
        const Abi& abi = abis()[k];
        a.Place(blocks[k]);
        Assembler::Label notify = a.NewLabel(), refuse = a.NewLabel(), socketcall = a.NewLabel();
        bool sockets = false;
        a.Load(nrAt);
#if defined(__x86_64__)
        // The x32 ABI's numbers, which have bit 30 set, come with x86-64's
        // arch: refused.
        if (abi.arch == nativeArch) a.JumpIfAtLeast(0x40000000, refuse);
#endif
        for (const auto& [nr, call] : abi.calls) {
            if (!wanted(call)) continue;
            if (call == Call::socketcall) {
                sockets = true;
                a.JumpIfEqual(nr, socketcall);
            } else {
                a.JumpIfEqual(nr, notify);
            }
        }
        for (uint32 nr : abi.refuse) a.JumpIfEqual(nr, refuse);
        a.Return(unix::SECCOMP_RET_ALLOW_);
        a.Place(notify);
        a.Return(unix::SECCOMP_RET_USER_NOTIF_);
        a.Place(refuse);
        a.Return(unix::SECCOMP_RET_ERRNO_ | static_cast<uint32>(ENOSYS));
        a.Place(socketcall);
        if (sockets) {
            // Only the socket calls that send to an address.
            Assembler::Label send = a.NewLabel();
            a.Load(arg0At);
            for (uint32 c : {socketcallConnect, socketcallSendto, socketcallSendmsg, socketcallSendmmsg}) a.JumpIfEqual(c, send);
            a.Return(unix::SECCOMP_RET_ALLOW_);
            a.Place(send);
            a.Return(unix::SECCOMP_RET_USER_NOTIF_);
        }
    }
    return a.Done();
}

}  // namespace

std::vector<unix::SockFilter> Program(bool network, bool detect) {
    return filterOf([&](Call c) { return detect && (pathCall(c) || (!network && networking(c))); });
}

std::vector<unix::SockFilter> RecordProgram() {
    return filterOf([](Call c) { return pathCall(c) || listing(c); });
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
    // open(2)'s O_DIRECTORY and O_NOFOLLOW in the call's ABI.
    uint64 oDirectory = 0, oNofollow = 0;
};

namespace {

// A call that waits for its answer and the process that answers it take
// turns: each is woken on the CPU the other ran on, where what they share
// is in the cache, and no other CPU is woken for it (Linux 6.6; an older
// kernel refuses the flag, and wakes them as it wakes any thread). A
// compile that looks for each header in hundreds of include directories
// makes thousands of such calls.
void wakeOnTheCallersCpu(int listener) {
    if (listener >= 0) unix::IoctlSeccompNotifSetFlags(listener, unix::SECCOMP_USER_NOTIF_FD_SYNC_WAKE_UP_);
}

}  // namespace

Supervisor::Supervisor(int listener, int hostRoot, std::vector<std::string> writable, std::vector<std::string> watched,
                       std::function<void(const Violation&)> record, std::vector<Emulator> emulators)
    : listener_(listener), hostRoot_(hostRoot), writable_(std::move(writable)), watched_(std::move(watched)), record_(std::move(record)),
      emulators_(std::move(emulators)) {
    wakeOnTheCallersCpu(listener_);
}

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
        follow = (f & u.oNofollow) == 0;
        if (f & oPath) kind = Kind::read;
        // Opening for writing what the job can't see, without creating
        // it, writes nothing: reading it (SANDBOX-001 rule 6), as bash's
        // open of /dev/tty.
        else if (((f & oAccmode) != 0 || (f & oTrunc)) && !(f & oCreat) && !inSandbox(path, follow)) kind = Kind::read;
        else if ((f & oAccmode) != 0 || (f & oTrunc)) kind = Kind::write;
        else if (f & oCreat) kind = inSandbox(path, follow) ? Kind::read : Kind::write;
        else if (f & u.oDirectory) kind = Kind::list;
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
        emulated(path, follow);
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
    // Below a fixed path that stands for a directory of the machine, the
    // same path below that directory is looked up.
    std::string lookup = path;
    bool fixed = false;
    for (const auto& [at, dir] : watchedAt_) {
        if (!under(path, at)) continue;
        lookup = dir + path.substr(at.size());
        fixed = true;
        break;
    }
    if (kind != Kind::execute && !fixed && !watched(path)) return;
    if (inSandbox(path, follow)) return ran();
    // Not in the sandbox: a violation if it exists outside it (SANDBOX-001
    // rule 7). The machine's root, where symbolic links resolve as the
    // client's do.
    unix::OpenHow how{.Flags = static_cast<uint64>(unix::O_PATH_ | syscall::O_CLOEXEC_) | (follow ? 0 : abis()[0].oNofollow),
                      .Resolve = unix::RESOLVE_IN_ROOT_ | unix::RESOLVE_NO_MAGICLINKS_};
    auto [fd, err] = unix::Openat2(hostRoot_, lookup, &how);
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

void Supervisor::checkMsghdr(int pid, uint64 msg, bool wide) {
    // struct msghdr: msg_name, then msg_namelen; in a 32-bit ABI the
    // pointer has 32 bits (struct compat_msghdr).
    std::string h = readBytes(pid, msg, wide ? 16 : 8);
    if (h.size() < (wide ? 12u : 8u)) return;
    uint64 name = 0;
    uint32 namelen = 0;
    if (wide) {
        std::memcpy(&name, h.data(), 8);
        std::memcpy(&namelen, h.data() + 8, 4);
    } else {
        uint32 name32 = 0;
        std::memcpy(&name32, h.data(), 4);
        std::memcpy(&namelen, h.data() + 4, 4);
        name = name32;
    }
    if (name) checkAddress(pid, name, namelen);
}

void Supervisor::checkNetwork(int pid, int call, const uint64* a, bool wide) {
    switch (static_cast<Call>(call)) {
    case Call::connect: checkAddress(pid, a[1], a[2]); break;
    case Call::sendto: checkAddress(pid, a[4], a[5]); break;
    case Call::sendmsg: checkMsghdr(pid, a[1], wide); break;
    case Call::sendmmsg: {
        // struct mmsghdr: a msghdr and the length sent, 64 bytes (32 in a
        // 32-bit ABI).
        const uint64 size = wide ? 64 : 32;
        for (uint64 i = 0; i < std::min<uint64>(a[2], 64); ++i) checkMsghdr(pid, a[1] + i * size, wide);
        break;
    }
    case Call::socketcall: {
        // socketcall(call, args): args points to the call's arguments, an
        // array of the ABI's unsigned longs (i386's: 32 bits).
        std::array<uint64, 6> args{};
        const std::size_t word = wide ? 8 : 4;
        std::string raw = readBytes(pid, a[1], 6 * word);
        for (std::size_t i = 0; i < 6 && (i + 1) * word <= raw.size(); ++i) {
            if (wide) {
                std::memcpy(&args[i], raw.data() + i * word, 8);
            } else {
                uint32 v = 0;
                std::memcpy(&v, raw.data() + i * word, 4);
                args[i] = v;
            }
        }
        Call sub;
        switch (a[0]) {
        case socketcallConnect: sub = Call::connect; break;
        case socketcallSendto: sub = Call::sendto; break;
        case socketcallSendmsg: sub = Call::sendmsg; break;
        case socketcallSendmmsg: sub = Call::sendmmsg; break;
        default: return;
        }
        checkNetwork(pid, static_cast<int>(sub), args.data(), wide);
        break;
    }
    default: break;
    }
}

void Supervisor::emulated(const std::string& path, bool follow, int depth) {
    if (emulators_.empty()) return;
    // The first bytes of the program, as the kernel reads them to find its
    // handler (BINPRM_BUF_SIZE): not blocking on a FIFO.
    auto [fd, err] = syscall::Open(path, syscall::O_RDONLY_ | syscall::O_NONBLOCK_ | syscall::O_CLOEXEC_ | (follow ? 0 : syscall::O_NOFOLLOW_), 0);
    if (err) return;
    std::array<byte, 256> buf{};
    syscall::Stat_t st;
    int n = 0;
    if (!syscall::Fstat(fd, &st) && (st.Mode & syscall::S_IFMT_) == syscall::S_IFREG_) n = syscall::Read(fd, buf).first;
    syscall::Close(fd);
    if (n <= 0) return;
    const std::string_view head(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
    const std::string name = filepath::Base(path).str();
    // Run by an emulator registered with F, or whose interpreter the job
    // has (caps.emulation): it runs.
    const Emulator* missing = nullptr;
    for (const auto& e : emulators_) {
        if (!Runs(e, name, head)) continue;
        if (e.fixed || inSandbox(e.interpreter, true)) return;
        if (!missing) missing = &e;
    }
    if (missing) {
        report("emulate", path + "\t" + missing->interpreter);
        return;
    }
    // A script: the kernel runs its interpreter, which an emulator may run,
    // without another execve (binfmt_script, as deep as the kernel goes).
    if (depth < 4 && head.starts_with("#!")) {
        std::string_view line = head.substr(2, head.find('\n') == std::string_view::npos ? std::string_view::npos : head.find('\n') - 2);
        const std::size_t from = line.find_first_not_of(" \t");
        if (from == std::string_view::npos) return;
        line.remove_prefix(from);
        const std::string interp(line.substr(0, line.find_first_of(" \t\r")));
        if (interp.starts_with('/')) emulated(interp, true, depth + 1);
    }
}

namespace {

// The path arguments of a call the filter sent of the process pid, as its
// ABI makes it: at is called with each one's dirfd, address, how the call
// uses it, whether it follows a final symbolic link and, for the open
// family, open(2)'s flags. False for a call that has none (the network
// calls and those that list a directory).
template <typename At>
bool forEachPath(int pid, const Made& m, At&& at) {
    if (!m.call) return false;
    const auto& a = m.args;
    auto fd = [](uint64 v) { return static_cast<int>(static_cast<int32>(v)); };
    switch (*m.call) {
    case Call::open: at(atFdcwd, a[0], Kind::open, true, a[1]); break;
    case Call::creat: at(atFdcwd, a[0], Kind::write, true, 0); break;
    case Call::openat: at(fd(a[0]), a[1], Kind::open, true, a[2]); break;
    case Call::openat2: {
        // struct open_how: flags first, 64 bits in every ABI.
        std::string how = readBytes(pid, a[2], 8);
        uint64 flags = 0;
        if (how.size() == 8) std::memcpy(&flags, how.data(), 8);
        at(fd(a[0]), a[1], Kind::open, true, flags);
        break;
    }
    case Call::stat: at(atFdcwd, a[0], Kind::read, true, 0); break;
    case Call::lstat: at(atFdcwd, a[0], Kind::read, false, 0); break;
    case Call::fstatat: at(fd(a[0]), a[1], Kind::read, (a[3] & atSymlinkNofollow) == 0, 0); break;
    case Call::statx: at(fd(a[0]), a[1], Kind::read, (a[2] & atSymlinkNofollow) == 0, 0); break;
    case Call::access: at(atFdcwd, a[0], Kind::read, true, 0); break;
    case Call::faccessat: at(fd(a[0]), a[1], Kind::read, true, 0); break;
    case Call::faccessat2: at(fd(a[0]), a[1], Kind::read, (a[3] & atSymlinkNofollow) == 0, 0); break;
    case Call::execve: at(atFdcwd, a[0], Kind::execute, true, 0); break;
    case Call::execveat: at(fd(a[0]), a[1], Kind::execute, (a[4] & atSymlinkNofollow) == 0, 0); break;
    case Call::readlink: at(atFdcwd, a[0], Kind::read, false, 0); break;
    case Call::readlinkat: at(fd(a[0]), a[1], Kind::read, false, 0); break;
    case Call::getxattr:
    case Call::listxattr: at(atFdcwd, a[0], Kind::read, true, 0); break;
    case Call::lgetxattr:
    case Call::llistxattr: at(atFdcwd, a[0], Kind::read, false, 0); break;
    case Call::setxattr:
    case Call::removexattr:
    case Call::truncate:
    case Call::chmod:
    case Call::chown:
    case Call::utime: at(atFdcwd, a[0], Kind::write, true, 0); break;
    case Call::lsetxattr:
    case Call::lremovexattr:
    case Call::lchown:
    case Call::unlink:
    case Call::rmdir: at(atFdcwd, a[0], Kind::write, false, 0); break;
    case Call::link:
        at(atFdcwd, a[0], Kind::read, false, 0);
        at(atFdcwd, a[1], Kind::create, false, 0);
        break;
    case Call::linkat:
        at(fd(a[0]), a[1], Kind::read, (a[4] & atSymlinkFollow) != 0, 0);
        at(fd(a[2]), a[3], Kind::create, false, 0);
        break;
    case Call::symlink: at(atFdcwd, a[1], Kind::create, false, 0); break;
    case Call::symlinkat: at(fd(a[1]), a[2], Kind::create, false, 0); break;
    case Call::rename:
        at(atFdcwd, a[0], Kind::write, false, 0);
        at(atFdcwd, a[1], Kind::write, false, 0);
        break;
    case Call::renameat:
    case Call::renameat2:
        at(fd(a[0]), a[1], Kind::write, false, 0);
        at(fd(a[2]), a[3], Kind::write, false, 0);
        break;
    case Call::unlinkat: at(fd(a[0]), a[1], Kind::write, false, 0); break;
    case Call::mkdir:
    case Call::mknod: at(atFdcwd, a[0], Kind::create, false, 0); break;
    case Call::mkdirat:
    case Call::mknodat: at(fd(a[0]), a[1], Kind::create, false, 0); break;
    case Call::fchmodat:
    case Call::fchmodat2:
    case Call::futimesat: at(fd(a[0]), a[1], Kind::write, true, 0); break;
    case Call::fchownat: at(fd(a[0]), a[1], Kind::write, (a[4] & atSymlinkNofollow) == 0, 0); break;
    case Call::utimensat: at(fd(a[0]), a[1], Kind::write, (a[3] & atSymlinkNofollow) == 0, 0); break;
    case Call::chdir: at(atFdcwd, a[0], Kind::list, true, 0); break;
    case Call::chroot:
    case Call::statfs: at(atFdcwd, a[0], Kind::read, true, 0); break;
    case Call::name_to_handle_at: at(fd(a[0]), a[1], Kind::read, (a[4] & atSymlinkFollow) != 0, 0); break;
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
    // In the ABI the call was made in: a 32-bit program's calls have their
    // own numbers, arguments and structures (SANDBOX-010 rule 1).
    const Made m = decode(req);
    // The process waits for the answer, so its pid stays its own while
    // this reads its memory.
    bool path = forEachPath(pid, m, [&](int dirfd, uint64 addr, Kind kind, bool follow, uint64 flags) {
        check(pid, Use{dirfd, addr, kind, follow, flags, m.abi->oDirectory, m.abi->oNofollow});
    });
    if (!path && m.call && networking(*m.call)) checkNetwork(pid, static_cast<int>(*m.call), m.args.data(), m.abi->wide);
    unix::SeccompNotifResp resp{.Id = req.Id, .Flags = unix::SECCOMP_USER_NOTIF_FLAG_CONTINUE_};
    unix::IoctlSeccompNotifSend(listener_, &resp);  // ENOENT if the call went away meanwhile
    return true;
}

// ---- the recorder

Recorder::Recorder(int listener, std::function<void(const PathUse&)> record) : listener_(listener), record_(std::move(record)) {
    wakeOnTheCallersCpu(listener_);
}

bool Recorder::Handle() {
    unix::SeccompNotif req;
    if (error err = unix::IoctlSeccompNotifRecv(listener_, &req)) {
        const auto* e = errors::As<syscall::Errno>(err);
        return e && e->Code == ENOENT;
    }
    ++count_;
    const int pid = static_cast<int>(req.Pid);
    const Made m = decode(req);
    // A directory whose entries it lists (getdents64): the descriptor's
    // path, as the kernel names it, its symbolic links resolved. Only
    // these calls say that a directory was listed; opening one, even with
    // O_DIRECTORY, doesn't, as a program may open it only to resolve paths
    // from it or examine it.
    if (m.call && listing(*m.call)) {
        const int fd = static_cast<int>(static_cast<int32>(m.args[0]));
        auto [dir, err] = os::Readlink(std::format("/proc/{}/fd/{}", pid, fd));
        if (!err && dir.str().starts_with('/') && !dir.str().ends_with(" (deleted)")) {
            record_(PathUse{.path = dir.str(), .follow = true, .changes = false, .lists = true});
        }
    }
    // Each path as the process names it, while the call waits: what it
    // reads, examines, opens or runs, or changes.
    forEachPath(pid, m, [&](int dirfd, uint64 addr, Kind kind, bool follow, uint64 flags) {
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
            u.follow = (flags & m.abi->oNofollow) == 0;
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
