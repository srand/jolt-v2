// The Linux sandbox (ADR-0008), on go++ only (ADR-0021). The client starts
// its own executable again as the sandbox's PID 1 ("__jolt-sandbox-init"),
// with SysProcAttr's Cloneflags: new user, mount, PID, network, UTS, IPC and
// cgroup namespaces. That fresh process sets up the file system with go++'s
// syscall functions (Mount, PivotRoot, ...), starts the command with
// ForkExec in a nested user namespace, waits for it, and exits with its exit
// code; when it exits, the kernel kills every process left in the namespace.
#include "sandbox/sandbox.hpp"

#include "sandbox/seccomp.hpp"

#include <gopp/bytes.hpp>
#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/sys/unix.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <vector>

namespace jolt::sandbox {

using namespace gopp;
namespace unix = gopp::unix;

namespace {

constexpr const char* initArg = "__jolt-sandbox-init";
// Probe's child, in the sandbox's namespaces, and the process that child
// starts in the command's nested user namespace, which only exits.
constexpr const char* probeArg = "__jolt-sandbox-probe";
constexpr const char* probeNestedArg = "__jolt-sandbox-probe-nested";
// The command's first process, which installs the seccomp filter that
// detects violations, hands its listener to the init and becomes the
// command (execMain).
constexpr const char* execArg = "__jolt-sandbox-exec";
// The descriptor of the pipe on which it hands the listener over.
constexpr int listenerPipe = 3;
constexpr int setupFailed = 125;  // the init's exit code when the sandbox couldn't be set up

// The errno an error of go++ holds, as the C library's text: the messages
// stay those of the C library (strerror) whatever go++ says.
int errnoOf(const error& err) {
    if (!err) return 0;
    if (const auto* e = errors::As<syscall::Errno>(err)) return e->Code;
    return EIO;
}

std::string errText(const error& err) { return std::strerror(errnoOf(err)); }

std::string readText(std::string_view path) {
    auto [b, err] = os::ReadFile(path);
    if (err) return {};
    return std::string(asStringView(b));
}

// ---- the spec, written by the client and read by the init

void put(std::string& o, const std::string& s) {
    o += std::to_string(s.size());
    o += ':';
    o += s;
    o += '\n';
}

struct specReader {
    std::string_view in;

    std::string get() {
        std::size_t n = 0;
        auto [p, ec] = std::from_chars(in.data(), in.data() + in.size(), n);
        if (ec != std::errc()) n = 0;
        in.remove_prefix(std::min(in.size(), static_cast<std::size_t>(p - in.data()) + 1));  // the length and ':'
        std::string s(in.substr(0, n));
        in.remove_prefix(std::min(in.size(), n + 1));  // the value and '\n'
        return s;
    }
    long long num() {
        std::string s = get();
        long long v = 0;
        std::from_chars(s.data(), s.data() + s.size(), v);
        return v;
    }
};

std::string encodeSpec(const Spec& s, const std::string& prog) {
    std::string o;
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
    put(o, s.tmp_at);
    put(o, s.home_at);
    put(o, std::to_string(s.watched.size()));
    for (const auto& w : s.watched) put(o, w);
    put(o, s.scratch);
    put(o, std::to_string(s.cpus.size()));
    for (int c : s.cpus) put(o, std::to_string(c));
    put(o, std::to_string(s.timeout ? s.timeout->count() : -1));
    put(o, std::to_string(s.grace.count()));
    put(o, s.network ? "1" : "0");
    put(o, s.detect ? "1" : "0");
    put(o, s.root);
    return o;
}

struct ReadSpec {
    Spec spec;
    std::string prog;
};

ReadSpec decodeSpec(std::string_view text) {
    specReader in{text};
    ReadSpec r;
    r.prog = in.get();
    for (long long n = in.num(); n > 0; --n) r.spec.argv.push_back(in.get());
    for (long long n = in.num(); n > 0; --n) {
        std::string k = in.get();
        r.spec.env.emplace_back(k, in.get());
    }
    r.spec.cwd = in.get();
    for (long long n = in.num(); n > 0; --n) {
        std::string p = in.get();
        bool writable = in.get() == "1";
        r.spec.mounts.push_back(Mount{p, writable, in.get()});
    }
    r.spec.tmp = in.get();
    r.spec.home = in.get();
    r.spec.tmp_at = in.get();
    r.spec.home_at = in.get();
    for (long long n = in.num(); n > 0; --n) r.spec.watched.push_back(in.get());
    r.spec.scratch = in.get();
    for (long long n = in.num(); n > 0; --n) r.spec.cpus.push_back(static_cast<int>(in.num()));
    if (long long t = in.num(); t >= 0) r.spec.timeout = std::chrono::milliseconds(t);
    r.spec.grace = std::chrono::milliseconds(in.num());
    r.spec.network = in.get() == "1";
    r.spec.detect = in.get() == "1";
    r.spec.root = in.get();
    return r;
}

// ---- paths, as std::filesystem saw them

// The number of elements of a path, as std::filesystem::path counts them:
// the root, each name, and an empty name after a trailing separator.
std::ptrdiff_t depthOf(std::string_view p) {
    std::ptrdiff_t n = p.starts_with('/') ? 1 : 0;
    for (std::size_t i = 0; i < p.size();) {
        std::size_t j = p.find('/', i);
        if (j == std::string_view::npos) j = p.size();
        if (j > i) ++n;
        i = j + 1;
    }
    if (p.size() > 1 && p.ends_with('/')) ++n;
    return n;
}

// root/p, for an absolute or relative path p.
std::string under(std::string_view root, std::string_view p) { return filepath::Join(root, p).str(); }

bool isDir(std::string_view p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir();
}

bool isSymlink(std::string_view p) {
    auto [fi, err] = os::Lstat(p);
    return !err && (fi->Mode() & os::ModeSymlink) != 0;
}

// The path with every symbolic link resolved, if it exists.
std::optional<std::string> canonical(std::string_view p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return std::nullopt;
    auto [real, err2] = filepath::EvalSymlinks(abs);
    if (err2) return std::nullopt;
    return real.str();
}

// ---- the init

struct SetupError {
    std::string message;
};

[[noreturn]] void fail(const std::string& what, const error& err) { throw SetupError{what + ": " + errText(err)}; }

void check(const error& err, const std::string& what) {
    if (err) fail(what, err);
}

// The flags of the mount that holds path, which an unprivileged bind mount
// must keep when it is remounted read-only.
uintptr lockedFlags(const std::string& path) {
    syscall::Statfs_t st;
    if (syscall::Statfs(path, &st)) return 0;
    uintptr f = 0;
    if (st.Flags & unix::ST_NOSUID_) f |= syscall::MS_NOSUID_;
    if (st.Flags & unix::ST_NODEV_) f |= syscall::MS_NODEV_;
    if (st.Flags & unix::ST_NOEXEC_) f |= syscall::MS_NOEXEC_;
    if (st.Flags & unix::ST_NOATIME_) f |= syscall::MS_NOATIME_;
    if (st.Flags & unix::ST_NODIRATIME_) f |= syscall::MS_NODIRATIME_;
    if (st.Flags & unix::ST_RELATIME_) f |= syscall::MS_RELATIME_;
    return f;
}

// The id of the host mount that holds path; nothing if the kernel can't say.
std::optional<std::uint64_t> mountId(const std::string& path) {
    unix::Statx_t st;
    if (unix::Statx(unix::AT_FDCWD_, path, 0, unix::STATX_MNT_ID_, &st) || !(st.Mask & unix::STATX_MNT_ID_)) return std::nullopt;
    return st.Mnt_id;
}

void makeDirs(const std::string& p) {
    if (error err = os::MkdirAll(p, 0777); err && !isDir(p)) fail("can't create the directory " + p + " in the sandbox", err);
}

// An empty file at path, if there is none.
error touch(const std::string& path, int flag, os::FileMode perm) {
    auto [f, err] = os::OpenFile(path, flag | os::O_CREATE_, perm);
    if (err) return err;
    f->Close();
    return nullptr;
}

// Mounts host path at root/at (root/path if at is empty), read-only unless
// writable.
void bindMount(const std::string& root, const std::string& path, bool writable, const std::string& at = {}) {
    std::string target = under(root, at.empty() ? path : at);
    if (isDir(path)) {
        makeDirs(target);
    } else {
        makeDirs(filepath::Dir(target).str());
        // Read-only, so that a mount point that already exists in a
        // read-only mount above it can be used as it is.
        if (error err = touch(target, os::O_RDONLY_, 0644)) fail("can't create the mount point " + path + " in the sandbox", err);
    }
    check(syscall::Mount(path, target, "", syscall::MS_BIND_, ""), "can't mount " + path + " into the sandbox");
    uintptr flags = syscall::MS_REMOUNT_ | syscall::MS_BIND_ | syscall::MS_NOSUID_ | lockedFlags(path) | (writable ? 0 : syscall::MS_RDONLY_);
    check(syscall::Mount("", target, "", flags, ""), "can't make the mount of " + path + " read-only");
}

// The paths of the sandbox that setUp mounts or creates: those its mounts
// appear at, a link's and the file it resolves to, and the system paths it
// makes itself (SANDBOX-001, SANDBOX-002), cleaned.
std::vector<std::string> madePaths(const Spec& s, const std::vector<Mount>& all) {
    std::vector<std::string> out = {"/tmp", "/var/tmp", "/proc", "/dev", "/sys/devices/system/cpu", filepath::Clean(s.cwd).str()};
    if (!s.network) out.push_back("/etc/hosts");
    for (const auto& m : all) {
        out.push_back(filepath::Clean(m.at.empty() ? m.path : m.at).str());
        if (m.at.empty() && isSymlink(m.path)) {
            if (auto target = canonical(m.path)) out.push_back(*target);
        }
    }
    return out;
}

// Shows an image's root file system (SANDBOX-008) in the sandbox's empty
// root: each entry of the image's directory at the sandbox path `at` is
// mounted read-only at its path, a symbolic link recreated with its target,
// except the paths that setUp mounts or creates itself (made), which it
// leaves to them, and the directories on the way to them, which are created
// in the root and shown the same way, entry by entry. So the mounts of the
// job find their mount points, and everything else is the image's,
// read-only. Devices, FIFOs and sockets of the image aren't shown.
void showImage(const std::string& root, const std::string& image, const std::string& at, const std::vector<std::string>& made) {
    const std::string dir = under(image, at);
    auto [entries, err] = os::ReadDir(dir);
    if (err) fail("can't read the image's directory " + at, err);
    for (const auto& e : entries) {
        const std::string p = filepath::Join(at, e->Name()).str();
        bool exact = false, below = false;
        for (const auto& m : made) {
            if (m == p) exact = true;
            else if (m.starts_with(p + "/")) below = true;
        }
        if (exact) continue;
        const std::string src = under(image, p);
        auto [fi, lerr] = os::Lstat(src);
        if (lerr) continue;
        if (below) {
            // A link or a file on the way is replaced by the directories the
            // mounts need.
            if (fi->IsDir()) {
                makeDirs(under(root, p));
                showImage(root, image, p, made);
            }
            continue;
        }
        if (fi->Mode() & os::ModeSymlink) {
            auto [target, rerr] = os::Readlink(src);
            if (rerr) fail("can't read the image's link " + p, rerr);
            check(os::Symlink(target, under(root, p)), "can't create the image's link " + p + " in the sandbox");
            continue;
        }
        if (fi->IsDir() || fi->Mode().IsRegular()) bindMount(root, src, false, p);
    }
}

void setUp(const Spec& s) {
    std::string root = under(s.scratch, "root");
    makeDirs(root);
    // A private mount tree, so nothing propagates to the host.
    check(syscall::Mount("", "/", "", syscall::MS_REC_ | syscall::MS_PRIVATE_, ""), "can't make the mounts private");
    check(syscall::Mount("tmpfs", root, "tmpfs", syscall::MS_NOSUID_ | syscall::MS_NODEV_, ""), "can't mount the sandbox's root");
    // With an image's root file system, its files first, read-only, around
    // the paths of the mounts below (SANDBOX-008).
    if (!s.root.empty()) {
        std::vector<Mount> all = s.mounts;
        all.push_back(Mount{s.tmp, true, s.tmp_at});
        all.push_back(Mount{s.home, true, s.home_at});
        if (s.network) {
            for (const auto& f : NetworkFiles()) all.push_back(Mount{f, false});
        }
        showImage(root, s.root, "/", madePaths(s, all));
    }

    // /tmp and /var/tmp are the private temp directory. They come first, so
    // that allowed paths below /tmp on the host are mounted on top of them.
    for (const char* t : {"/tmp", "/var/tmp"}) {
        std::string target = under(root, t);
        makeDirs(target);
        check(syscall::Mount(s.tmp, target, "", syscall::MS_BIND_, ""), "can't mount the temp directory");
    }
    // Then every allowed path, parents before the paths below them.
    std::vector<Mount> all = s.mounts;
    all.push_back(Mount{s.tmp, true, s.tmp_at});
    all.push_back(Mount{s.home, true, s.home_at});
    // With the machine's network, what name resolution and TLS trust read
    // (SANDBOX-004).
    if (s.network) {
        for (const auto& f : NetworkFiles()) all.push_back(Mount{f, false});
    }
    // A symbolic link is a symbolic link in the sandbox too, to the file it
    // resolves to, which is mounted instead: programs such as a relocatable
    // compiler find their files through the path they really are at.
    for (auto& m : all) {
        if (!isSymlink(m.path)) continue;
        auto target = canonical(m.path);
        if (!target) continue;
        // One shown at a fixed path is the file it resolves to there.
        if (!m.at.empty()) {
            m.path = *target;
            continue;
        }
        std::string link = under(root, m.path);
        makeDirs(filepath::Dir(link).str());
        if (auto [fi, err] = os::Lstat(link); err) {
            check(os::Symlink(*target, link), "can't create the link " + m.path + " in the sandbox");
        }
        m.path = *target;
    }
    // By where they appear in the sandbox.
    auto depth = [](const Mount& m) { return depthOf(m.at.empty() ? m.path : m.at); };
    std::stable_sort(all.begin(), all.end(), [&](const Mount& a, const Mount& b) { return depth(a) < depth(b); });
    // A path that a directory mounted above it already shows, from the same
    // mount of the host and as writable or not, isn't mounted again: fewer
    // mounts, and none below a directory's mount, which a sandbox started
    // inside this one couldn't bind (the kernel refuses a bind that would
    // uncover what a locked mount hides).
    std::map<std::string, std::pair<std::uint64_t, bool>> mounted;  // path -> mount id, writable
    // Devices below /dev, such as a jobserver (ENGINE-005), go into the
    // sandbox's own /dev, once it is there.
    std::vector<Mount> devices;
    auto inDev = [](const Mount& m) {
        std::string p = filepath::Clean(m.path).str();
        return m.at.empty() && filepath::IsAbs(p) && p.starts_with("/dev/");
    };
    for (const auto& m : all) {
        if (inDev(m)) {
            devices.push_back(m);
            continue;
        }
        if (!m.at.empty()) {
            bindMount(root, m.path, m.writable, m.at);
            continue;
        }
        auto id = mountId(m.path);
        bool shown = false;
        for (std::string p = filepath::Dir(m.path).str(); id;) {
            if (auto it = mounted.find(p); it != mounted.end()) {
                shown = it->second.first == *id && it->second.second == m.writable;
                break;
            }
            std::string up = filepath::Dir(p).str();
            if (up == p) break;
            p = up;
        }
        if (shown) continue;
        bindMount(root, m.path, m.writable);
        mounted[filepath::Clean(m.path).str()] = {id.value_or(0), m.writable};
    }

    // /proc of the new PID namespace, and a minimal /dev (SANDBOX-002).
    makeDirs(under(root, "proc"));
    check(syscall::Mount("proc", under(root, "proc"), "proc", syscall::MS_NOSUID_ | syscall::MS_NODEV_ | syscall::MS_NOEXEC_, ""),
          "can't mount /proc");
    makeDirs(under(root, "dev"));
    // Not sticky and world-writable, tmpfs's default, as the host's /dev
    // isn't either: in such a directory the kernel refuses an O_CREAT open,
    // as a shell's > makes, of a device the job doesn't own.
    check(syscall::Mount("tmpfs", under(root, "dev"), "tmpfs", syscall::MS_NOSUID_ | syscall::MS_NOEXEC_, "mode=755"), "can't mount /dev");
    for (const char* dev : {"/dev/null", "/dev/zero", "/dev/random", "/dev/urandom"}) {
        std::string target = under(root, dev);
        touch(target, os::O_WRONLY_ | os::O_TRUNC_, 0666);
        check(syscall::Mount(dev, target, "", syscall::MS_BIND_, ""), std::string("can't mount ") + dev + " into the sandbox");
    }
    for (auto [link, to] : {std::pair{"/dev/fd", "/proc/self/fd"}, std::pair{"/dev/stdin", "/proc/self/fd/0"},
                            std::pair{"/dev/stdout", "/proc/self/fd/1"}, std::pair{"/dev/stderr", "/proc/self/fd/2"}}) {
        check(os::Symlink(to, under(root, link)), std::string("can't create ") + link);
    }
    makeDirs(under(root, "dev/shm"));
    check(syscall::Mount("tmpfs", under(root, "dev/shm"), "tmpfs", syscall::MS_NOSUID_ | syscall::MS_NODEV_, ""), "can't mount /dev/shm");
    for (const auto& m : devices) bindMount(root, m.path, m.writable);

    // /etc/hosts holds only localhost (SANDBOX-002), unless the job has the
    // machine's network, which mounted the machine's (SANDBOX-004).
    if (!s.network) {
        makeDirs(under(s.scratch, "etc"));
        os::WriteFile(under(s.scratch, "etc/hosts"), std::string_view("127.0.0.1 localhost\n::1 localhost\n"), 0666);
        makeDirs(under(root, "etc"));
        touch(under(root, "etc/hosts"), os::O_WRONLY_ | os::O_TRUNC_, 0666);
        check(syscall::Mount(under(s.scratch, "etc/hosts"), under(root, "etc/hosts"), "", syscall::MS_BIND_, ""), "can't mount /etc/hosts");
    }
    // Of /sys only /sys/devices/system/cpu, whose online, possible and
    // present files list the CPUs the job was given, or the machine's
    // (SANDBOX-002, ADR-0008).
    {
        std::string list;
        if (s.cpus.empty()) {
            list = readText("/sys/devices/system/cpu/online");
        } else {
            std::vector<int> cpus = s.cpus;
            std::sort(cpus.begin(), cpus.end());
            for (std::size_t i = 0; i < cpus.size();) {
                std::size_t j = i;
                while (j + 1 < cpus.size() && cpus[j + 1] == cpus[j] + 1) ++j;
                list += (list.empty() ? "" : ",") + (j == i ? std::to_string(cpus[i]) : std::format("{}-{}", cpus[i], cpus[j]));
                i = j + 1;
            }
            list += "\n";
        }
        if (!list.empty()) {
            const std::string dir = under(s.scratch, "cpu");
            makeDirs(dir);
            for (const char* f : {"online", "possible", "present"}) os::WriteFile(under(dir, f), std::string_view(list), 0644);
            bindMount(root, dir, false, "/sys/devices/system/cpu");
        }
    }
    // /etc/passwd and /etc/group list only the user and group jolt, 1000,
    // whose home is the job's (SANDBOX-002); in an image's root, the
    // image's own (SANDBOX-008).
    if (s.root.empty()) {
        makeDirs(under(s.scratch, "etc"));
        makeDirs(under(root, "etc"));
        for (auto [name, text] : {std::pair<std::string, std::string>{"passwd", std::format("jolt:x:1000:1000:jolt:{}:/bin/sh\n", s.home_at.empty() ? s.home : s.home_at)},
                                  std::pair<std::string, std::string>{"group", "jolt:x:1000:\n"}}) {
            const std::string at = "etc/" + name;
            os::WriteFile(under(s.scratch, at), std::string_view(text), 0644);
            bindMount(root, under(s.scratch, at), false, "/" + at);
        }
    }

    // The working directory exists even if nothing in it is allowed: an
    // empty directory then (CXX-001).
    makeDirs(under(root, s.cwd));

    // Into the new root, read-only.
    check(syscall::Chdir(root), "can't enter the sandbox's root");
    check(syscall::PivotRoot(".", "."), "can't switch to the sandbox's root");
    check(syscall::Unmount(".", syscall::MNT_DETACH_), "can't detach the host's root");
    check(syscall::Chdir("/"), "can't enter the sandbox's root");
    check(syscall::Mount("", "/", "", syscall::MS_REMOUNT_ | syscall::MS_BIND_ | syscall::MS_RDONLY_ | syscall::MS_NOSUID_ | syscall::MS_NODEV_, ""),
          "can't make the sandbox's root read-only");

    // The private loopback (SANDBOX-001); a job with the machine's network
    // has the machine's interfaces instead (SANDBOX-004).
    if (!s.network) {
        auto [sock, err] = syscall::Socket(syscall::AF_INET_, syscall::SOCK_DGRAM_ | syscall::SOCK_CLOEXEC_, 0);
        if (err) fail("can't bring up the sandbox's loopback", err);
        auto [ifr, err2] = unix::NewIfreq("lo");
        if (!err2) err2 = unix::IoctlIfreq(sock, unix::SIOCGIFFLAGS_, &ifr);
        if (!err2) {
            ifr.SetUint16(static_cast<uint16>(ifr.Uint16() | unix::IFF_UP_ | unix::IFF_RUNNING_));
            err2 = unix::IoctlIfreq(sock, unix::SIOCSIFFLAGS_, &ifr);
        }
        syscall::Close(sock);
        check(err2, "can't bring up the sandbox's loopback");
    }

    check(syscall::Chdir(s.cwd), "can't enter the working directory " + s.cwd);
}

// The exit code of a process that ended with status ws.
int exitCode(syscall::WaitStatus ws) { return ws.Exited() ? ws.ExitStatus() : 128 + ws.Signal().value; }

int init(std::string_view specFile) {
    auto [text, rerr] = os::ReadFile(specFile);
    if (rerr) return setupFailed;
    ReadSpec rs = decodeSpec(asStringView(text));
    const Spec& s = rs.spec;
    // Setup errors go to a file in the scratch directory, opened before the
    // host's file system disappears.
    auto [errFile, eerr] = os::OpenFile(under(s.scratch, "setup-error"), os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0600);
    // Where it says that the command passed its time limit (SANDBOX-003).
    auto [timeoutFile, terr] = os::OpenFile(under(s.scratch, "timed-out"), os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0600);
    // Where it lists the violations it detects (SANDBOX-001 rules 6 and 8).
    auto [violationsFile, verr] = os::OpenFile(under(s.scratch, "violations"), os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0600);
    auto report = [&](const std::string& msg) {
        if (!eerr) errFile->Write(as_bytes(msg));
    };
    auto record = [&](const Violation& v) {
        if (!verr) violationsFile->Write(as_bytes(seccomp::Encode(v)));
    };
    // What the job may write, as the machine's paths resolve, and the
    // machine's root (an image's, for a job in one), where the supervisor
    // looks up whether a path the job can't see exists: both before the
    // machine's file system is out of reach.
    const std::vector<std::string> writable = seccomp::WritablePaths(s);
    const std::vector<std::string> watched = seccomp::WatchedPaths(s);
    auto [hostRoot, herr] = syscall::Open(s.root.empty() ? std::string("/") : s.root,
                                          unix::O_PATH_ | syscall::O_DIRECTORY_ | syscall::O_CLOEXEC_, 0);
    if (herr) {
        report("can't open the machine's root directory: " + errText(herr));
        return setupFailed;
    }
    try {
        setUp(s);
    } catch (const SetupError& e) {
        report(e.message);
        return setupFailed;
    }
    // Every DNS query of a job without the machine's network comes here
    // (ADR-0008): it has no /etc/resolv.conf. Not for a job with
    // caps.sandbox, whose lookups just fail (SANDBOX-009).
    seccomp::DnsTrap dns(record);
    if (!s.network && s.detect) {
        if (auto why = dns.Open()) {
            report(*why);
            return setupFailed;
        }
    }

    // The command: as uid and gid 1000, which are the client's outside, in
    // a user namespace of its own (SANDBOX-002); its stdin is /dev/null,
    // and stdin, stdout and stderr, and nothing else, reach it.
    // It starts as this executable (execMain), which installs the seccomp
    // filter that sends the command's path and network calls here, hands
    // the filter's listener over on listenerPipe, and becomes the command.
    std::vector<string> argv;
    argv.push_back(string("/proc/self/exe"));
    argv.push_back(string(execArg));
    argv.push_back(string(s.network ? "1" : "0"));
    argv.push_back(string(s.detect ? "1" : "0"));
    argv.push_back(string(rs.prog));
    argv.push_back(string(rs.prog));
    for (std::size_t i = 1; i < s.argv.size(); ++i) argv.push_back(string(s.argv[i]));
    syscall::ProcAttr attr;
    for (const auto& [k, v] : s.env) attr.Env = append(attr.Env, string(k + "=" + v));
    // A plain descriptor: an os::File on a device would start the netpoller.
    auto [devnull, derr] = syscall::Open("/dev/null", syscall::O_RDONLY_ | syscall::O_CLOEXEC_, 0);
    int handover[2] = {-1, -1};
    if (error err = syscall::Pipe2(handover, syscall::O_CLOEXEC_)) {
        report("can't make the pipe the seccomp filter's listener comes through: " + errText(err));
        return setupFailed;
    }
    attr.Files = {derr ? uintptr(0) : uintptr(devnull), 1, 2, uintptr(handover[1])};
    // Unshareflags, not Cloneflags: the child makes the namespace itself and
    // writes its maps through /proc/self, as the probe's child must (its
    // /proc is of another PID namespace, where the child's pid isn't its).
    syscall::SysProcAttr sys;
    sys.Unshareflags = syscall::CLONE_NEWUSER_;
    sys.UidMappings = {syscall::SysProcIDMap{1000, 0, 1}};
    sys.GidMappings = {syscall::SysProcIDMap{1000, 0, 1}};
    // The command's pidfd, which the wait below polls.
    int pidfd = -1;
    sys.PidFD = &pidfd;
    attr.Sys = &sys;
    // Only the CPUs the job was given (ENGINE-005, SANDBOX-002): this
    // thread's, which the command starts on and inherits. This init runs
    // its main on this thread, which no fiber of the runtime moves off.
    if (!s.cpus.empty()) {
        unix::CPUSet cpus;
        for (int c : s.cpus) cpus.Set(c);
        if (unix::SchedSetaffinity(0, &cpus)) return setupFailed;
    }
    auto [cmd, serr] = syscall::ForkExec("/proc/self/exe", argv, &attr);
    if (!derr) syscall::Close(devnull);
    syscall::Close(handover[1]);
    if (serr) {
        syscall::Close(handover[0]);
        std::string msg = std::format("can't run {}, which isn't in the sandbox or isn't a program: {}\n", rs.prog, errText(serr));
        os::Stderr.Write(as_bytes(msg));
        return 127;
    }
    // "ok <descriptor>" of the listener in the command's first process, or
    // why it couldn't install the filter. That process waits in its execve,
    // which the filter sends here, until the listener is taken below.
    std::string said;
    for (;;) {
        std::array<byte, 256> buf;
        auto [n, rerr] = syscall::Read(handover[0], buf);
        if (rerr && errors::Is(rerr, syscall::EINTR_)) continue;
        if (rerr || n <= 0) break;
        said.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
        if (said.find('\n') != std::string::npos) break;
    }
    syscall::Close(handover[0]);
    int listener = -1;
    if (said.starts_with("ok ")) {
        int remote = -1;
        std::from_chars(said.data() + 3, said.data() + said.size(), remote);
        auto [fd, gerr] = unix::PidfdGetfd(pidfd, remote, 0);
        if (gerr) {
            report("can't take the seccomp filter's listener from the command: " + errText(gerr));
            syscall::Kill(cmd, syscall::SIGKILL_);
            return setupFailed;
        }
        listener = fd;
    } else if (said.starts_with("nested")) {
        // Inside another sandbox's job: its supervisor checks the calls.
    } else if (said.starts_with("none")) {
        // A job with caps.sandbox: no listener, so that the sandboxes it
        // starts install their own (SANDBOX-009).
    } else {
        // The command's first process says why and exits; its exit code
        // tells the client to read the reason (setupFailed).
        report(said.empty() ? std::string("the command's first process ended before it installed the seccomp filter") : said);
    }
    seccomp::Supervisor supervisor(listener, hostRoot, writable, watched, record);

    // PID 1 reaps every process until the command exits. Past its time
    // limit, every process of the job gets SIGTERM, and those still running
    // grace later SIGKILL (SANDBOX-003); kill(-1) from PID 1 reaches each
    // process of the namespace but itself. It waits on this thread with
    // poll(2) on the command's pidfd, which wakes when the command exits,
    // and every reapEvery for the processes the command left behind that
    // exited: no SIGCHLD and no timer, so that go++'s scheduler, which
    // os/signal and time would start, never runs in this short-lived process.
    // The same poll wakes for each call the seccomp filter sends here, which
    // the supervisor answers at once, and for each DNS query.
    constexpr std::int64_t reapEvery = 100;  // ms
    enum { running, terminating, killing } phase = running;
    std::optional<std::int64_t> deadline;  // runtime::nanotime() ns
    if (s.timeout) deadline = runtime::nanotime() + std::chrono::nanoseconds(*s.timeout).count();
    std::int64_t reaped = 0;  // when it last reaped, runtime::nanotime() ns
    bool exited = true;      // whether to reap now: the pidfd is readable, or reapEvery passed
    for (;;) {
        if (exited || runtime::nanotime() - reaped >= reapEvery * 1000000) {
            reaped = runtime::nanotime();
            for (;;) {
                syscall::WaitStatus ws;
                auto [w, werr] = syscall::Wait4(-1, &ws, syscall::WNOHANG_, nullptr);
                if (werr) {
                    if (errors::Is(werr, syscall::EINTR_)) continue;
                    return setupFailed;
                }
                if (w == 0) break;
                if (w == cmd) return exitCode(ws);
            }
        }
        std::int64_t wait = std::max<std::int64_t>(0, reapEvery - (runtime::nanotime() - reaped) / 1000000);
        if (deadline) {
            std::int64_t left = *deadline - runtime::nanotime();
            if (left <= 0) {
                if (phase == running) {
                    if (!terr) timeoutFile->Write(as_bytes(std::string_view("1")));
                    syscall::Kill(-1, syscall::SIGTERM_);
                    phase = terminating;
                    deadline = runtime::nanotime() + std::chrono::nanoseconds(s.grace).count();
                } else {
                    syscall::Kill(-1, syscall::SIGKILL_);
                    phase = killing;
                    deadline.reset();
                }
                continue;
            }
            wait = std::min(wait, (left + 999999) / 1000000);
        }
        std::vector<unix::PollFd> fds = {{.Fd = pidfd, .Events = unix::POLLIN_}};
        if (listener >= 0) fds.push_back({.Fd = listener, .Events = unix::POLLIN_});
        for (int d : dns.Fds()) fds.push_back({.Fd = d, .Events = unix::POLLIN_});
        unix::Poll(fds, static_cast<int>(wait));
        exited = (fds[0].Revents & unix::POLLIN_) != 0;
        for (std::size_t i = 1; i < fds.size(); ++i) {
            if (!fds[i].Revents) continue;
            if (fds[i].Fd == listener) {
                // POLLHUP: no process is left that the filter applies to.
                if (!(fds[i].Revents & unix::POLLIN_) || !supervisor.Handle()) {
                    syscall::Close(listener);
                    listener = -2;
                }
            } else {
                dns.Handle(fds[i].Fd);
            }
        }
    }
}

// The command's first process, in the sandbox (see init): installs the
// seccomp filter (without the network calls for a job with the machine's
// network), says "ok <listener>" on listenerPipe, and executes the command,
// whose execve the init already answers. For a job with caps.sandbox
// (SANDBOX-009) the filter only refuses calls and has no listener, and it
// says "none".
int execMain(int argc, char** argv) {
    if (argc < 6) return setupFailed;
    const bool network = std::string_view(argv[2]) == "1";
    const bool detect = std::string_view(argv[3]) == "1";
    auto say = [](std::string_view msg) {
        syscall::Write(listenerPipe, as_bytes(msg));
        syscall::Close(listenerPipe);
    };
    if (error err = unix::Prctl(unix::PR_SET_NO_NEW_PRIVS_, 1, 0, 0, 0)) {
        say("can't set no_new_privs for the seccomp filter that detects violations: " + errText(err));
        return setupFailed;
    }
    std::vector<unix::SockFilter> program = seccomp::Program(network, detect);
    unix::SockFprog prog{.Len = static_cast<uint16>(program.size()), .Filter = program.data()};
    auto [listener, err] = unix::SeccompSetModeFilter(detect ? unix::SECCOMP_FILTER_FLAG_NEW_LISTENER_ : 0, &prog);
    if (!err && !detect) {
        say("none\n");
    } else if (err && errors::Is(err, syscall::EBUSY_)) {
        // A filter with a listener is installed already: this sandbox runs
        // inside a job of another Jolt's, whose supervisor gets this one's
        // calls and checks them against what its own job may use. The
        // kernel allows one listener per chain of filters.
        say("nested\n");
    } else if (err) {
        say("can't install the seccomp filter that detects violations, which needs Linux 5.5 or newer with seccomp user notification: " +
            errText(err));
        return setupFailed;
    } else {
        say(std::format("ok {}\n", listener));
    }
    std::vector<string> args;
    for (int i = 5; i < argc; ++i) args.push_back(string(argv[i]));
    std::vector<string> env;
    for (const auto& e : os::Environ()) env.push_back(e);
    error xerr = syscall::Exec(argv[4], args, env);
    std::string msg = std::format("can't run {}, which isn't in the sandbox or isn't a program: {}\n", argv[4], errText(xerr));
    os::Stderr.Write(as_bytes(msg));
    return 127;
}

// prog as the sandbox finds it on PATH; inside root, an image's root file
// system on this machine, if given (SANDBOX-008).
std::optional<std::string> findOnPath(const std::string& prog, const std::vector<std::pair<std::string, std::string>>& env,
                                      const std::string& root) {
    if (prog.find('/') != std::string::npos) return prog;
    for (const auto& [k, v] : env) {
        if (k != "PATH") continue;
        std::size_t start = 0;
        while (start <= v.size()) {
            std::size_t colon = v.find(':', start);
            if (colon == std::string::npos) colon = v.size();
            if (colon > start) {
                std::string cand = filepath::Join(v.substr(start, colon - start), prog).str();
                if (auto [fi, err] = os::Stat(root.empty() ? cand : under(root, cand)); !err && fi->Mode().IsRegular()) return cand;
            }
            start = colon + 1;
        }
    }
    return std::nullopt;
}

// ---- the probe

// Starts this executable again, as probeNestedArg, which only exits, with
// sys; the error of starting it, nil once it has exited.
error tryStart(const syscall::SysProcAttr& sys) {
    std::vector<string> argv = {string("/proc/self/exe"), string(probeNestedArg)};
    syscall::ProcAttr attr;
    attr.Sys = &sys;
    auto [pid, err] = syscall::ForkExec("/proc/self/exe", argv, &attr);
    if (err) return err;
    syscall::WaitStatus ws;
    while (true) {
        auto [w, werr] = syscall::Wait4(pid, &ws, 0, nullptr);
        if (!werr || !errors::Is(werr, syscall::EINTR_)) break;
    }
    return nullptr;
}

// Probe's child, in the namespaces Run's init gets: what init does with
// them, and the command's nested user namespace. It prints the step that
// failed and its errno.
int probeChild(std::string_view tmpfsAt) {
    using S = ProbeResult::Step;
    auto failed = [](S step, const error& err) {
        os::Stdout.Write(as_bytes(std::format("{} {}\n", static_cast<int>(step), errnoOf(err))));
        return 1;
    };
    // As setUp: a private mount tree, and a tmpfs; the namespace goes away
    // with this process. Not on /: a process whose root a mount covers
    // counts as chrooted, and may create no user namespace.
    if (error err = syscall::Mount("", "/", "", syscall::MS_REC_ | syscall::MS_PRIVATE_, "")) return failed(S::PrivateMounts, err);
    if (error err = syscall::Mount("tmpfs", tmpfsAt, "tmpfs", syscall::MS_NOSUID_ | syscall::MS_NODEV_, "")) return failed(S::Tmpfs, err);
    // As init's command: uid and gid 1000 in a nested user namespace.
    syscall::SysProcAttr sys;
    sys.Unshareflags = syscall::CLONE_NEWUSER_;
    sys.UidMappings = {syscall::SysProcIDMap{1000, 0, 1}};
    sys.GidMappings = {syscall::SysProcIDMap{1000, 0, 1}};
    if (error err = tryStart(sys)) {
        // Which of the two failed.
        syscall::SysProcAttr userns;
        userns.Unshareflags = syscall::CLONE_NEWUSER_;
        if (error e = tryStart(userns)) return failed(S::NestedUserNamespace, e);
        return failed(S::NestedIdMaps, err);
    }
    return 0;
}

// The namespaces Run's init is started in; one with the machine's network
// keeps the machine's network namespace (SANDBOX-004).
constexpr uintptr initFlags = syscall::CLONE_NEWUSER_ | syscall::CLONE_NEWNS_ | syscall::CLONE_NEWPID_ | syscall::CLONE_NEWUTS_ |
                              syscall::CLONE_NEWIPC_ | syscall::CLONE_NEWCGROUP_ | syscall::CLONE_NEWNET_;

}  // namespace

std::vector<std::string> NetworkFiles() {
    std::vector<std::string> out;
    std::set<std::string> seen;
    auto add = [&](const std::string& p) {
        if (seen.insert(p).second) out.push_back(p);
    };
    for (const char* f : {"/etc/resolv.conf", "/etc/hosts", "/etc/nsswitch.conf", "/etc/ssl/certs"}) {
        auto [fi, err] = os::Stat(f);
        if (err) continue;
        add(f);
        if (!fi->IsDir()) continue;
        // The files the directory's symbolic links name, as the system's
        // CA bundle's certificates, wherever they are.
        auto dir = canonical(f);
        if (!dir) continue;
        filepath::WalkDir(*dir, [&](std::string_view path, const ptr<fs::DirEntry>& d, error werr) -> error {
            if (werr || !d) return nullptr;  // what can't be read is skipped
            if ((d->Type() & os::ModeSymlink) == 0) return nullptr;
            auto target = canonical(path);
            if (!target) return nullptr;
            auto [rel, rerr] = filepath::Rel(*dir, *target);
            if (!rerr && rel != ".." && !rel.str().starts_with("../")) return nullptr;  // inside the directory, mounted with it
            add(*target);
            return nullptr;
        });
    }
    return out;
}

std::optional<int> InitMain(int argc, char** argv) {
    if (argc < 2) return std::nullopt;
    std::string_view arg = argv[1];
    if (arg == initArg && argc >= 3) return init(argv[2]);
    if (arg == probeArg && argc >= 3) return probeChild(argv[2]);
    if (arg == probeNestedArg) return 0;
    if (arg == execArg) return execMain(argc, argv);
    return std::nullopt;
}

namespace {

template <typename T>
std::optional<T> readSysctl(const char* path) {
    auto [b, err] = os::ReadFile(path);
    if (err) return std::nullopt;
    std::string_view s = asStringView(b);
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n')) s.remove_prefix(1);
    T v{};
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p == s.data()) return std::nullopt;
    return v;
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
    auto [self, xerr] = os::Readlink("/proc/self/exe");
    if (xerr) return {S::Fork, errnoOf(xerr)};
    // Where the tmpfs goes: a directory every machine and sandbox has.
    const char* tmpfsAt = isDir("/tmp") ? "/tmp" : "/dev";
    auto cmd = os::exec::Command(self, string(probeArg), string(tmpfsAt));
    cmd->Env = {string("JOLT_SANDBOX_INIT=1")};
    // As Run starts the init: this user as root in a new user namespace
    // that owns the other namespaces.
    std::vector<syscall::SysProcIDMap> uidMap = {syscall::SysProcIDMap{0, os::Getuid(), 1}};
    std::vector<syscall::SysProcIDMap> gidMap = {syscall::SysProcIDMap{0, os::Getgid(), 1}};
    syscall::SysProcAttr attr;
    attr.Cloneflags = initFlags;
    attr.UidMappings = uidMap;
    attr.GidMappings = gidMap;
    attr.Pdeathsig = syscall::SIGKILL_;
    cmd->SysProcAttr = attr;
    auto [out, err] = cmd->Output();
    if (!cmd->ProcessState) {
        // It didn't start: which step failed, tried one at a time.
        syscall::SysProcAttr plain;
        if (error e = tryStart(plain)) return {S::Fork, errnoOf(e)};
        syscall::SysProcAttr sys;
        sys.Cloneflags = syscall::CLONE_NEWUSER_;
        if (error e = tryStart(sys)) return {S::UserNamespace, errnoOf(e)};
        sys.UidMappings = uidMap;
        sys.GidMappings = gidMap;
        if (error e = tryStart(sys)) return {S::IdMaps, errnoOf(e)};
        return {S::Namespaces, errnoOf(err)};
    }
    if (cmd->ProcessState->ExitCode() == 0) return {};
    int step = 0, errnum = 0;
    std::string_view s = asStringView(out);
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), step);
    if (ec == std::errc() && p < s.data() + s.size() && *p == ' ') {
        auto [p2, ec2] = std::from_chars(p + 1, s.data() + s.size(), errnum);
        if (ec2 == std::errc() && step > 0 && step <= static_cast<int>(S::NestedIdMaps)) return {static_cast<S>(step), errnum};
    }
    return {S::Fork, ECHILD};  // it ended without saying which step failed
}

HostFacts ReadHostFacts() {
    HostFacts h;
    h.apparmor_restrict_unprivileged_userns = readSysctl<int>("/proc/sys/kernel/apparmor_restrict_unprivileged_userns");
    h.unprivileged_userns_clone = readSysctl<int>("/proc/sys/kernel/unprivileged_userns_clone");
    h.max_user_namespaces = readSysctl<long>("/proc/sys/user/max_user_namespaces");
    if (auto [exe, err] = os::Readlink("/proc/self/exe"); !err) h.exe = exe.str();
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
    // Under sync::Once, not a static's initializer: the probe parks.
    static sync::Once once;
    static std::optional<std::string> why;
    once.Do([] { why = Diagnose(Probe(), ReadHostFacts()); });
    return why;
}

std::string ViolationsText(const std::vector<Violation>& violations) {
    std::string out;
    for (const auto& v : violations) {
        out += out.empty() ? "the sandbox forbids what it tried: " : ", ";
        if (v.access == "connect") out += "connect to " + v.target;
        else if (v.access == "lookup") out += "look up " + v.target;
        else out += v.access + " " + v.target;
    }
    return out;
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
    Result res;
    if (auto why = Unavailable()) {
        res.error = *why;
        return res;
    }
    if (spec.argv.empty()) {
        res.error = "no command";
        return res;
    }
    auto prog = findOnPath(spec.argv[0], spec.env, spec.root);
    if (!prog) {
        res.error = std::format("{}: not found on the job's PATH", spec.argv[0]);
        // A program of the machine that the job may not run, such as a
        // host program its rule doesn't use (SANDBOX-001 S06); not
        // reported for a job with caps.sandbox (SANDBOX-009).
        if (spec.root.empty() && spec.detect) {
            const std::vector<std::pair<std::string, std::string>> machine = {{"PATH", os::Getenv("PATH").str()}};
            if (auto found = findOnPath(spec.argv[0], machine, "")) res.violations.push_back({"execute", filepath::Clean(*found).str()});
        }
        return res;
    }
    os::MkdirAll(spec.scratch, 0777);
    std::string specFile = under(spec.scratch, "spec");
    os::WriteFile(specFile, std::string_view(encodeSpec(spec, *prog)), 0666);
    auto [self, xerr] = os::Readlink("/proc/self/exe");
    if (xerr) {
        res.error = std::format("can't find the jolt executable to start the sandbox: {}", errText(xerr));
        return res;
    }

    auto cmd = make_ptr<os::exec::Cmd>();
    cmd->Path = self;
    cmd->Args = {self, string(initArg), string(specFile)};
    cmd->Env = {string("JOLT_SANDBOX_INIT=1")};  // not the client's environment
    syscall::SysProcAttr attr;
    attr.Cloneflags = initFlags;
    // A network namespace of its own, with only a loopback, unless it has
    // the machine's network (SANDBOX-001, SANDBOX-004).
    if (spec.network) attr.Cloneflags &= ~syscall::CLONE_NEWNET_;
    // The init is root in its namespace, so that it keeps the capabilities
    // it sets up the sandbox with across execve; the command runs as 1000
    // in a nested namespace (see init).
    attr.UidMappings = {syscall::SysProcIDMap{0, os::Getuid(), 1}};
    attr.GidMappings = {syscall::SysProcIDMap{0, os::Getgid(), 1}};
    attr.Pdeathsig = syscall::SIGKILL_;  // the sandbox dies with its client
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
        std::string why = readText(under(spec.scratch, "setup-error"));
        if (!why.empty()) res.error = "the sandbox couldn't be set up: " + why;
    }
    // What it tried that the sandbox forbids (SANDBOX-001 rules 6 and 8).
    res.violations = seccomp::Decode(readText(under(spec.scratch, "violations")));
    // Stopped for its time limit (SANDBOX-003).
    res.timed_out = readText(under(spec.scratch, "timed-out")).starts_with('1');
    // A command that couldn't be executed says so on its output.
    if (res.exit_code == 127 && res.output.starts_with("can't run ")) res.error = res.output.substr(0, res.output.find('\n'));
    return res;
}

}  // namespace jolt::sandbox
