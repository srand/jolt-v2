# Jolt on Windows x86-64

Status: milestone 1 (cross-compiling `jolt` and the test program for
`windows-amd64-gcc`, running the tests under wine) in progress on the
branch of this port. The client and workers run on Linux, macOS and Windows
(`requirements/product/vision.md`); the scheduler and the shared cache run
on Linux only. go++ (`third_party/go++`) runs on Windows since its own port
(`third_party/go++/docs/windows-port.md`): runtime, syscall, os, os/exec,
os/signal, net, crypto, net/http, x/grpc, x/protobuf, the codecs and x/term;
not x/pty, which is Linux's, and of x/sys only the beginning of its windows
package that this port added (go++ branch `jolt-windows-xsys`: LockFileEx,
UnlockFileEx, GetDiskFreeSpaceEx, GlobalMemoryStatusEx,
GetActiveProcessorCount).

A missing go++ backend is a blocker in go++, never a platform shim in Jolt
(vision). Where Jolt needs something on Windows that go++ doesn't have yet,
the Windows code fails with an error that names it, and the gap is listed
below.

## Building and running

The Windows build uses the new Jolt, as go++'s does; the legacy build
(`build.jolt`) stays Linux's. `jolt.workspace` has a configuration
`windows-amd64-gcc` (`os = "windows"`, `exec { os = "linux" }`) whose
toolchain `mingw` (`rules/windows.rules`) is go++'s GCC 16 for MinGW-w64
with the UCRT (`third_party/go++/nix/windows.nix`). The workspace's Nix
shell provides it only with `JOLT_WINDOWS=1` in the environment, so that
Linux's builds neither build the cross GCC nor carry it in their Nix
environment (DIST-005):

```sh
JOLT_WINDOWS=1 artifacts/jolt/bin/jolt build -j 6 jolt.cli@windows-amd64-gcc jolt.tests@windows-amd64-gcc
# the tests under wine (go++'s shell has wine); give the scope 12G at least
nix-shell third_party/go++/nix/windows.nix --run \
  'wine .jolt/out/windows-amd64-gcc/jolt.tests/bin/jolt.tests.exe --gtest_brief=1'
```

The first build with `JOLT_WINDOWS=1` builds the cross toolchain and its
static libraries (googletest, zlib, OpenSSL, the codecs) as go++'s
`nix/windows.nix` does. The programs link fully statically
(`-static`): they need only Windows' own DLLs. They keep the UCRT's malloc:
mimalloc replaces musl's (ADR-0016), which Windows doesn't have. Code
generators run on the execution platform: `rule.jolt.proto` builds
protoc-gen-gopp with `@exec`.

## Source layout

As in go++: platform code lives in files named for the platform.

- `*_linux.cpp` and the sandbox's `linux.cpp`, `seccomp.cpp` and
  `record.cpp` are Linux's; the Windows build leaves them out
  (`jolt.lib` in `jolt.build`).
- `*_windows.cpp` are Windows's, inside `#if defined(_WIN32)`, so that
  Linux's builds, which glob `src/*/*.cpp`, compile them to nothing.
- Small differences inside a portable file use `#if defined(_WIN32)`.
- `src/files/sys.hpp` holds the file system calls below go++'s os package
  that differ: on Linux go++'s syscall functions themselves (`Stat_t`,
  `Stat`, `Lstat`, `Fstat`, `Flock`, `statfs`, `kill(pid, 0)`), so that
  Linux's code and cost stay as they were; on Windows what go++ offers
  (`sys_windows.cpp`): `Flock` is LockFileEx over the whole file, as Go's
  cmd/go locks files, `SpaceOf` GetDiskFreeSpaceEx.
- The test program's Linux-only tests skip on Windows with the reason
  (`#if defined(_WIN32)` `GTEST_SKIP()`); the test files of what is Linux's
  alone (the seccomp filter, Nix, the shared cache's store, the index's
  benchmark) aren't in the Windows test program. Tests of the shared
  cache's server skip (`JOLT_SKIP_WITHOUT_SHARED_CACHE`), as do those that
  need the sandbox (`sandbox::Unavailable()`).

## Milestones

### 1. jolt and jolt.tests cross-compile and run under wine

- [x] Configuration `windows-amd64-gcc`, the `mingw` toolchain, the cross
  GCC in `shell.nix` behind `JOLT_WINDOWS=1`.
- [x] `jolt.lib` and `jolt.cli` without x/sys and x/pty on Windows;
  BLAKE3's Win64 assembly.
- [x] The sandbox (`src/sandbox/windows.cpp`): not implemented. A job never
  runs without a sandbox (SANDBOX-001 rule 1): `sandbox::Unavailable()`
  names what is missing and `sandbox::Run` fails every job with it, before
  its command starts.
- [x] The shared cache's store (`shared_store_windows.cpp`): Linux only, as
  the product's scope says; `SharedStore::Open` fails.
- [x] Dockerfile RUN steps (`oci/run.cpp`): their overlay layer is Linux's.
- [x] The test program for Windows; tests of Linux's facilities skip with
  the reason, those that need the sandbox skip with its error.
- [x] File locks, free space, the machine's memory and CPUs through
  go++'s x/sys/windows.

### 2. The Windows sandbox (ADR-0008, "Windows (partial)")

What SANDBOX-001 rules 1, 9, 15, 17, 18, SANDBOX-002 rules 1, 6, 11, 14,
SANDBOX-003 rule 2 and SANDBOX-009 rule 7 ask of Windows:

- Each job's command runs with an AppContainer token (a restricted token,
  SANDBOX-002 rule 6) in a job object with
  `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, the CPU affinity of the CPUs it was
  given and `NUMBER_OF_PROCESSORS` their count (SANDBOX-002 rule 14).
- Its output, temp and home directories and a staging directory with
  per-job copies of its inputs and dependency artifacts (cloned where the
  volume can, copied otherwise; SANDBOX-001 rule 17, ADR-0020) get an ACL
  entry for the AppContainer's SID; workspace files are copied, never
  re-ACLed. Its own directories are at their real paths (rule 18).
- Environment: SANDBOX-001 rule 9 with `USERPROFILE`, `SystemRoot` and
  `NUMBER_OF_PROCESSORS`; no `USER` or `LOGNAME`.
- The `NUL` device (SANDBOX-002 rule 1); `HKLM\SYSTEM` and `HKLM\SOFTWARE`
  readable, registry writes denied, an empty `HKEY_CURRENT_USER` (rule 11).
- Time limit: `CTRL_BREAK_EVENT`, then the job object terminated 10 s
  later (SANDBOX-003 rule 2).
- caps.sandbox: accepted, counted in the fingerprint, the job runs like any
  other (SANDBOX-009 rule 7).
- Blocked accesses don't fail the job and aren't named (SANDBOX-001 rule
  15).

go++ needs, in its `syscall` (as Go's `x/sys/windows` and
`internal/syscall/windows` have them): AppContainer profiles
(`CreateAppContainerProfile`, `DeriveAppContainerSidFromAppContainerName`),
`SECURITY_CAPABILITIES` and the process-thread attribute list for it in
`StartProcess`, job objects (`CreateJobObject`,
`SetInformationJobObject`, `AssignProcessToJobObject`,
`TerminateJobObject`), ACLs (`SetNamedSecurityInfo`, `SetEntriesInAcl`),
restricted tokens (`CreateRestrictedToken`), the registry, and a way to
start a process suspended and assign it to the job before it runs.

The other Linux-only parts that milestone 2 settles, as they decide how a
job runs and how the local cache is kept:

- File locks (`files::Flock`): LockFileEx, which can't lock a directory,
  which the local cache's staging directories are locked as (their
  locks fail on Windows: who may remove a stage another process uses is
  open), and whose locks are mandatory rather than advisory.
- The local cache's owner-only ACL and read-only files (CACHE-001 rules 2
  and 16), the token file's ACL check (SEC-001 rule 10).
- Block cloning on ReFS (`FSCTL_DUPLICATE_EXTENTS_TO_FILE`) for copies of
  dependency artifacts (ENGINE-004 rule 15).
- Done in milestone 1 with x/sys/windows: free disk space
  (GetDiskFreeSpaceEx) for the caches' default limits, the machine's
  memory (GlobalMemoryStatusEx) for ENGINE-005's memory check and its
  logical CPUs of every processor group (GetActiveProcessorCount).
- File identities in `files::Stat_t`: `Fstat` has the file index
  (GetFileInformationByHandle); `Stat` and `Lstat` have none, as go++'s
  FileInfo keeps it to itself; stamps use the size and modification time
  (Windows has no change time).

### 3. The terminal, the worker and the client end to end

- The console: x/term on the console's handles (done for the status line
  and the terminal checks: `os::Stdout->Fd()` rather than 1), ENGINE-006's
  status line and live output on the console with virtual terminal
  sequences, the token prompt without echo (`cli/token.cpp`'s `NoEcho` is
  Linux's: x/term changes echo only together with line input).
- Processes: a job object instead of a process group for what a toolchain
  probe or a host program starts (`ident/run.cpp` kills the process alone
  on Windows), Ctrl-C and `CTRL_BREAK_EVENT` (ENGINE-003), make's
  jobserver as a named semaphore (ENGINE-005; FIFOs are refused on
  Windows).
- The worker (DIST-002): `%ProgramData%\jolt\worker.conf`, msvc
  installations from vswhere, a service stop; no Nix (DIST-005 rule 9).
- The client without Nix (DIST-005 rule 14), `PATH` lists with `;`.
- An end-to-end build of a C++ task with msvc and with mingw on Windows.

## Status

Milestone 1, from Linux, under wine 11 (each googletest suite in a wine
process of its own, 600 s at most), on 2026-12-13:

| | tests |
| --- | --- |
| run | 3223 (292 suites, none crashed or timed out) |
| passed | 1824 |
| skipped | 984: 735 need the sandbox, 117 the shared cache's server, 15 Linux's facilities, 117 a program the tests don't find under wine (g++, go, rustc, zig, newuidmap, ...) |
| failed | 415 |

go++'s tests of x/sys/windows (`GoXSysWindows.*` in gopp.tests.windows):
4 of 4 pass under wine.

What fails is milestone 3's (and, for staging, milestone 2's):

- Paths: Jolt uses `filepath`, whose separator is `\` on Windows, for
  paths that are `/`-separated by definition: the paths of recipes and
  their command lines (DSL-003: the same result on every OS), pkg-config's
  paths of a Linux system image, OCI layers' paths, `file://` URIs of the
  LSP. Those need go++'s `path` (or `filepath.ToSlash`) where the path
  isn't the machine's.
- Tests that write workspaces for the configuration `linux-amd64-gcc`,
  whose toolchain (g++) Windows doesn't have; tests that need host
  programs that are Linux programs here (git, cmake, ninja through wine).
- Staging a job's inputs fails with "Broken pipe" before the sandbox's
  error: staging on Windows is milestone 2's (per-job copies, ADR-0020).
- Unix permissions: the secrets' and the token file's mode checks
  (SANDBOX-007, SEC-001 rule 10), the executable bit (IDENT-001 says no
  file is executable on Windows; tests expect Linux's), read-only files.
- Hangs under wine, go++'s to look into: once in two runs the test
  program didn't exit after `ContractDIST004`'s tests had all passed; the scheduler's
  `ServerDIST004.S01` waited forever for the scheduler to stop (the
  scheduler's tests are no longer in the Windows test program).
