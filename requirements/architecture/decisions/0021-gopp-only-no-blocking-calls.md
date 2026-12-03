# ADR-0021: Use go++ for all OS access; no std::filesystem and no thread-blocking calls

- **Status:** accepted (2026-12-03)
- **Date:** 2026-12-03
- **Requirements:** none directly; serves the Scale and Local resource use
  quality attributes in `../principles.md` and affects every capability;
  builds on ADR-0001 and ADR-0003

## Context

**go++'s runtime model.** Jolt runs on go++'s fibers, which are scheduled M:N
over a fixed number of processors (Ps, `GOMAXPROCS`) with work stealing
(ADR-0001). A fiber that waits must *park*, which frees its P for other
fibers. go++ parks on channels, `sync`, timers, `context`, network I/O
(epoll) and file calls (io_uring). A call that blocks its thread without
parking keeps the P. go++'s `runtime::blocking` (Go's `entersyscall`) hands
the P to another thread for such a call. Without it, the P is lost until
sysmon takes it back, which it does only after the fiber has held it for
10 ms while other work waits (`forcePreempt` in go++'s `proc.cpp`). Until
then the fibers queued on that P don't run.

**What Jolt's code does today.** Much of `src/` reaches the OS around go++
instead of through it:

- 108 files in `src/` and 86 in `tests/` use `std::filesystem` (stat, walks,
  directory listings, copies, links, renames, and `std::filesystem::path` as
  the path type in interfaces such as `src/engine/execute.hpp`).
- Raw POSIX calls, made with no `runtime::blocking`: `open`, `read`, `pread`,
  `write`, `stat`, `statx`, `statvfs`, `flock`, `poll`, `waitpid`, `ioctl`,
  `mount`, `unshare`, `fork`, and others (`src/sandbox/linux.cpp`,
  `src/cache/shared_store.cpp`, `src/ident/index.cpp`, `src/engine/cpus.cpp`,
  `src/sec/token.cpp`, ...).
- `<fstream>` and other standard library calls that block, and one `popen`.

**What it costs.** Every such call blocks its OS thread and the P with it.
`flock` and `waitpid` can wait indefinitely; a cold `stat` or a directory
walk on a slow disk or network file system takes milliseconds per call. On
the client, which runs thousands of jobs (O1 and O2 in the vision; the
Scale quality attribute), each blocked P stalls the fibers that parse,
fingerprint, look up and dispatch. ADR-0019 measured `std::filesystem`'s
walk at 4 to 5 s of a 13 s warm index of 1M files, single-threaded, where
fibers could have spread it across processors. ADR-0010 rejected the gRPC
C++ library for the same reason: its blocking calls would block go++'s
threads instead of parking fibers.

**What go++ already has.** go++ ports Go's standard library with Go's names:
`os` (`Stat`, `Lstat`, `ReadDir`, `ReadFile`, `WriteFile`, `MkdirAll`,
`RemoveAll`, `Rename`, `Link`, `Symlink`, `Chtimes`, `CopyFS`, `OpenRoot`,
`CreateTemp`, ...), `path/filepath` (`WalkDir`, `Glob`, `Rel`, `Abs`,
`EvalSymlinks`), `os/exec`, `os/signal`, `net`, `sync`, `time`, and
`syscall`, including `Mount`, `Unmount` and `SysProcAttr` with `Cloneflags`,
`Unshareflags` and UID/GID mappings. Its file calls go through io_uring and
park the fiber.

**Platforms.** The client and workers must run on Linux, macOS and Windows
(`../principles.md`). ADR-0003 puts the macOS and Windows backends in go++.
Code that calls POSIX directly from Jolt is Linux code that each port has to
find and redo; code that calls go++ moves with go++.

## Decision

Jolt's code, in `src/` and in `tests/`, reaches the operating system only
through go++, and never calls anything that blocks its thread without
parking the fiber. Where go++ lacks something Jolt needs, it is added to
go++, not worked around in Jolt.

### Not allowed in `src/` and `tests/`

| Not allowed | Use instead (go++) |
| --- | --- |
| `<filesystem>`: all of `std::filesystem`, including `std::filesystem::path` as a path type | `os`, `io/fs`, `path/filepath`; paths are strings (`std::string`, as Jolt's other strings, note 1) |
| `<fstream>`, `<cstdio>` file I/O (`fopen`, `fread`, ...), reading or writing files or the terminal through iostreams (`std::cout`, `std::cerr`, `std::getline(std::cin, ...)`) | `os::File`, `os::ReadFile`, `bufio`, `fmt::Fprintf(os::Stdout, ...)` |
| `std::thread`, `std::jthread`, `std::async`, `std::mutex`, `std::shared_mutex`, `std::condition_variable`, `std::counting_semaphore`, `std::latch`, `std::barrier`, `std::this_thread::sleep_for` | `go`, channels, `select`, `sync`, `time::Sleep`, `context` |
| `popen`, `system`, `fork`, `exec*`, `waitpid` | `os/exec`, `syscall::StartProcess` with `SysProcAttr` |
| Direct POSIX and libc calls that touch files, processes, signals, sockets or devices (`open`, `read`, `write`, `stat`, `statx`, `statvfs`, `flock`, `poll`, `ioctl`, `mount`, `unshare`, `pivot_root`, `seccomp`, `getaddrinfo`, ...) | `os`, `syscall`, `net`, `os/signal` |

Note 1 (2026-12-03, at implementation): Jolt's interfaces use `std::string`
throughout, so a path is a `std::string` like any other string and becomes a
`gopp::string` at the go++ call (both convert through `std::string_view`).

Allowed: the standard library's computation that neither waits nor touches
the OS (containers, algorithms, `std::atomic`, `<chrono>` durations, string
formatting into memory), and third-party code that only computes, such as
BLAKE3's C library (ADR-0009).

### When go++ lacks something

1. Add it to go++ (`~/git/go++`, in Jolt as the submodule
   `third_party/go++`) under go++'s own rules: Go's name, signature and
   semantics where Go has the function (`os`, `syscall`, or a port of
   `golang.org/x/sys/unix` under `x/` for what Go keeps there), and a
   Go-style API in go++'s naming where Go has none. It parks the fiber
   (io_uring, epoll) where it can, and goes through `runtime::blocking`
   where it can't. It comes with go++ tests.
2. Update the submodule in Jolt and use it.

A missing go++ function is a blocker, as a missing go++ backend is
(ADR-0003). Jolt doesn't add a raw call, a local wrapper or a
`runtime::blocking` around a libc call "until go++ has it".

### The Linux sandbox

The sandbox's process setup (`src/sandbox/linux.cpp`, ADR-0008, ADR-0020)
moves to go++ too: the namespaces, UID/GID maps, bind mounts, `pivot_root`,
the seccomp filter and its supervisor's notification file descriptor, and
the read-only mounts of dependency artifacts. Go starts such a child through
`SysProcAttr`, whose fields the child applies between `clone` and `exec`
(`Cloneflags`, `Unshareflags`, `Chroot`, `UidMappings`); what `SysProcAttr`
lacks is added to go++, either as more such fields or as `syscall`
functions that a re-executed `jolt` calls inside the new namespaces before
it executes the job's command (as runc does). Which of the two is go++'s
design choice. Jolt then contains no raw system calls at all.

### Enforcement

A check in the build fails when a file in `src/` or `tests/` includes
`<filesystem>`, `<fstream>` or `<thread>`, or names a symbol from the
table above. While the migration runs, the check reads a list of the files
not yet migrated and skips them; the list only shrinks, and a new file is
never added to it. The migration is done when the list is empty.

## Alternatives considered

- **Keep the standard library and wrap blocking calls in
  `runtime::blocking`:** rejected. It frees the P, but each call still takes
  an OS thread for its duration, so a parallel walk of 1M files needs as many
  threads as calls in flight; io_uring needs none. It leaves `std::filesystem`
  paths and POSIX calls that each macOS and Windows port must find and
  rewrite (ADR-0003), and it is easy to forget one call, which nothing
  detects.
- **Allow `std::filesystem` for path manipulation only (`path`, `/`,
  `parent_path`, `lexically_normal`):** rejected. It doesn't block, but it
  keeps two path types side by side, a conversion at every go++ call, and
  `<filesystem>` included everywhere, which makes a blocking call one line
  away and the check harder to write. `path/filepath` does the same.
- **A Jolt-local layer of OS helpers (`src/util/...`):** rejected. It is the
  platform shim ADR-0003 rules out, would duplicate go++'s `os` and drift
  from it, and Go users already know go++'s API.
- **Exempt the sandbox's post-fork child, which runs no go++ runtime:**
  rejected. The child is where Jolt's most Linux-specific calls are; keeping
  them raw keeps Jolt Linux-only exactly where the macOS and Windows sandboxes
  will differ most, and leaves Jolt with system calls the check must allow.
- **Apply the rule to new code only:** rejected. The existing calls are where
  the stalls are, and a rule that half the code breaks isn't followed.
- **Exempt the tests:** rejected. The tests run on go++'s fibers, many at once
  in `jolt.verify`, and their helpers end up in `src/` when reused.

## Consequences

- **Fibers don't stall.** A file call parks its fiber and frees its P, so
  parsing, fingerprinting, cache lookups and dispatch keep running while
  files are read and processes are waited for. Walks such as the workspace
  index (ADR-0019) can spread across processors.
- **Portability moves with go++.** When go++ gains macOS and Windows backends
  (ADR-0003), Jolt's file, process and network code needs no changes; only
  Jolt's own OS-specific logic (what the sandbox does, not how it calls the
  kernel) does.
- **Migration work.** About 108 files in `src/` and 86 in `tests/` change,
  including interfaces that take `std::filesystem::path`. It is tracked as
  follow-up work and done area by area, each step building and passing the
  tests of the areas it touches.
- **go++ work comes first.** Known gaps include `flock`, `statx`, `statvfs`
  (Go's `syscall.Flock`, `syscall.Statfs`, `unix.Statx`), `pivot_root`,
  seccomp filters and user notification, `ioctl`, and whatever `SysProcAttr`
  needs for the sandbox. Each lands in go++ with its tests, then in Jolt
  through a submodule update; ADR-0003's blocker rule applies.
- **The sandbox's design changes** in how it starts the child (above). Its
  observable behavior (SANDBOX-001 to SANDBOX-003) doesn't change, and its
  tests must keep passing.
- **Static-initialization trap.** go++ forbids parking inside a function-local
  `static` initializer or `std::call_once`. Any code that reads files or
  runs a process to initialize a static (with `std::ifstream`, which doesn't
  park) must move that work under `sync::Once` when it switches to go++'s
  `os`.
- **How we would know it is wrong:** a go++ function that Jolt needs and that
  go++ can't reasonably provide (a vendor API with no Go equivalent), or a
  measured slowdown where io_uring's per-call cost exceeds a plain blocking
  call (go++ benchmarked io_uring against epoll for sockets and kept epoll;
  file calls haven't been measured in Jolt). Either would call for a narrower
  rule in a new ADR.
