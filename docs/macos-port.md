# Jolt on macOS

Status: milestone 1 (building `jolt` and the test program on Apple silicon,
running the tests) is done: the tests that need neither a sandbox nor a
Linux toolchain pass. Milestone 2 (the sandbox) is done: jobs run in a
Seatbelt sandbox. Milestones 3 (the toolchains), 4 (the client and the
worker against a Linux scheduler and cache) and 5 (releases) are done too;
no release has been published yet. The client and workers run on Linux, macOS and Windows
(`requirements/product/vision.md`); the scheduler and the shared cache
run on Linux only. go++ (`third_party/go++`) runs on Apple silicon
since its own port (`third_party/go++/docs/macos-port.md`), which needs
macOS 14.4 or later. Intel Macs are on hold, as in go++.

A missing go++ backend is a blocker in go++, never a platform shim in Jolt
(ADR-0003, ADR-0021).

## Building and testing

CMake (ADR-0026) builds Jolt on macOS: a jolt that runs there doesn't exist
before the port does. It takes Homebrew's GCC 16, OpenSSL, codecs and
protoc; googletest must be compiled with GCC too, as
`.github/workflows/macos.yml` does. That workflow, on GitHub's Apple silicon
runners, is where the port is built and tested. It isn't a gate.

The programs keep macOS' malloc, as ADR-0016's mimalloc replaces musl's,
and link libSystem dynamically, as macOS has no other way. A plain CMake
build links Homebrew's OpenSSL and codecs dynamically too; the client that
the workflows build doesn't, see "Releases".

## Source layout

As for Windows (`docs/windows-port.md`): the macOS build leaves out the
sandbox's `linux.cpp`, `seccomp.cpp` and `record.cpp` and the files named
`*_linux.cpp`. `src/sandbox/darwin.cpp` is macOS's; `shared_store_windows.cpp`
serves every OS but Linux. Small differences inside a portable file use
`#if defined(__APPLE__)`, and those of the file system calls are in
`src/files/sys.hpp`.

## What differs

- **Memory** (ENGINE-005): the available memory is the machine's times
  `kern.memorystatus_level`, the kernel's percentage of memory that is
  available before it is under pressure.
- **CPUs**: macOS has no CPU affinity. A job sees the machine's CPUs
  (SANDBOX-002 rule 13).
- **Dependency artifacts** (SANDBOX-001 rule 17, ADR-0020): each job gets its
  own copy, cloned with `clonefile(2)` on APFS. `.jolt/out` is cloned too
  (ENGINE-004 rule 15).

## Fixed paths (SANDBOX-001 rule 18)

What a rule shows a job at a fixed path below `/jolt` is below the job's
private directory, `/private/tmp/jolt-job-<id>`, on macOS
(`src/sandbox/private_view.cpp`, which Linux tests too). The sandbox makes the
directory when a command starts and removes it when it ends, so the rest of
Jolt names the paths as on Linux:

- In the command and its environment, `/jolt/src` becomes the private path,
  if the job is shown something there.
- What the job may only read is cloned into the directory, and what it may
  write is moved there and back. A compile reads the source directory, and an
  edge of rule.ninja its workspace's directories, through a symbolic link, as
  a clone for each compile would take longer than the compile.
- The ids have the same length. So the id of zeros, which stands for all of
  them in what is stored, replaces a job's in place, in programs too. It
  replaces it in the names of files and in links as well.
- A Mach-O file that is changed gets the page hashes of its ad hoc signature
  made again, without which macOS ends the program, and a UUID made from its
  contents, as the linker's depends on the id.
- Jolt reads what a job wrote through `sandbox::FixedPaths`, which gives
  `/jolt` for the directory with zeros, and writes what a job reads with
  `sandbox::SharedPaths`.
- Each directory holds a lock while its job runs. Jolt removes those that a
  process left behind when it ended early.

## Tests

- The tests that are known to fail are on
  `scripts/macos_known_failures.txt`, under their reasons, as Windows' are on
  theirs. The job fails when another test fails, or when one of them passes.
- The tests' gcc toolchain is Homebrew's: `macos.yml` puts links to it first
  on PATH, as macOS' `/usr/bin/g++` is Apple's clang. Where no other g++ is on
  PATH, the tests that need one skip (`JOLT_SKIP_LINUX_WORKSPACE`).
- The tests' workspaces are written for Linux. On macOS, a workspace that a
  test writes becomes one for macOS on arm64, with the names of its
  configurations kept (`OfThisMachine` in `tests/sandbox/workspace.hpp`). A
  test of what Jolt does for Linux calls `keepConfigs()`.
- macOS' malloc overwrites what is freed: the tests there found uses of
  freed memory that pass on Linux.
- A test server's handler that sleeps must not outlive its test: it enters
  the fixture's `HandlerGate` (`tests/sandbox/handler_gate.hpp`).

## Toolchains

- **Apple's stand-ins**: `/usr/bin/make`, `git`, `clang` and others only look
  for the tool of their name in Xcode, which they can't do in a job. They are
  known by the library `libxcselect` that they load. Jolt asks `xcrun -f` for
  the tool and uses that one (DSL-015 rule 9).
  `/usr/bin/javac` is another: it runs the `javac` of an installed JDK. A java
  toolchain is that of a JDK whose `bin` is on `PATH`.
- **The SDK**: Xcode's `clang` finds no headers unless `SDKROOT` names the
  SDK, which the stand-in sets, and so does Jolt. `rustc` would run `xcrun`
  for it, so Rust jobs get `SDKROOT` too (RUST-001 rule 3). Homebrew's GCC
  knows its SDK by itself.
- **Homebrew's GCC** comes without `as`, `ld` and `ar`: it uses those of the
  selected Xcode (IDENT-001 rule 9).
- **Rust with Homebrew's GCC**: a panic ends the program, "failed to
  initiate panic, error 5". GCC passes `-no_compact_unwind` to Apple's
  linker, and the Rust standard library for arm64 has no other unwind
  tables. Apple's clang doesn't pass it, so link Rust programs with clang
  (tried on 2026-12-30 with GCC 16 and Xcode 16.4: without the option, GCC's
  program catches its panic too).
- **System libraries** are `.tbd` files in the SDK, which describe what is in
  the dyld shared cache only (DSL-018 rule 6). `libc.tbd`, `libm.tbd` and
  their like are the one system library by other names, and need no
  declaration (SANDBOX-001 rule 3).
- **Archives**: Apple's `ar` has no `D`, so it writes times and owners into
  an archive. Jolt sets them to fixed values when the job ends
  (`src/cxx/archive.cpp`, CXX-004 rule 13).
- **Debug information** stays in the object files, which a program names by
  their paths. Those are fixed in what is stored (CXX-001 rule 5) and the
  files aren't kept beside the program, so to debug one, build it with
  `cxx.split_debug` and Apple's clang, which makes a dSYM (CXX-015).
- **`cxx.lto` with Homebrew's GCC** links without `-g`, so that the program
  has no debug information: GCC would run `dsymutil` on it, and crashes
  where it can't. It compiles the program in one piece
  (`-flto-partition=none`), as for more it looks for `make`.
- **`cxx.split_debug`** runs `dsymutil`, which lists every directory above
  the program, to find the application bundle that it might be part of. The
  sandbox denies that, which doesn't disturb `dsymutil`, and an audit
  doesn't report it (SANDBOX-001 rule 14).
- **Homebrew's Autotools** find their files through links in
  `/opt/homebrew/share`, and `aclocal` reads the macro files that every
  package links in `/opt/homebrew/share/aclocal`. A job may read what the
  `dirs` of its host programs name there (DSL-015 rule 6,
  `ident::HomebrewData`). `libtoolize`, which `rule.autotools` runs for a
  project without a `configure`, is `glibtoolize` in Homebrew's libtool: a
  link of the name `libtoolize` must be on `PATH`. So must Homebrew's m4,
  before `/usr/bin/m4`: Apple's is too old for autoconf
  (docs/guide/autotools.md).
- **A generated `build.ninja`** names the files of dependencies where the job
  that wrote it saw them, in its own directory of the local cache. Jolt
  reads those paths as the ones every job sees (`ninja::StagedPaths`,
  NINJA-001 rule 6), but not for `ninja.opaque = true`, where Ninja reads
  the file itself.
- **What CMake looks for** on a Mac (`sw_vers`, `xcrun`, `xcode-select`,
  `brew` and the directories above the project) is blocked, and an audit
  doesn't report it (CMAKE-001 rule 26). Without `sw_vers`' answer CMake
  takes the machine for a Mac before 10.5 and turns rpaths off, so Jolt
  passes it a file that turns them on (rule 5).
- **Apple's LibreSSL**, which `cargo` loads, ends the program when it can't
  open `/etc/ssl/openssl.cnf`, so jobs may read it (SANDBOX-002 rule 13).
  Homebrew's OpenSSL, which its node loads, goes by `OPENSSL_CONF`.

## Milestones

1. `jolt` and `jolt.tests` build on Apple silicon, and the tests that need
   no sandbox pass. Until milestone 2 `sandbox::Unavailable()` fails every
   job, as a job never runs without a sandbox (SANDBOX-001 rule 1).
2. The sandbox (ADR-0008, "macOS (partial)"): Seatbelt, process groups, the
   time limit. ADR-0008's spike is done, see below. An audit needs an
   administrator's account and is refused for others (SANDBOX-011 rule 9),
   and names a blocked connection by program and port (SANDBOX-001 rule 14).
3. Toolchains and builds end to end: Apple's clang, the SDK, frameworks,
   dSYM bundles (CXX-015 S08), `compdb`.
4. The worker and the client against a Linux scheduler and cache.
5. Releases for macOS.

## Releases

A release holds `jolt-<version>-macos-arm64.tar.gz`, with the client `jolt`
for Macs with Apple silicon and macOS 15 or later. It needs nothing but
macOS: Homebrew isn't needed on the machine it runs on.
`.github/actions/macos-client` builds it, for the workflow Release and for
the workflow macOS alike, which runs the tests on what it built and offers
the client of each run for download as `jolt-macos-arm64`.

- **Libraries.** OpenSSL, zstd, lz4, xz, libbacktrace and GCC's runtime are
  linked statically. The action copies Homebrew's static libraries into a
  directory of their own, because the linker takes a `.dylib` where one lies
  beside the `.a`. What stays dynamic is part of macOS (`/usr/lib`).
- **The oldest macOS** is the one the runner has, 15. go++ itself needs
  14.4, but Homebrew's static libraries are compiled for the runner's macOS,
  and nothing would test an older one.
- **The check.** `scripts/macos_standalone.sh` looks at the libraries the
  client loads, the macOS it is built for and its signature. Then it moves
  `/opt/homebrew` aside, and the client fetches a file over https and builds
  a C++ program with Apple's clang.
- **The signature** is the ad hoc one the linker makes, which Apple silicon
  requires of every program. It names no developer. macOS therefore refuses
  to start a copy that a browser downloaded, which the browser marks as
  quarantined, until the mark is removed:

  ```sh
  xattr -d com.apple.quarantine jolt
  ```

  A copy that `curl` downloaded has no such mark. Doing without this step
  takes a Developer ID certificate, from Apple's paid developer program, and
  Apple's notarization of each release.

## The cluster (milestone 4)

The client and the worker run on macOS, the scheduler and the shared cache on
Linux only: `jolt scheduler`, `jolt cache serve` and `jolt cluster init` and
`serve` refuse to run on macOS (DIST-004 rule 1, DIST-008 rule 1). The tests
of the client and the worker need both, so macOS' builds have the shared
cache's store too (`src/cache/shared_store_linux.cpp`, which needs nothing of
Linux's), and the test program runs the servers within itself.

The tests run the client and the worker on one machine. So `macos.yml` also
runs `scripts/macos_cluster.sh`: `jolt cluster init` and a worker in a Linux
virtual machine of QEMU's, and a worker and a client on macOS that joined
it. A client on each of the two builds a program for both.

`macos.yml` runs the test suites in two halves, each on a runner of its own,
and offers each half's report, with every suite's log and times, for
download as `test-report-macos-0` and `test-report-macos-1`.

`macos.yml` can run a part of the tests: `gh workflow run macos.yml --ref
<branch> -f filter='ClusterTest.*'`.

## Reading Seatbelt's denials (ADR-0008's spike, 2026-12-28, macOS 15.8)

- **An account in the group `admin`** reads them without `sudo` or a
  password: `log stream`, started before the job, had every denial 0.1 s
  after the last job ended, as `Sandbox: cat(1229) deny(1) file-read-data
  /private/tmp/.../secret`, with the process, the access and the path. An
  outside connection is `network-outbound remote:*:80`: the port, without
  the address. `log show` has the same afterwards, in 4 s.
- **A standard account** can't: "Must be admin to run 'stream' command" and
  "Could not open local log store".
- A profile can send the process that is denied a signal
  (`with send-signal`), for any account. It ends the process, and names
  neither the access nor the path.
- A path that doesn't exist gives "No such file or directory" and no denial
  where the profile allows reading metadata, as `system.sb`'s does.

## How the sandbox works (experiments of 2026-12-29, macOS 15.8)

`src/sandbox/darwin_plan.cpp` makes a job's Seatbelt profile and reads the
denials, on every OS, so that Linux tests it too; `src/sandbox/darwin.cpp`
starts jolt again, which applies the profile to itself and becomes the
command.

- **Tags**: `(deny default (with message "<tag>"))` ends each denial's log
  message with the job's tag. macOS merges repeated denials of one process
  only, never those of two.
- **The end of a job's denials**: `log stream` keeps their order. Beside the
  jobs of a build that audits runs a process of Jolt's, the pump, which is
  denied files with numbered names. When one made after the command shows,
  so has all before it. `log stream` misses what happens in its first
  seconds, so Jolt waits for a first denial before it starts an audited job.
- **Denials that aren't logged**: macOS doesn't log eight denials of each
  minute, of all processes together: from the minute's start on one at a time,
  and it logs those made meanwhile. If enough are made, the eight take a tenth
  of a second when one process makes them all, and up to five seconds, with
  more than one between two of them, when short-lived ones do, as builds have.
  A minute starts with the first denial after the last one's 60 s. No modifier
  or directive of a profile that was tried changes that (`telemetry`,
  `no-callout`, `(debug deny)`, `(disable-callouts)` and others). So the pump
  makes denials when a minute starts, until eight are missing or none has been
  for three seconds, for those to be the eight, and the numbers that are
  missing in the log tell when it was and how many of the eight were the
  pump's. If fewer than eight were, one of a job's may be missing: a job that
  ran then and has no violation in the log fails, with an error that says to
  build it again (`LogGaps` in `darwin_plan.hpp`). One case stays unnoticed:
  until the first start of a minute has been seen, eight denials of others
  within the 20 ms between two of the pump's bursts. What a job is denied and
  Jolt never reports, such as a look at `/usr/local`, isn't logged
  (`no-report`), and so doesn't count among the eight.
- **Paths**: a missing path gives "No such file or directory", an undeclared
  one that exists a permission error. `file-test-existence` must be allowed
  for that, so `access(path, F_OK)` tells whether an undeclared path exists,
  and an audit doesn't notice.
- **The working directory**: `getcwd(3)` opens the directory for reading, so
  a job can list its working directory, declared or not.
- **The network**: a rule on the remote address `localhost` allows every
  address of the machine, not the loopback's alone. A filter on the local
  address in a rule for outbound connections lets all of them through.
- **DNS**: a lookup's denial is of `/private/var/run/mDNSResponder`, without
  the host name, so it is reported by program.
- **Nested sandboxes**: a process with a profile can't take another.
- `mktemp -d` ignores `TMPDIR` and uses `/var/folders`, which is denied.
- **What Apple's and Homebrew's programs need**: Apple's `as` is a zsh script
  that runs the `clang` beside it, and finds it with `/usr/bin/dirname` and
  `/bin/realpath`: they are programs of the toolchain. Homebrew's `python3`
  only starts `Python.app/Contents/MacOS/Python` of its framework. GCC names
  the SDK by a link (`MacOSX15.sdk`), which a job must be able to read.
- **Hard links**: the sandbox knows a file by the name it was last found by,
  which may be another of its hard links than the one a job opens.

## Decided in the requirements (2026-12-29)

- An audited job on a worker whose account isn't an administrator's fails
  there, naming the worker (SANDBOX-011 rule 9, S13).
- An audit doesn't report an existence check alone (`access` with `F_OK`), a
  listing of the working directory or of a directory that directly holds a
  file the job reads, where Python looks for modules, or a read of `~/.CFUserTextEncoding`,
  which Apple's frameworks read by themselves (SANDBOX-001 rule 14).
- The machine's own addresses count as its loopback (SANDBOX-001 rule 14).
- Homebrew's CMake has its data in `share/cmake`, which its jobs read where
  no `share/cmake-<version>` is (CMAKE-001 rule 14).
