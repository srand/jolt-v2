// The file system calls Jolt makes below go++'s os package, where Linux and
// Windows differ (docs/windows-port.md): on Linux these are go++'s syscall
// functions and types themselves, so that Linux's code and its cost stay as
// they were; on Windows (sys_windows.cpp) what go++ offers for them.
//
// - Flock: advisory locks on open files, which the local cache, the
//   machine-wide CPU slots (ENGINE-005), the device locks (SANDBOX-007) and
//   the token file (SEC-001) take. On Windows LockFileEx over the whole
//   file (x/sys/windows), as Go's cmd/go locks files there: the lock is the
//   handle's, as flock(2)'s is the open file's, but mandatory, and a
//   directory can't be locked, which the cache's stages are locked as
//   (docs/windows-port.md).
// - Stat, Lstat, Fstat and Stat_t: a file's type, size, identity and times without
//   allocating a FileInfo. On Windows from os::Stat and os::Lstat, with
//   the type bits of S_IFMT_ and the modification time as Mtim and Ctim;
//   the file's index on its volume as Ino from Fstat alone
//   (GetFileInformationByHandle), 0 from Stat and Lstat: go++'s FileInfo
//   keeps it to itself (os::SameFile).
// - Space: the size of the file system that holds a path and the bytes
//   free on it for this user, from statfs(2); on Windows from
//   GetDiskFreeSpaceEx.
// - ProcessAlive: whether a process of that id exists, as kill(pid, 0)
//   tells; on Windows whether os::FindProcess can open it.
#pragma once

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#endif

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace jolt::files {

#if defined(_WIN32)
inline constexpr int LOCK_SH = 1;
inline constexpr int LOCK_EX = 2;
inline constexpr int LOCK_NB = 4;
inline constexpr int LOCK_UN = 8;

struct Stat_t {
    gopp::uint64 Ino = 0;
    gopp::uint32 Mode = 0;  // S_IFMT_'s type bits and the permission bits
    gopp::int64 Size = 0;
    gopp::syscall::Timespec Mtim;
    gopp::syscall::Timespec Ctim;  // the modification time: Windows has no change time to read
};

gopp::error Stat(std::string_view path, Stat_t* st);
gopp::error Lstat(std::string_view path, Stat_t* st);
gopp::error Fstat(gopp::os::File& f, Stat_t* st);
#else
inline constexpr int LOCK_SH = gopp::syscall::LOCK_SH_;
inline constexpr int LOCK_EX = gopp::syscall::LOCK_EX_;
inline constexpr int LOCK_NB = gopp::syscall::LOCK_NB_;
inline constexpr int LOCK_UN = gopp::syscall::LOCK_UN_;

using gopp::syscall::Stat_t;
using gopp::syscall::Stat;
using gopp::syscall::Lstat;
inline gopp::error Fstat(gopp::os::File& f, Stat_t* st) { return gopp::syscall::Fstat(static_cast<int>(f.Fd()), st); }
#endif

struct Space {
    std::uint64_t total = 0;  // bytes
    std::uint64_t avail = 0;  // bytes free for this user
};

inline std::optional<Space> SpaceOf(const std::string& path) {
#if defined(_WIN32)
    Space s;
    if (gopp::windows::GetDiskFreeSpaceEx(path, &s.avail, &s.total, nullptr)) return std::nullopt;
    return s;
#else
    gopp::syscall::Statfs_t st;
    if (gopp::syscall::Statfs(path, &st)) return std::nullopt;
    // The size of the blocks the counts count, as statvfs(3)'s f_frsize.
    const auto fragment = static_cast<std::uint64_t>(st.Frsize > 0 ? st.Frsize : st.Bsize);
    return Space{static_cast<std::uint64_t>(st.Blocks) * fragment, static_cast<std::uint64_t>(st.Bavail) * fragment};
#endif
}

inline bool ProcessAlive(long pid) {
    if (pid <= 0 || pid > 0x7fffffff) return false;
#if defined(_WIN32)
    auto [p, err] = gopp::os::FindProcess(static_cast<int>(pid));
    if (err) return false;
    (void)p->Release();
    return true;
#else
    auto err = gopp::syscall::Kill(static_cast<int>(pid), gopp::syscall::Signal(0));
    return !err || err == gopp::syscall::EPERM_;
#endif
}

// flock(2) on f with how (LOCK_SH or LOCK_EX, with LOCK_NB not to wait, or
// LOCK_UN). Without LOCK_NB it waits as a blocking call, which hands the
// processor to another thread meanwhile. syscall::EWOULDBLOCK_ if LOCK_NB
// and another holds it.
inline gopp::error Flock(gopp::os::File& f, int how) {
#if defined(_WIN32)
    namespace windows = gopp::windows;
    const auto h = static_cast<windows::Handle>(f.Fd());
    constexpr gopp::uint32 all = ~gopp::uint32(0);
    windows::Overlapped ol;
    // flock(2) converts a lock the file holds; LockFileEx adds one.
    const gopp::error uerr = windows::UnlockFileEx(h, 0, all, all, &ol);
    // A file that holds no lock: ERROR_NOT_LOCKED_ (wine: ERROR_LOCK_VIOLATION_).
    if (how & LOCK_UN) return uerr == windows::ERROR_NOT_LOCKED_ || uerr == windows::ERROR_LOCK_VIOLATION_ ? nullptr : uerr;
    gopp::uint32 flags = (how & LOCK_EX) ? windows::LOCKFILE_EXCLUSIVE_LOCK_ : 0;
    if (how & LOCK_NB) flags |= windows::LOCKFILE_FAIL_IMMEDIATELY_;
    auto err = windows::LockFileEx(h, flags, 0, all, all, &ol);
    return err == windows::ERROR_LOCK_VIOLATION_ ? gopp::syscall::EWOULDBLOCK_ : err;
#else
    return gopp::syscall::Flock(static_cast<int>(f.Fd()), how);
#endif
}

}  // namespace jolt::files
