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
mimalloc replaces musl's (ADR-0016), which Windows doesn't have. For the
same reason they keep the C runtime's memcpy, memmove and memcmp: the ones
of `src/mem/fast.cpp` are compiled only for x86-64 Linux. Code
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
- Jolt's paths are `/`-separated on every OS (DSL-002 rule 10):
  `src/files/paths.hpp` (`jolt::paths`) has the functions of go++'s
  `filepath` that Jolt uses, which on Linux are `filepath`'s themselves and
  on Windows return every path with `/` after the drive (`C:/ws/a.txt`):
  `Join`, `Clean`, `Dir`, `Abs`, `Rel`, `EvalSymlinks`, `WalkDir`,
  `Readlink`, `Getwd`, and `FromOS`/`ToOS` between the two forms. A file
  of Jolt's says `namespace filepath = jolt::paths;`; the OS's own code
  (the sandbox, the Linux-only files) keeps go++'s `filepath`. The OS
  accepts `/` in what Jolt hands it; where it gives a path back (the
  working directory, `%APPDATA%`, `%LOCALAPPDATA%`, `os::TempDir`), the
  path is turned into Jolt's form as it is read.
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
SANDBOX-003 rule 3 and SANDBOX-009 rule 7 ask of Windows. Part A (the
sandbox, staging, the local cache, the ACL checks) is in
`src/sandbox/windows.cpp`, `src/sandbox/windows_plan.cpp`,
`src/files/acl.cpp` and `src/cache/local.cpp`; part B (`/`-separated paths,
the jobserver as a named semaphore, no devices) is another branch's.

- [x] Each command runs with an AppContainer token of its own (a
  restricted token, SANDBOX-002 rule 6): a profile `jolt.<pid>.<n>.<random>`
  created for it and deleted when it ends; the profiles of Jolt processes
  that no longer run (a killed client or worker) are deleted when a
  process first sets up its sandbox (from the user's AppContainer
  Mappings in the registry).
- [x] In a job object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, which the
  process joins before it runs (go++'s `SysProcAttr.JobObject`), the CPU
  affinity of the CPUs given and `NUMBER_OF_PROCESSORS` their count
  (SANDBOX-002 rule 14); when the command ends the job object is
  terminated, which ends every process it started (SANDBOX-001 rule 11).
  More than the 64 CPUs of one processor group is an error for now.
- [x] ACL entries for the AppContainer's SID (`windows_plan.hpp`'s
  `Grants`): read and execute on each read-only mount (inputs, the job's
  copies of its dependency artifacts and tools, toolchain, host programs),
  inherited below a directory; write on its output, temp and home
  directories; on its working directory, and on the directories above all
  of these within the workspace, the cache and the user's home, only the
  right to see that they are there and to enter them (gcc drops an include
  directory that it can't see). A path
  that ALL APPLICATION PACKAGES may read already gets none (SANDBOX-001
  rule 15). The entries are removed when the command ends. A DACL is read,
  changed and written under a lock (this process's mutex and
  `%TEMP%\jolt-acl.lock` among processes), so that concurrent jobs don't
  lose each other's entries.
- [x] Per-job copies of dependency artifacts and tools' files
  (SANDBOX-001 rule 17, ADR-0020): `Place::copy` where Linux shows the
  cache's own files and other systems link them, as a hard link would
  share the cache file's ACL. Block cloning on ReFS
  (`FSCTL_DUPLICATE_EXTENTS_TO_FILE`) isn't used yet.
- [x] Real paths (SANDBOX-001 rule 18): no `/jolt/...` paths off Linux; a
  mount with another `at` fails the job with an error. The exception: the
  jobs of rule.cmake and rule.meson see their directories on the drive `J:`
  of their logon session (`Spec::drive`, `Spec::drive_links`), a directory
  of the stage that holds a junction for each: `J:/jolt/src`,
  `J:/jolt/build`, `J:/jolt/deps`... So a configured build directory can be
  shared by many jobs, and each edge and test is a job (CMAKE-002, CMAKE-003,
  MESON-002, MESON-003).
- [x] cmd.exe in an AppContainer starts no program that its command names
  by an absolute path without quotes, as CMake writes them: it looks at the
  root of the drive first. `sandbox::win::CmdLine` puts them in quotes, for
  a job's own command and, through the launcher that `COMSPEC` names
  (`engine/launcher.hpp`), for those that a job's programs start.
- [x] Python in the jobs of rule.cmake and rule.meson: a `sitecustomize`
  module of Jolt's on `PYTHONPATH` keeps `os.path.realpath` on `J:` and
  makes temporary directories without the ACL for the user alone, which
  shuts out an AppContainer. A Meson frozen with a Python of its own
  doesn't read it.
- [x] Environment (SANDBOX-001 rule 9, `sandbox::JobEnvironment`): `PATH`
  (`;`-separated), `USERPROFILE`, `TMPDIR`, `TEMP`, `TMP`, `LANG`, `TZ`,
  `PYTHONDONTWRITEBYTECODE`, `SystemRoot`, `NUMBER_OF_PROCESSORS`,
  `LOCALAPPDATA` (without which Windows starts no process in an
  AppContainer, and below which it sets `TEMP` and `TMP`); no
  `HOME`, `USER` or `LOGNAME`. The program is found on the job's `PATH`
  with `PATHEXT`.
- [x] The network: none, not even a loopback, without capabilities; with
  caps.network the internetClient, internetClientServer and
  privateNetworkClientServer capabilities (SANDBOX-004).
- [x] `HKLM\SYSTEM` and `HKLM\SOFTWARE` readable and
  registry writes denied (SANDBOX-002 rule 11): what an
  AppContainer gets from Windows's own ACLs; Jolt changes no registry ACL.
- [x] A logon session for each job that runs (ADR-0008,
  `sandbox/windows_session.hpp`): a helper started with
  `CreateProcessWithLogonW` starts the job, which inherits the session's
  names. No administrator is needed.
- [x] The `NUL` device (SANDBOX-002 rule 15): Windows Server's DACL has no
  entry for application packages, so that an AppContainer's open of it is
  denied, whatever the access. There the helper serves a pipe in its place
  (`NulServer`). go, cargo, cmake (libuv) and Jolt's own helpers open it
  for the programs they start.
- [x] Named pipes (SANDBOX-002 rule 16): in the session `\\.\pipe\` leads
  to the AppContainer's own `LOCAL`.
- [x] node's `lstat` of the drive's root, which a job can't see: jobs that
  run node set `NODE_PRESERVE_SYMLINKS` and `NODE_PRESERVE_SYMLINKS_MAIN`.
- [ ] An objcopy that lists zstd in its `--help` but was built without it,
  as that of some MinGW builds, fails `cxx.split_debug` (CXX-015 asks
  `--help` alone); `cxx.compress_debug = false` avoids it.
- [ ] Java's `Path.toRealPath` lists every directory above a file, which a
  job can't: javac prints an `AccessDeniedException` when it closes a jar
  of its class path, after it compiled, and succeeds.
- [ ] The programs of CMake and Meson projects carry the time they were
  linked, so that two builds of one aren't byte-identical (CMAKE-001 S11):
  the rules' own links pass `--no-insert-timestamp`.
- [ ] zig on Windows Server asks the mount manager for its own path, which
  Windows denies there.
- [x] rustc sets `LIB` for the linker to what it finds of Visual Studio
  itself: a launcher as `link` sets the toolchain's (`JOLT_LAUNCH_LIB`).
- [x] Directories of the workspace and of the stage that hold an input can
  be listed (`Spec::listed`), as go, cargo and python need.
- [x] Time limit (SANDBOX-003 rule 3): `CTRL_BREAK_EVENT` to the command's
  process group (`CREATE_NEW_PROCESS_GROUP`), then the job object
  terminated `grace` (10 s) later.
- [x] caps.sandbox (SANDBOX-009 rule 7): accepted, in the fingerprint, the
  job runs like any other (Windows detects no violations to turn off).
- [x] Audits (SANDBOX-011 rule 7): `--audit` and `audit = true` are
  accepted, and a build that audits runs its jobs as one that doesn't.
- [x] Without AppContainers or job objects (Windows before 8, wine:
  `CreateAppContainerProfile` is `E_NOTIMPL`) `sandbox::Unavailable()`
  names the facility, and every job fails with it before its command
  starts (SANDBOX-001 rule 1).
- [x] The local cache's staging directories (CACHE-001 rule 16): Windows
  can't lock a directory, so each is held through a lock file beside it,
  `jobs/<stage>.stage-lock`, locked before the directory appears and
  removed after it; `ReclaimStages` removes a stage whose lock it can
  take, and a lock file whose stage is gone. No handle stays open on the
  stage, which let Windows refuse its rename: "can't stage the job:
  Broken pipe" was `ERROR_SHARING_VIOLATION` (32) read as `EPIPE`.
- [x] The local cache's owner-only ACL (CACHE-001 rule 3): a protected DACL
  of its owner, SYSTEM and the Administrators group, set when another has
  access; its files read-only (rule 17) through go++'s `Chmod`.
- [x] Secrets and the token file (SANDBOX-007 rule 2, S06; SEC-001 rule
  11): one whose ACL grants any access to a user or group other than its
  owner, SYSTEM and the Administrators group is refused, naming the file
  and the user or group (go++'s `SID::LookupAccount`, branch
  `jolt-windows-lookupaccount`) and saying to run
  `icacls <path> /inheritance:r /grant:r <owner>:F`. `jolt login` writes
  the token file with such an ACL.

What only a real Windows can verify (wine has no AppContainers, keeps no
ACL but its Unix mode bits, no job limits, no `CTRL_BREAK_EVENT` to a
group), so the tests that need the sandbox skip with
`sandbox::Unavailable()`'s reason under wine: SANDBOX-001 S14 (an
undeclared path is denied, the job succeeds) and S16 (a job can't change
its copy of a dependency artifact), SANDBOX-002 S08 (the registry), the
time limit's sequence (SANDBOX-003 rule 3), the CPU affinity, the network
capabilities (SANDBOX-004), the AppContainer profile's deletion and the
leftovers' (ADR-0008), and SANDBOX-007 S06 with BUILTIN\Users (under wine
the decision is unit-tested; `MachineTest.SANDBOX007_S06...` skips when the
file system keeps no such entry).

The entry to enter a directory is set through a handle (`SetSecurityInfo`
of a kernel object): Windows then drops the DACL's mark that its entries
came by automatic inheritance (`AI` in SDDL), which grants and denies
nothing.
Keeping it takes `SetKernelObjectSecurity`, which go++ doesn't have yet.

Still open: a link among a job's staged inputs to a directory that is
staged after it, which Windows makes a link to a file (the caches and the
worker's trees make the directory first); block cloning; processor groups
beyond 64 CPUs; toolchains
outside `C:\Program Files` get an inherited entry on their whole tree per
command, which costs time on large trees.

### 3. The terminal, the worker and the client end to end

go++ branch `jolt-windows-console` (from f7fad55): x/sys/windows's
`GetConsoleMode` and `SetConsoleMode` with the console's input and output
modes, and `<gopp/sys/windows/svc.hpp>` (services), with
`runtime::QueueSignal`.

- [x] The console (ENGINE-006 rules 14, 26, 28): `cli::Terminal`
  (`src/cli/console.cpp`) turns on `ENABLE_VIRTUAL_TERMINAL_PROCESSING` on
  jolt's stdout and stderr where they are consoles, so that the status line
  and the colours of jobs' output (red stderr, grey stdout `\x1b[90m`,
  none with `NO_COLOR`) show, and puts each handle's mode back when jolt
  ends, also when an interrupt ends it after jolt build took it
  (`engine::AtSignalExit(f, last)`, after the status line is erased). A
  console that refuses the mode (before Windows 10) counts as no terminal:
  jolt prints to it as to a file, without escape codes. A Ctrl-C that ends
  another command (no build) leaves the console's mode as jolt set it.
- [x] The token prompt without echo (SEC-001 rule 13, S09): `cli::NoEcho`
  clears the console input's `ENABLE_ECHO_INPUT` alone, keeping line
  input (`jolt login`, `jolt token import`).
- [x] Processes (ENGINE-003 rules 10 and 14): what `ident::Output` starts
  with `own_group` (toolchain probes, git, the Nix programs) runs in a
  console process group of its own (`CREATE_NEW_PROCESS_GROUP`, so that
  the console's Ctrl-C doesn't reach it) and a job object of its own,
  which `TerminateJobObject` ends with everything it started when its
  context is done. Ctrl-C and Ctrl-Break reach jolt build as SIGINT
  (go++'s console control handler), as do console close, log-off and
  shutdown as SIGTERM. (Make's jobserver as a named semaphore: milestone 2
  part B, ENGINE-005 rule 23.)
- [x] The worker (DIST-002): `%ProgramData%\jolt\worker.conf` by default,
  in Jolt's `/` form (rule 1); no gcc or clang pairs detected on Windows
  (rule 5), and the go, rustc and cargo, zig, python3 and perl on a
  `;`-separated `PATH` with `PATHEXT`'s extensions (`ident::FindOnPath`);
  no Nix (DIST-005 rule 10); a service stop or shutdown, or Ctrl-C, stops
  it as SIGTERM and SIGINT do on Linux (rule 11): run by the service
  control manager it connects to it (`svc::Start`) and reports itself
  stopped with its exit code when it ends.
- [x] msvc installations found with vswhere (CXX-009, DIST-002 rule 5,
  DSL-005 rule 8): `src/ident/msvc.cpp` runs
  `%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe`,
  reads each installation's default MSVC tools version and its cl.exe's
  version, and the newest Windows SDK under the registry's `KitsRoot10`
  (`msvc_windows.cpp`, 64-bit view, then 32-bit); the executor gives the
  compiles and links the directories as `/I` and `/LIBPATH:`
  (`${toolchain.msvc_includes}`, `${toolchain.msvc_libpaths}`). A
  definition's `cl` brings the MSVC version whose `bin` directory holds
  it (rule 5); a worker reports one msvc per target architecture it has
  tools for, with the target as its triple (rule 7); the discovery is kept
  in `toolchain-specs/` under rule 8's key and stamps
  (`CachedDiscoverMsvc`: vswhere.exe's and the tools' file IDs through
  `files::Fstat`, `%ProgramData%`'s `_Instances`, the default version
  files, `KitsRoot10` and the Kits' `Include` and `Lib` directories), and
  `ProgramStamp` reads the running jolt with `os::Executable` on Windows,
  so that kept discoveries work there at all (IDENT-003). Tested
  on Linux against fake trees whose vswhere.exe and cl.exe are the test
  program (`tests/ident/msvc_fake.hpp`), including builds whose jobs run
  the fake cl.exe and lib.exe; under wine, the registry and
  `%ProgramFiles(x86)%`. What only a real Windows with Visual Studio
  proves: the real vswhere.exe's JSON and cl.exe's banner, a real compile
  and link with the found directories (no `INCLUDE`/`LIB`), cross tools
  (`Hostx64\arm64`) loading the host's DLLs, the AppContainer reading
  Visual Studio and the SDK, and the identity's cost (hashing the SDK's
  include and library directories once, then a stat of each file per
  build).
- [x] The client without Nix (DIST-005 rule 15): programs on `PATH` with
  `PATHEXT` (`ident::FindOnPath`, the executor's host programs and
  toolchains). A workspace that names a Nix shell still fails on a Windows
  client without nix-instantiate (rule 3): see the open question below.
- [ ] An end-to-end build of a C++ task with mingw on Windows:
  `WindowsBuild.CXX004_ACxxProgramBuildsWithMingwAndRunsOnWindows`
  (`tests/acceptance/windows_test.cpp`) builds and runs one with the g++
  on `PATH`; it needs a real Windows (under wine it skips: no sandbox),
  and hasn't run yet. With msvc: the msvc tests use a toolchain from a
  task with `exec` Linux, and skip under wine.

Open questions (requirements):

- DIST-005: rule 15 says a Windows client keeps "today's behaviour"
  without Nix, rule 2 that "on macOS and Windows clients, nix-instantiate
  runs on every build", and rule 3 that a workspace that names a Nix shell
  never builds without its environment. Which holds for a Windows client
  of a workspace that names a shell? Jolt keeps rule 3: the build fails
  naming nix-instantiate.
- DIST-002 rule 5 detects no gcc on Windows: a MinGW worker offers its
  g++ only through worker.conf's toolchains list.

## Status

The workflow Build (`.github/workflows/build.yml`) cross-compiles jolt and
jolt.tests on every push and runs the tests on a Windows Server 2025 runner
(`scripts/windows_tests.py`), where the tests that need the sandbox run.
What fails there is on `scripts/windows_known_failures.txt`.

Milestone 3 (2026-12-13): built and tested on Linux only (the suites it
touches: 313 run, 308 passed, 5 skipped, Windows-only; and DIST, Worker,
IDENT, ENGINE00x, Nix, Cluster, Remote and Toolchain: 1079 run, 1071
passed, 8 skipped). Not yet cross-compiled for `windows-amd64-gcc` nor run
under wine: the machine's disk was full (under 2 GB free) when the Windows
build was to start. The table below is milestone 2's.

Milestone 2, parts A and B, from Linux, under wine 11 (each googletest
suite in a wine process of its own, 600 s at most), on 2026-12-13, against
milestone 1's run the same day:

| | milestone 2 (A and B) | milestone 2 A | milestone 1 |
| --- | --- | --- | --- |
| run | 3250 (294 suites, none crashed or timed out) | 3239 | 3223 (292 suites) |
| passed | 2076 | 1901 | 1824 |
| skipped | 1086 | 997 | 984: 735 need the sandbox, 117 the shared cache's server, 15 Linux's facilities, 117 a program the tests don't find under wine (g++, go, rustc, zig, newuidmap, ...) |
| failed | 88 | 341 | 415 |

No test that failed in milestone 1's run is missing from the failures it
explains, and no test that passed there fails. Part B (DSL-002 rule 10,
ENGINE-005 rule 23, SANDBOX-006 rule 7) made Jolt's paths `/`-separated
(`src/files/paths.hpp`), which fixed the command lines, pkg-config, OCI
layer, LSP URI and recipe path failures; the tests that build a
`linux-amd64-gcc` workspace with g++, or need the Linux machine's
`/usr/bin/g++`, git http-backend or a Linux host directory, skip on Windows
saying so (`JOLT_SKIP_LINUX_WORKSPACE`); tests of the executable bit expect
none on Windows (IDENT-001), and of the default directories `%APPDATA%`,
`%LOCALAPPDATA%` and `%ProgramData%`.

go++'s tests of x/sys/windows (`GoXSysWindows.*` in gopp.tests.windows):
14 of 14 pass under wine, the named semaphores among them.

What still fails (88):

- Symbolic links under wine: a dangling link, or one to a directory, is
  neither a link nor a directory to `Lstat` and `ReadDir` (`?---------`),
  so the target rule's checks (CACHE-004), the OCI layers' links
  (DOCKER001 S16/S17, CACHE004 S09/S12), the download's links, globbing
  and discovery past links (DSL-003, ENGINE-001), patch's link checks
  (PATCH-001's security tests) don't see them. Whether Windows itself
  (developer mode, `SeCreateSymbolicLinkPrivilege`) behaves like Linux
  here needs a Windows machine.
- The executable bit: a few patch and download tests still expect it
  (PATCH001 S04, `PatchTreeTest.CreatesDeletesRenamesAndChangesModes`,
  DOWNLOAD001 S16); IDENT-001 says no file is executable on Windows.
- Unix permissions: the token store's 0600 (SEC-001), read-only files of
  the local cache (`CACHE001_AStoredFileHasNoWritePermission...`), the
  replaced-file and eviction tests of the local cache.
- A few more workspaces for `linux-amd64-gcc` (CxxRulesTest, CxxTest,
  OciSameTaskTest, OciTest DOCKER003 S02, InspectTest, ConfigReadsTest),
  and Linux toolchain fakes (IDENT-003's rustc and g++ scripts).
- Process groups (ENGINE-003's `OutputKillsItsProcessGroup`), unreadable
  directories (ENGINE-001 S08), the device lock across processes
  (SANDBOX-006, a Linux-only device).
- Hangs under wine, go++'s to look into: once in two runs the test
  program didn't exit after `ContractDIST004`'s tests had all passed; the
  scheduler's `ServerDIST004.S01` waited forever for the scheduler to stop
  (the scheduler's tests are no longer in the Windows test program). Not
  seen in part B's runs.
