# ADR-0021 migration map: forbidden calls and their go++ replacements

Temporary migration aid for ADR-0021 (OS access only through go++, no
blocking calls). It is removed when the migration ends.

For each call in `src/` and `tests/` that ADR-0021 forbids: where Jolt
makes it today (file:line, at master b5a439d), the go++ API that replaces
it, and whether go++ had it already or got it in go++ branch
`adr0021-syscalls` (e0e8de4). "Added" means added on that branch. Headers:
`<gopp/syscall.hpp>` (`gopp::syscall`), `<gopp/os.hpp>`,
`<gopp/sys/unix.hpp>` (`gopp::unix`, library `gopp/x/sys`, new Jolt task
`gopp.sys`), `<gopp/term.hpp>` (`gopp/x/term`, `gopp.term`),
`<gopp/pty.hpp>` (`gopp/x/pty`, `gopp.pty`). Jolt's build files don't link
the three new libraries yet; the first migration step that needs one adds it.

Conventions that matter when migrating:

- Constants carry a trailing underscore (C macros): `syscall::LOCK_EX_`,
  `unix::POLLIN_`, `unix::AT_FDCWD_`, `syscall::O_CLOEXEC_`.
- `os::FileInfo::Sys()` now points to a `syscall::Stat_t` (as Go's
  `*syscall.Stat_t`), no longer a `struct stat`:
  `static_cast<const syscall::Stat_t*>(fi->Sys())->Ino`, `->Ctim.Nano()`,
  `->Mtim.Nano()`, `->Nlink`, `->Dev`. It comes from io_uring's statx.
- `unix::` re-exports everything of `syscall::` that x/sys/unix has too
  (`unix::Stat`, `unix::Flock`, `unix::LOCK_EX_`, ...), so a file can use
  one namespace.
- `syscall`'s file calls (Stat, Fstat, Read, Write, Pread, Pwrite, Openat,
  Fsync, Ftruncate) go through io_uring and park the fiber; the calls that
  wait without an io_uring operation (Flock without LOCK_NB, Wait4 without
  WNOHANG, Statfs, Poll with a timeout, the ioctls, Mount, ...) are
  `runtime::blocking` calls. `x/sys`'s own calls (Statx, Fstatat with a
  dirfd, UtimesNanoAt, ...) are blocking calls (x/sys can't reach go++'s
  io_uring internals); prefer `os`/`syscall` where they do the same.
- Prefer `os` over `syscall` wherever `os` has the operation: an
  `os::File` on a pipe, FIFO, terminal or socket is on the netpoller (reads
  park, deadlines work); `File::Fd()` takes it off the poller (puts it in
  blocking mode, as Go does), so use `File::SyscallConn()->Control(...)`
  for an fd that must stay pollable.

## POSIX and libc calls

| Forbidden call | Jolt today (examples) | go++ replacement | Status |
| --- | --- | --- | --- |
| `::open`, `::read`, `::write`, `::close` on files | src/ident/index.cpp:182,188,756; src/sec/token.cpp:146,150; src/cache/shared_store.cpp:1279; src/engine/execute.cpp:3196; tests/sandbox/helper.cpp:167 | `os::OpenFile`/`Open`/`Create`, `File::Read`/`Write`/`Close`, `os::ReadFile`/`WriteFile`; raw fds: `syscall::Open`, `Openat`, `Read`, `Write`, `Close` | os: already there; syscall: added |
| `::openat` | src/sandbox/linux.cpp:517 | `os::OpenRoot`/`Root::OpenFile`, `os::OpenInRoot`; `syscall::Openat` | Root: already there; Openat: added |
| `::pread`, `::pwrite` | src/engine/cpus.cpp:118,135; src/cache/shared_store.cpp:117,1717,1757 | `File::ReadAt`/`WriteAt`; `syscall::Pread`/`Pwrite` | ReadAt/WriteAt: already there; syscall: added |
| `::fstat`, `::stat`, `::lstat`, `::fstatat` | src/ident/index.cpp:198,364,662,699,733; src/cache/local.cpp:100 (ino/mtime/ctime ns); src/cache/shared_store.cpp:558-673; src/engine/discover.cpp:85; src/engine/machine.cpp:150; src/sec/token.cpp:369; src/engine/cpus.cpp:137,356 | `os::Stat`/`Lstat`/`File::Stat` + `Sys()` → `syscall::Stat_t`; `syscall::Stat`/`Lstat`/`Fstat`; `unix::Fstatat(dirfd, ...)`; `os::Root::Lstat` | os: there, Sys() now Stat_t (changed); syscall/unix: added |
| `::statx` (STATX_MNT_ID) | src/sandbox/linux.cpp:149 | `unix::Statx(unix::AT_FDCWD_, path, 0, unix::STATX_MNT_ID_, &stx)`, `stx.Mnt_id` | added |
| `::statvfs` | src/sandbox/linux.cpp:135 (f_flag); src/dist/nix_store.cpp:438; src/cache/local.cpp:52,60; src/cache/shared_store.cpp:52,456 | `syscall::Statfs(path, &s)` / `Fstatfs`: `s.Bavail * s.Frsize` (or `Bsize`), `s.Blocks`, `s.Flags & unix::ST_NOSUID_` (ST_RDONLY_, ST_NODEV_, ST_NOEXEC_, ST_NOATIME_, ST_NODIRATIME_, ST_RELATIME_) | added |
| `::flock` | src/engine/machine.cpp:333; src/engine/cpus.cpp:168-296; src/sec/token.cpp:200; src/cache/local.cpp:643; src/cache/shared_store.cpp:486 | `syscall::Flock(int(f->Fd()), syscall::LOCK_EX_ \| syscall::LOCK_NB_)`; LOCK_SH_, LOCK_UN_. Without LOCK_NB_ it is a blocking call (hands off the P) | added |
| `::fsync` | src/sec/token.cpp:160; src/sec/client.cpp:107 | `File::Sync`; `syscall::Fsync`/`Fdatasync` (io_uring) | Sync: already there; syscall: added |
| `::ftruncate` | src/engine/cpus.cpp:138 | `File::Truncate`; `syscall::Ftruncate`/`Truncate` | Truncate: already there; syscall: added |
| `::fchmod`, `::chmod` | src/engine/machine.cpp:325,332; src/engine/cpus.cpp:107,152; src/cache/shared_store.cpp:420; src/sec/client.cpp:101 | `File::Chmod`, `os::Chmod` (01777 is `os::ModeSticky \| 0777`); `syscall::Fchmod`/`Chmod`/`Fchmodat` | os: already there; syscall: added |
| `::utimensat` | src/cache/shared_store.cpp:764 | `os::Chtimes` (zero Time keeps one); `syscall::UtimesNano`; `unix::UtimesNanoAt` (+`unix::UTIME_OMIT_`, `AT_SYMLINK_NOFOLLOW_`) | Chtimes: already there; others: added |
| `::access` | src/ident/fingerprint.cpp:433; src/engine/machine.cpp:206; tests/sandbox/helper.cpp:592 | `unix::Access(path, unix::R_OK_ \| unix::W_OK_)` (= `syscall::Access`; Go's syscall has only F_OK, unix has R/W/X_OK); `syscall::Faccessat`/`unix::Faccessat` with AT_EACCESS_ | added |
| `::readlinkat` | src/engine/discover.cpp:118 | `os::Readlink`, `Root::Readlink` | already there |
| `::fdopendir`, `::readdir`, `::closedir` | src/engine/discover.cpp:58-73 | `os::ReadDir`, `File::ReadDir(n)` (entries' `Type()`; `Info()` lstats) | already there |
| `::rename`, `::unlink`, `::symlink` | src/sec/token.cpp:155,165; src/sandbox/linux.cpp:221,281 | `os::Rename`, `os::Remove`, `os::Symlink` | already there |
| `::mkfifo` | tests/engine/cpus_test.cpp:303; tests/acceptance/machine_caps_test.cpp:226,245; tests/acceptance/resources_test.cpp:397; tests/acceptance/cluster_test.cpp:1626 | `syscall::Mkfifo(path, 0600)` (`unix::Mkfifo`); `syscall::Mknod` | added |
| `::pipe`, `::pipe2` | tests/engine/machine_test.cpp:312; tests/acceptance/machine_caps_test.cpp:253; src/sandbox/linux.cpp:567; src/ident/run.cpp:25 | `os::Pipe()` (on the poller); raw: `syscall::Pipe2(std::span<int>(fds), syscall::O_CLOEXEC_)` | os::Pipe: already there; Pipe/Pipe2: added |
| `::dup2` | src/sandbox/linux.cpp:405 | `ProcAttr::Files`/`exec::Cmd::Stdin` (the child's fds); `syscall::Dup2`/`Dup3`/`Dup` | Files: already there; Dup*: added |
| `::fcntl` (F_SETFL O_NONBLOCK) | tests/acceptance/machine_caps_test.cpp:160 | `syscall::SetNonblock(fd, true)`; `unix::FcntlInt(fd, unix::F_GETFL_, 0)` | added |
| `::fileno` | src/ident/run.cpp:43 | `File::Fd()` (or pass the `os::File` to `exec::Cmd`) | already there |
| `::poll` | src/engine/cpus.cpp:333,474 (jobserver FIFO); tests/sandbox/netserver.hpp:97; tests/engine/cpus_test.cpp:412 | Pipes, FIFOs, ttys, sockets: an `os::File`/`net::Conn` read or write parks (deadlines with `SetReadDeadline`/`SetWriteDeadline`); other fds: `unix::Poll(fds, timeoutMs)` (`unix::PollFd`, `POLLIN_`, ...; a blocking call) | os/net: already there; Poll: added |
| `::ioctl` SIOCGIFFLAGS/SIOCSIFFLAGS | src/sandbox/linux.cpp:317,319 (loopback up) | `syscall::Socket(syscall::AF_INET_, syscall::SOCK_DGRAM_ \| syscall::SOCK_CLOEXEC_, 0)`, `unix::NewIfreq("lo")`, `unix::IoctlIfreq(s, unix::SIOCGIFFLAGS_, &ifr)`, `ifr.SetUint16(ifr.Uint16() \| unix::IFF_UP_ \| unix::IFF_RUNNING_)`, `IoctlIfreq(s, unix::SIOCSIFFLAGS_, &ifr)` | added |
| `::tcgetattr`, `::tcsetattr`, `::cfmakeraw` | src/cli/token.cpp:54,57,61 (echo off while a token is typed); tests/engine/cpus_test.cpp:405-407; tests/acceptance/resources_test.cpp:534 | `term::ReadPassword(0)` (reads a line with echo off, restores); `term::MakeRaw`/`GetState`/`Restore`; `unix::IoctlGetTermios(fd, unix::TCGETS_)`/`IoctlSetTermios(fd, unix::TCSETS_, &t)`, `unix::ECHO_` | added |
| `::isatty` | src/cli/main.cpp:142,429,474 | `term::IsTerminal(0)` | added |
| `::posix_openpt`, `::grantpt`, `::unlockpt`, `::ptsname` | tests/engine/cpus_test.cpp:399-402; tests/acceptance/resources_test.cpp:527-529; tests/acceptance/machine_caps_test.cpp:150-152 | `auto [ptmx, tty, err] = pty::Open();` (`tty->Name()` is the /dev/pts path; ptmx is on the poller); `pty::Start`, `pty::Setsize` | added (port of creack/pty) |
| `::sched_getaffinity`, `::sched_setaffinity` | src/engine/cpus.cpp:156; tests/sandbox/helper.cpp:272; tests/engine/cpus_test.cpp:551; src/sandbox/linux.cpp:402 (child) | `unix::CPUSet set; unix::SchedGetaffinity(0, &set)`, `set.Count()`/`IsSet`/`Set`/`Zero`; `unix::SchedSetaffinity` (pid 0 is the calling thread). For the sandbox child, SysProcAttr has no CPU-set field yet (sandbox redesign) | added |
| `::sysconf(_SC_NPROCESSORS_ONLN)` | src/engine/cpus.cpp:47 | No Go API: `runtime::NumCPU()` is the affinity count (as Go's); online CPUs: parse `/sys/devices/system/cpu/online` with `os::ReadFile` | not added (no Go equivalent) |
| `::getrusage` | tests/ident/index_bench_test.cpp:58 | `syscall::Getrusage(syscall::RUSAGE_SELF_, &ru)`, `ru.Utime.Nano()` | added |
| `::posix_fadvise` | tests/ident/index_bench_test.cpp:184 | `unix::Fadvise(fd, 0, 0, unix::FADV_DONTNEED_)` | added |
| `::gethostname` | src/engine/execute.cpp:62,2223; src/engine/session.cpp:446 | `os::Hostname()` | already there |
| `::getpid`, `::getuid`, `::geteuid`, `::getgid` | tests (90 files); src/sandbox/linux.cpp:558,737 | `os::Getpid`, `Getuid`, `Geteuid`, `Getgid` | already there |
| `::setenv`, `::unsetenv`, `std::getenv` | tests/main.cpp:28; tests/sandbox/helper.cpp:639; 145 `std::getenv` | `os::Setenv`, `Unsetenv`, `Getenv`/`LookupEnv` | already there |
| `::clock_gettime` | src/cache/local.cpp:122 (REALTIME); tests/sandbox/helper.cpp:221 (MONOTONIC) | `time::Now().UnixNano()`; monotonic: `time::Now()`/`time::Since` (or `runtime::nanotime()`) | already there |
| `::gmtime_r`, `std::time`, `std::strftime` | src/engine/session.cpp:962; tests/acceptance/needed_test.cpp:614 | `time::Now().UTC()`, `Time::Format` | already there |
| `::usleep`, `std::this_thread::sleep_for` | tests/sandbox/helper.cpp:428; tests/acceptance/machine_caps_test.cpp:259 | `time::Sleep` | already there |
| `::kill` | src/cache/local.cpp:79 (`kill(pid, 0)` liveness); src/sandbox/linux.cpp:439,443 (`kill(-1, ...)`) | `syscall::Kill(pid, syscall::Signal(0))` (ESRCH/EPERM as before); `syscall::Kill(-1, syscall::SIGTERM_)`; `os::FindProcess(pid)->Signal` | already there |
| `::raise` | src/engine/cpus.cpp:350 | `signal::Reset(sig)` then `syscall::Kill(syscall::Getpid(), sig)` | already there |
| `::sigaction`, `::signal`, `::sigemptyset`, `::sigaddset` | src/engine/cpus.cpp:349,412-417 (give jobserver tokens back on SIGINT/SIGTERM); tests/sandbox/helper.cpp:417,419; src/sandbox/linux.cpp:390 | `signal::Notify(c, os::Interrupt, syscall::SIGTERM_)` and a fiber that gives the tokens back and re-raises; `signal::Ignore`; `signal::Ignored`; a child gets default handlers from `ForkExec` | already there |
| `::sigprocmask`, `::sigwaitinfo`, `::sigtimedwait` | src/sandbox/linux.cpp:379,394,450,456 (PID 1 waiting for SIGCHLD with a timeout) | `signal::Notify(c, syscall::SIGCHLD_)` + `select(recv(c, ...), recv(time::After(d), ...))`, then `syscall::Wait4(-1, &ws, syscall::WNOHANG_, nullptr)`. No API for the signal mask (Go's runtime owns it; ForkExec clears it in children) | Notify/Wait4: there/added; sigprocmask: not possible (no Go API) |
| `::fork`, `::execve`, `::execl`, `::_exit` | src/sandbox/linux.cpp:381,410,572; tests/sandbox/helper.cpp:433,437 | `exec::Command`, `os::StartProcess`, `syscall::ForkExec` (+`SysProcAttr`); `syscall::Exec` (execve of this process); `os::Exit` | Exec: added; others: already there |
| `::posix_spawnp`, `::waitpid` | src/ident/run.cpp:67,83; src/sandbox/linux.cpp:429,623 | `exec::Command(...)->Output()`; `os::Process::Wait` (parks on a pidfd); `syscall::Wait4(pid, &ws, opts, &ru)` (blocking call unless WNOHANG_) | Wait4: added; exec: already there |
| `::unshare` | src/sandbox/linux.cpp:396,590,595,604 | `SysProcAttr::Unshareflags`/`Cloneflags` (+`UidMappings`/`GidMappings`); `syscall::Unshare(flags)` (CLONE_NEWUSER needs a single-threaded process, so not from a go++ program; other namespaces are fine) | Unshare: added; SysProcAttr: already there |
| `::mount`, `::umount2` | src/sandbox/linux.cpp:177-304 | `syscall::Mount(src, target, fstype, flags, data)`, `syscall::Unmount(target, syscall::MNT_DETACH_)`; flags incl. new `MS_RELATIME_`, `MS_STRICTATIME_`, `MS_UNBINDABLE_`, `MS_SILENT_`, `MS_DIRSYNC_`, `MS_MANDLOCK_` (`unix::MS_NOSYMFOLLOW_`, `MS_LAZYTIME_`) | Mount: already there; flags: added |
| `::syscall(SYS_pivot_root, ...)` | src/sandbox/linux.cpp:303 | `syscall::PivotRoot(newroot, putold)` | added |
| `::syscall(SYS_close_range, 3, ~0, 0)` | src/sandbox/linux.cpp:409 | `unix::CloseRange(3, ~uintptr(0), 0)` (ForkExec already closes all but `ProcAttr::Files`) | added |
| `::chdir` | src/sandbox/linux.cpp:302,305,322 | `os::Chdir`; `syscall::Chdir`/`Fchdir` | os: already there; syscall: added |
| `::socket`, `::connect`, `::getsockname` | tests/sandbox/netserver.hpp:32-44; tests/sandbox/helper.cpp:295-329 | `net::Dial("udp", "192.0.2.1:53")` then `conn->LocalAddr()`; `net::Dial("tcp", addr)`; for ioctls only: `syscall::Socket` | net: already there; Socket: added |
| `::bind`, `::listen`, `::accept4`, `::setsockopt` | tests/sandbox/netserver.hpp:68-100 | `net::Listen("tcp", addr + ":0")`, `Listener::Accept`, `Listener::Addr()` (net sets SO_REUSEADDR) | already there |
| `::inet_pton`, `::inet_ntop` | tests/sandbox/netserver.hpp:30,38,72 | `net::ParseIP`, `IP::String`, `netip::ParseAddr` | already there |
| `::getifaddrs`, `::freeifaddrs` | tests/sandbox/netserver.hpp:50,56 | `net::Interfaces()` (`Flags & net::FlagUp`, `net::FlagLoopback`) + `Interface::Addrs()`, or `net::InterfaceAddrs()` | already there |
| seccomp (`prctl(PR_SET_NO_NEW_PRIVS)`, `seccomp(2)`, user notification) | not in Jolt today (ADR-0021 sandbox work) | `unix::Prctl(unix::PR_SET_NO_NEW_PRIVS_, 1, 0, 0, 0)`, `unix::SockFilter`/`SockFprog`/`BPF_*_`, `unix::SeccompData` (offsets for BPF loads), `unix::SeccompSetModeFilter(flags, &prog)` (returns the listener with `SECCOMP_FILTER_FLAG_NEW_LISTENER_`), `unix::SeccompNotif`/`SeccompNotifResp`/`SeccompNotifAddfd`/`SeccompNotifSizes`, `unix::IoctlSeccompNotifRecv`/`Send`/`IDValid`/`Addfd`, `unix::SECCOMP_*_`, `unix::AUDIT_ARCH_X86_64_` | added |
| `setns(2)`, pidfds | not in Jolt today | `unix::Setns(fd, unix::CLONE_NEWNS_)`; `unix::PidfdOpen`, `unix::PidfdGetfd`; `unix::Prlimit`; `unix::Gettid` | added |
| raw `::syscall(...)` (anything else) | — | `syscall::Syscall`/`Syscall6` (blocking call) and `RawSyscall`/`RawSyscall6`; they return a nil error instead of Errno 0 | added |

## Standard library calls

| Forbidden | Jolt today | go++ replacement | Status |
| --- | --- | --- | --- |
| `std::filesystem::path` (1635 uses of `path`), `/`, `parent_path`, `filename`, `extension`, `lexically_normal`, `relative_path`, `generic_string` | everywhere | `std::string` paths and `filepath::Join`, `Dir`, `Base`, `Ext`, `Clean`, `Split`, `IsAbs`, `Rel`, `ToSlash` | already there |
| `fs::create_directories`, `create_directory` | 344 uses | `os::MkdirAll`, `os::Mkdir` | already there |
| `fs::remove_all`, `remove` | 236 + 83 | `os::RemoveAll`, `os::Remove` | already there |
| `fs::exists`, `is_regular_file`, `is_directory`, `is_symlink`, `status`, `symlink_status`, `file_type` | 188 + 80 + 61 + 42 + ... | `os::Stat`/`Lstat` → `FileMode` (`IsRegular()`, `IsDir()`, `& os::ModeSymlink`, `Type()`), `errors::Is(err, fs::ErrNotExist)` | already there |
| `fs::directory_iterator` | 77 | `os::ReadDir` (sorted) or `File::ReadDir(n)` | already there |
| `fs::recursive_directory_iterator` (+`skip_permission_denied`, `follow_directory_symlink`) | 97; src/ident/... | `filepath::WalkDir` (`fs::SkipDir`; handle a permission error in the callback; Go's walk doesn't follow directory links: resolve with `os::Stat` and walk it yourself) | already there |
| `fs::read_symlink`, `create_symlink`, `create_directory_symlink`, `create_hard_link`, `copy_symlink` | 60 + 51 + 10 + 4 + src/oci/build.cpp:976 | `os::Readlink`, `os::Symlink`, `os::Link`; copy_symlink = Readlink + Symlink | already there |
| `fs::hard_link_count` | 1 | `static_cast<const syscall::Stat_t*>(fi->Sys())->Nlink` | added (Sys() is Stat_t) |
| `fs::canonical`, `weakly_canonical`, `absolute` | 47 + 5 + 35 | `filepath::EvalSymlinks(filepath::Abs(p))`; `filepath::Abs`. `weakly_canonical` has no Go equivalent: EvalSymlinks of the longest existing prefix, then `filepath::Join` the rest | already there |
| `fs::relative`, `proximate` | 16 + src/cli/fmt.cpp:71 | `filepath::Rel` | already there |
| `fs::equivalent` | 9; tests/cache/local_test.cpp:191 | `os::SameFile(fi1, fi2)` (or compare `Stat_t::Dev`/`Ino`) | already there |
| `fs::is_empty` | 23 | directory: `os::ReadDir(p)` empty, or `File::ReadDir(1)` returns `io::EOF_`; file: `Size() == 0` | already there |
| `fs::permissions`, `perms`, `perm_options::add/remove/replace` | 45 + 119 + 28 | `os::Chmod(p, mode)`; add/remove: `os::Stat` then `Chmod(p, fi->Mode() \| bits)` | already there |
| `fs::last_write_time(p)` getter | src/ident/fingerprint.cpp:178,493 | `fi->ModTime()` (ns), or `Stat_t::Mtim.Nano()` | already there |
| `fs::last_write_time(p, t)` setter | tests/ident/ident_test.cpp:129; tests/ident/index_test.cpp:46,269,399; tests/dist/trees_test.cpp:163; tests/acceptance/inspect_test.cpp:268 | `os::Chtimes(p, time::Time{}, mtime)` (zero atime keeps it); `syscall::UtimesNano` | already there |
| `fs::file_size` | 12 | `fi->Size()` | already there |
| `fs::temp_directory_path` | 35 | `os::TempDir()`; `os::MkdirTemp`, `os::CreateTemp` | already there |
| `fs::rename` | 22 | `os::Rename` | already there |
| `fs::copy_file` (+`overwrite_existing`) | src/download/download.cpp:365; src/engine/session.cpp:3349; src/dist/stage.cpp:153 | `os::Open` + `os::OpenFile(dst, O_WRONLY_\|O_CREATE_\|O_TRUNC_, perm)` + `io::Copy(*dst, *src)`: `File::ReadFrom` uses `copy_file_range(2)`, which reflinks on btrfs/XFS. Go has no CopyFile | already there |
| `fs::copy(..., recursive)` | src/download/download.cpp:363 | `os::CopyFS(dst, *os::DirFS(src))` (fails on existing files, unlike fs::copy) | already there |
| `fs::space` | not used | `syscall::Statfs` | added |
| `<fstream>` (`ifstream` 140, `ofstream` 246, `fstream` 3), `std::getline` | everywhere | `os::ReadFile`, `os::WriteFile`, `os::OpenFile` + `bufio::NewScanner`/`NewWriter` | already there |
| `std::cout`, `std::cerr`, `std::cin` | 22 + 18 + 3 | `fmt::Fprintf(os::Stdout, ...)`, `fmt::Println`, `bufio::NewScanner(os::Stdin)` | already there |
| `std::thread`, `std::mutex`, `std::condition_variable`, `std::this_thread::sleep_for` | 20 + 20 + 2 + 29 | `go`, `sync::Mutex`/`RWMutex`/`WaitGroup`/`Cond`, channels, `time::Sleep` | already there |
| `std::chrono::steady_clock`, `system_clock` | 126 + 29 | `time::Now()`, `time::Since`, `time::Until` (monotonic), `Time::UnixNano` | already there |
| `std::random_device` | 9; src/cache/local.cpp:75 | `crypto/rand` (`rand::Read`) for seeds; go++ has no `math/rand` | already there |
| `std::system`, `popen` | 2 | `exec::Command(...)->Run()`/`Output()` | already there |
| `std::tmpfile` | 1 | `os::CreateTemp` | already there |
