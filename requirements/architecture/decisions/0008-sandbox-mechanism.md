# ADR-0008: Sandbox mechanism on Linux, macOS and Windows

- **Status:** accepted
- **Date:** 2026-11-26
- **Requirements:** SANDBOX-001, SANDBOX-002, SANDBOX-003; affects DSL-014,
  ENGINE-005, CXX-001, IDENT-INV-001, CACHE-INV-002, CACHE-INV-004

## Context

SANDBOX-001 to SANDBOX-003 need every job that executes commands to:

- see only its declared inputs, dependency artifacts, toolchain, host
  programs and a fixed set of system files, with **everything else looking as
  if it doesn't exist**;
- **fail when it touches a path that exists** outside that set, even if its
  command exits with 0, while probes of paths that don't exist are fine;
- write only to its output, temp and home directories;
- have a **private loopback** and nothing else, with failed connections and
  DNS lookups named in the error;
- run as a synthetic user `jolt` (uid 1000), with a private `/proc` and `/tmp`,
  and see as many CPUs as it was given;
- have all its processes killed when its command ends, and be stopped at its
  time limit.

Forces:

- **Unprivileged.** Developers run the client as themselves. Nothing in the
  requirements allows an installer that needs administrator rights on
  developer machines. Workers are operator-managed and may be set up with
  privileges.
- **No new dependencies** without an ADR ("go++ first"). OS-specific code that
  is Jolt's own, such as the sandbox, lives in Jolt (ADR-0003).
- **go++ is multithreaded.** `unshare(CLONE_NEWUSER)` fails in a
  multithreaded process, so namespaces must be created while starting a new
  process. go++'s `os/exec` already supports this: `SysProcAttr` has
  `Cloneflags`, `UidMappings` and `GidMappings`, as in Go.
- **Who can poison the shared cache.** Developer tokens are read-only.
  Workers and CI clients publish to the shared cache (principles.md), so the
  sandbox matters most on machines that publish.
- **Jobs see real paths** (CXX-001), so on Linux the sandbox's mount tree
  reproduces allowed host paths at their real locations.
- **What each OS can do without privileges:**
  - **Linux:** user, mount, PID, network, UTS and IPC namespaces;
    seccomp, including user notification (Linux 5.0) and
    `SECCOMP_USER_NOTIF_FLAG_CONTINUE` (Linux 5.5); CPU affinity.
  - **macOS:** only Seatbelt (`sandbox_init` with an SBPL profile).
    Seatbelt denies an access with `EPERM`; it can't make a path look missing,
    redirect `/tmp`, give a private loopback or change the CPU count. No
    unprivileged API reports its violations reliably.
  - **Windows:** AppContainer tokens and job objects. An AppContainer can read
    anything whose ACL grants `ALL APPLICATION PACKAGES`, which includes most
    of `C:\Windows` and `C:\Program Files`. It is denied loopback by default,
    and gets `ACCESS_DENIED` instead of "not found". No unprivileged way exists
    to observe its denials (ETW kernel file events need administrator rights).

The result: **Linux can meet SANDBOX-001 to SANDBOX-003 in full,
unprivileged. macOS and Windows cannot**, without privileged installation on
every machine and even then not completely.

## Decision

Jolt implements its own sandbox on each OS, using only OS facilities through
go++, with no third-party sandbox library or external helper program such as
bubblewrap. Linux is the reference implementation and conforms in full.
macOS and Windows get a partial sandbox, with the platform exceptions listed
below, which SANDBOX-001 and SANDBOX-002 state as platform exceptions.

Artifacts built under the partial sandbox on macOS and Windows are published
to the shared cache like any other (subject to the token's permission),
accepting weaker hermeticity on those OSes (IDENT-INV-001 names the
exception).

A job never runs without a sandbox. If the sandbox can't be set up, the job
fails with an error naming the missing facility and how to enable it.

### Linux (full)

- **Process.** The client or worker starts the Jolt binary itself in a
  sandbox-init mode through go++ `os/exec`, with `CLONE_NEWUSER`,
  `CLONE_NEWNS`, `CLONE_NEWPID`, `CLONE_NEWNET`, `CLONE_NEWUTS`,
  `CLONE_NEWIPC` and `CLONE_NEWCGROUP`. The user and group mappings map
  uid/gid 1000 inside to the invoking user. Sandbox-init sets everything up,
  then starts the job's command as its child and stays PID 1. When the
  command ends, sandbox-init exits, and the kernel kills every process left
  in the PID namespace (SANDBOX-001).
- **File system.**
  - The root is an empty tmpfs.
  - Read-only bind mounts at their real paths: each declared input,
    dependency artifact, toolchain directory, host program and its `dirs`,
    and, for each binary, its dynamic loader, `/etc/ld.so.cache` and the
    shared libraries in its `DT_NEEDED` closure. The closure is computed once
    per binary hash and cached.
  - Read-write bind mounts: the output, temp and home directories, with temp
    also mounted at `/tmp` and `/var/tmp`.
  - Generated files: `/etc/passwd`, `/etc/group` and `/etc/hosts`; the device
    nodes SANDBOX-002 lists, bind-mounted from the host; a private
    `/dev/shm`; a fresh `/proc` for the PID namespace; and a synthetic
    `/sys/devices/system/cpu` whose `online`, `possible` and `present` files
    match the CPUs given.
  - Nothing else exists in the namespace, so every other path really is
    missing (SANDBOX-001, SANDBOX-002).
- **Detecting violations.**
  - Enforcement is the mount namespace, done by the kernel. Detection is
    separate.
  - A seccomp filter sends every path-taking system call (the open, stat,
    access, exec, readlink, xattr, link, rename, unlink and mkdir families) to
    a supervisor in the client or worker. The supervisor reads the path from
    the job's memory, resolves it against the job's cwd, and checks it against
    the allowed set. If the path isn't allowed but exists on the host, it
    records a violation. Either way it lets the call continue, so the job sees
    "not found".
  - Because the kernel enforces and the supervisor only reports, a
    time-of-check race in the supervisor can at worst hide a report. It can
    never let a job read a file.
  - `io_uring_setup` and `open_by_handle_at` are refused with `ENOSYS`, so
    nothing bypasses the filter.
- **Network.**
  - The network namespace has only `lo`, which gives the private loopback.
  - The seccomp supervisor also inspects `connect`, `sendto` and `sendmsg`,
    and records any address that isn't loopback.
  - The sandbox has no `/etc/resolv.conf`, so the C library sends DNS queries
    to 127.0.0.1:53. Sandbox-init binds a socket there that records each
    queried name as a violation and answers REFUSED (SANDBOX-001 S08).
- **CPUs and time.**
  - The machine-wide CPU allocator (ENGINE-005) hands out specific CPU
    numbers, and the job is pinned to them with `sched_setaffinity`, so
    `nproc` and `sysconf` report the CPUs given (SANDBOX-002).
  - The time limit is a timer in the supervisor. It sends SIGTERM to every
    process in the namespace, then kills sandbox-init 10 s later
    (SANDBOX-003).
- **Requirements on the host.**
  - Linux 5.10 or newer.
  - Unprivileged user namespaces enabled. On Ubuntu 23.10 and newer, Jolt's
    package installs an AppArmor profile that allows them for the `jolt`
    binary.

### macOS (partial)

- Each job's command is started in a new process group and session under a
  generated Seatbelt profile:
  - `(deny default)`;
  - file reads allowed for the same set as on Linux, plus the dyld shared
    cache and the system frameworks every program loads;
  - file writes allowed to the output, temp and home directories;
  - network allowed only to `localhost`;
  - `mach-lookup` allowed for the system services that toolchains need,
    such as directory lookups.
- Other accesses fail with `EPERM`. Denials are reported (`with report`) and
  read from the unified log for the job's process IDs; only paths that exist
  on the host count as violations.
- When the command ends, its process group is killed and the remaining
  descendants found through the process table are killed too. A process that
  has left the group with `setsid` can escape this.
- The time limit sends SIGTERM to the process group, then SIGKILL 10 s later.
- Fixed paths (amended 2026-12-29, SANDBOX-001 rule 18): macOS has no mounts
  of one process's own, so what a rule shows a job below `/jolt` is placed in
  a private directory, `/private/tmp/jolt-job-<id>`, and Jolt replaces the id
  by one of zeros, of the same length, in what the job writes, and back in
  what it is shown. Not chosen: the whole project as one job, which runs all
  of it again for a change of one file; and one directory for all jobs of a
  project, where jobs see each other's files and two builds take turns.

### Windows (partial)

- Each job runs with an AppContainer token in a job object that has
  `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, CPU affinity set to the CPUs given,
  and `NUMBER_OF_PROCESSORS` set to their count.
- The job's AppContainer SID gets temporary ACL entries, in place: read and
  execute on each read-only mount (the workspace inputs at their real
  paths, as SANDBOX-001 rule 18 requires, the job's copies of its dependency
  artifacts and tools, the toolchain, host programs), inherited below a
  directory; write on the output, temp and home directories; only the
  right to enter on the working directory. A path that ALL APPLICATION
  PACKAGES may read gets none. The entries are removed when the command
  ends. A DACL is read, changed and written under a lock (in-process and
  among processes), so that concurrent jobs keep each other's entries.
  (Amended 2026-12-13: workspace inputs were to be copied, never re-ACLed;
  copies would move them off their real paths.)
  (Amended 2026-12-28: the right to enter, and to see that the directory is
  there, also on the directories above all of these within the workspace,
  the cache and the user's home. On Linux a job sees them too. gcc drops
  an include directory that it can't see, though it may read its headers.
  A job still can't list them. This entry is set through a handle, on the
  directory alone, without a walk of the tree below it.)
  (Amended 2026-12-29, user-approved: a job may
  also list the directories of the workspace and the stage that hold its
  inputs, and a job other than a C/C++ compile, archive or link those on
  its PATH and those of the files it reads, and see the directories above
  them, but not the drive's root (SANDBOX-001 rule 20).)
- **Names of a job's own** (amended 2026-12-30, user-approved: the logon session,
  in place of permissions that only an administrator may set; SANDBOX-002
  rules 15 and 16).
  Windows Server lets no AppContainer use `NUL`, and an AppContainer may
  create named pipes only below `\\.\pipe\LOCAL\`, where ninja, zig, node
  and CMake name none. Windows looks up such names in a directory of DOS
  device names that each logon session has. So Jolt starts jobs from a
  helper, the jolt executable itself, in a logon session of its own
  (`CreateProcessWithLogonW` with `LOGON_NETCREDENTIALS_ONLY`, which any
  user may call and which checks no password). The helper makes symbolic
  links in its session's directory, and the job and all that it starts
  inherit them:
  - `pipe` leads to `\Device\NamedPipe\LOCAL`, the AppContainer's own pipes;
  - `NUL`, where Windows denies it, to a named pipe that the helper serves:
    a read is at the end, and what is written is dropped;
  - `J:` to a directory of the job's, which holds a junction for each
    directory that a job of rule.cmake or rule.meson sees at a fixed path
    (SANDBOX-001 rule 18).

  A helper runs one job at a time and is kept for the next. It runs at high
  priority, so that it answers for `NUL` while the job keeps every CPU
  busy; the job runs at normal priority. It needs the service Secondary
  Logon (`seclogon`), which Windows starts on demand. Rejected: temporary
  entries on the machine's `NUL`, mount manager and drives' roots, which
  only an administrator may add; and a device map for each process
  (`ProcessDeviceMap`), which child processes don't inherit.
- cmd.exe looks at the root of the drive that a command without quotes
  names a program on, which an AppContainer may not see, and then doesn't
  start it. So Jolt puts the program in quotes, in a job's own command and,
  through a launcher that `COMSPEC` names, in the commands of the programs
  that the job runs (amended 2026-12-30, user-approved).
- Dependency artifacts and tools' files are copied per job, not
  hard-linked, as a hard link shares the cache file's ACL (SANDBOX-001
  rule 17); block cloning is to be used where the volume supports it.
- The time limit sends CTRL_BREAK_EVENT, then terminates the job object
  10 s later.

### Platform exceptions (stated in SANDBOX-001 and SANDBOX-002)

| Rule | Linux | macOS | Windows |
| --- | --- | --- | --- |
| Undeclared paths look as if they don't exist | yes | no: `EPERM` | no: `ACCESS_DENIED` |
| Touching an existing undeclared path fails the job | yes | yes, for an administrator's account; an audit is refused for others | **no**: blocked, not detected |
| Readable set limited to the declared one | yes | yes, plus system frameworks and the dyld cache | **no**: also everything readable by `ALL APPLICATION PACKAGES` |
| Private loopback | yes | no: the host's loopback is shared | **no**: loopback is blocked |
| Outside connections and DNS fail the job, naming the target | yes | yes, for an administrator's account, naming the program and the port | blocked, not detected |
| Synthetic user `jolt`, uid 1000 | yes | no: the real user | no: the real user |
| `/tmp` is the private temp directory | yes | no: writing `/tmp` is a violation | n/a |
| `/etc/hosts` holds only localhost | yes | no: the machine's file | n/a |
| CPU count seen equals the CPUs given | yes | no | partly: affinity and `NUMBER_OF_PROCESSORS` |
| Private `/proc` | yes | n/a | n/a |
| Registry writes go to a discarded private copy | n/a | n/a | no: denied |
| Every process killed at the end | yes | mostly: `setsid` escapes | yes |
| Time limit | yes | yes | yes |

## Alternatives considered

- **Privileged installation on every machine** (a root launchd helper with a
  dedicated user on macOS, Windows process-isolated containers or a
  file-system filter driver on Windows): not chosen for clients. It needs
  administrator rights on developer machines, which nothing requires today.
  Even with root, macOS has no mount namespace, so missing-looking paths and
  a private `/tmp` would still need a copied chroot of the toolchain and
  system frameworks. It remains possible for **workers**; see Consequences.
- **An existing sandbox tool or library** (bubblewrap, nsjail, Bazel's
  linux-sandbox, Chromium's sandbox): not chosen. Each is a new dependency
  that needs its own ADR. None of them does detect-but-continue violation
  reporting, and none covers all three OSes. The Linux part is a few hundred
  lines over go++'s existing `os/exec` support.
- **Landlock instead of a mount namespace on Linux:** not chosen. Denied paths
  return `EACCES`, which leaks that they exist, and its audit records need
  privileges to read.
- **ptrace instead of seccomp user notification:** not chosen. It stops the
  job on every system call, not only path calls, and is several times
  slower.
- **Linux VMs on macOS and Windows:** not chosen. Jobs need the host's own
  toolchains (Apple clang, msvc).
- **Linux-only sandbox, refusing to run jobs on macOS and Windows:** not
  chosen. The client and workers must run on all three OSes (principles.md).

## Consequences

- **Requirement changes.** SANDBOX-001 and SANDBOX-002 state the platform
  exceptions above, and IDENT-INV-001 names what they make readable.
- **Weaker hermeticity on macOS and Windows is accepted.** Their artifacts are
  published to the shared cache. On Windows, a job can read files under
  `C:\Windows` and `C:\Program Files` without them being fingerprinted, and
  blocked accesses aren't reported. If that causes wrong cache hits in
  practice, harden the workers that publish (a dedicated user, or Windows
  process-isolated containers) in a new ADR.
- **Measuring cost on Linux.** Every path system call goes through the
  supervisor. For a typical compile that is a few thousand round trips of a
  few microseconds each. If compiles become more than 10% slower than
  unsandboxed in the reference workspace, this decision is wrong for O1. The
  fallback then is to drop detection and keep enforcement, which needs a
  requirement change.
- **Spike first on macOS** (done, see the amendment of 2026-12-28). SANDBOX-001 requires macOS to detect violations
  (S13). Before implementing it, verify that Seatbelt denials for the user's
  own processes can be read from the unified log without administrator
  rights, and how quickly. If they can't, SANDBOX-001 must change so that
  macOS, like Windows, blocks without detecting.
- **The dynamic loader's files.** On Linux, `/etc/ld.so.cache` has to be
  readable, or multiarch libraries won't load. This ADR counts it as part of
  "the dynamic loader" in SANDBOX-001. If you read that rule more narrowly,
  SANDBOX-001 needs an explicit entry for it.
- **msvc.** `cl.exe` normally finds the Windows SDK through the `INCLUDE` and
  `LIB` environment variables, which SANDBOX-001's fixed environment doesn't
  have. The CXX primitives must pass those directories on the command line
  instead.
- **Workers check their sandbox at startup** and refuse to register if it
  can't be set up. That is new behavior for DIST.
- **principles.md** records the lasting rule: jobs never run unsandboxed,
  and there is no option to turn the sandbox off.

## Amendment (2026-11-30)

Corrects "Requirements on the host" without changing the decision:

- **The AppArmor profile.** There is no Jolt package yet. The profile is
  `packaging/apparmor/jolt` in the repository: abi/4.0, `userns,` and
  otherwise `flags=(unconfined)`, like Ubuntu's own profiles for programs
  such as chrome. Its name is the jolt binary's real path, which AppArmor
  attaches it by (`/usr/local/bin/jolt` until edited). It is installed by
  hand, once per machine: `sudo install -m 644 jolt /etc/apparmor.d/jolt &&
  sudo apparmor_parser -r /etc/apparmor.d/jolt` (docs/rules/sandbox.md). A
  package, when there is one, installs it for the path it puts jolt at.
- **The check probes.** Whether the sandbox can be set up isn't read from
  sysctls: with the profile loaded, `kernel.apparmor_restrict_unprivileged_userns`
  stays 1 and user namespaces work for jolt, and under the restriction
  without one, creating a user namespace succeeds and what is done in it is
  denied. Once per process, a forked child tries what the sandbox does: a
  user namespace with the user mapped to root, the mount, PID, UTS, IPC,
  cgroup and network namespaces, a private mount tree with a tmpfs, and the
  command's nested user namespace. The first step that fails is named in the
  error; the sysctls only say how to enable it (SANDBOX-001 rule 1,
  DIST-002-S05).

## Amendment (2026-12-05)

Records how violations are detected on Linux, as implemented and measured,
and two requirement changes that follow from running real builds under
detection. The decision (Jolt's own sandbox, enforcement by namespaces,
detection by seccomp user notification) stands.

- **Where the supervisor runs.** Not in the client or worker, but in
  sandbox-init, the job's PID 1, which is Jolt's own code and runs outside
  the job's nested user namespace. The job's command is started as Jolt
  again (`__jolt-sandbox-exec`), which sets `PR_SET_NO_NEW_PRIVS`, installs
  the filter with `SECCOMP_FILTER_FLAG_NEW_LISTENER`, hands the listener's
  number to sandbox-init over a pipe and then executes the command.
  Sandbox-init takes the listener with `pidfd_getfd` and answers each
  notification with `SECCOMP_USER_NOTIF_FLAG_CONTINUE` from its poll loop,
  beside the DNS trap. It reads the path from the job's memory
  (`process_vm_readv`), resolves it against the calling process's cwd or
  dirfd, looks it up in the job's file system (its own root) and, if
  missing there, in the machine's (a descriptor of the machine's root,
  opened before `pivot_root`, with `openat2` and `RESOLVE_IN_ROOT`). The
  violations go to a file in the sandbox's scratch directory, which the
  client or worker reads with the job's result. The round trip doesn't
  involve the client's or worker's scheduler, and a job's notifications
  never wait for another job's.
- **Measured cost.** 96 compiles of `jolt.lib`, `-j 8`, three runs each
  with and without the filter: the median compile was 1.1% slower, the sum
  of the per-compile medians 3.1%. A compile makes about 20,000 path calls
  that are notified (10,752 to 22,808), about 25 µs each. Well within the
  10% that would make this decision wrong for O1.
- **What counts as a violation (SANDBOX-001 rules 6 and 7, as amended).**
  Under the rules as first written, every compile through Nix's bash
  wrapper (bash opens `/dev/tty`), every glibc program (locale and time
  zone files), every program linked with mimalloc or Go's or Rust's runtime
  (`/sys/kernel/mm/transparent_hugepage`, `/sys/fs/cgroup`), and CMake's and
  Meson's PATH searches broke a rule. Reading, listing or checking a hidden
  path is now a violation only below the workspace root, the local cache's
  directory or the user's home directory, where what a job could read
  would be the user's files; elsewhere the job just sees "not found".
  Executing a hidden program that exists is a violation anywhere, and so is
  any write outside what the job can write. The supervisor checks those
  three roots lexically, on the path as the job named it.
- **The job's own directories at fixed paths (SANDBOX-001 rule 18,
  CXX-001 rule 1).** The force "Jobs see real paths" now holds for the
  workspace, the toolchain and host programs only. The output, temp and
  home directories and the staged dependency artifacts (the staging
  directory's `deps/`, ADR-0020) are bind-mounted at `/jolt/out`,
  `/jolt/tmp`, `/jolt/home` and `/jolt/deps`, the fixed paths CXX-001's
  prefix maps already used, so the user's name and the local cache's path
  don't appear in what a job sees of them, and no directory above them
  exists. The executor rewrites the staging directory's paths in a job's
  command, environment and generated files to those paths, and back in
  what it reads from the job (depfiles).
- **Nested sandboxes (SANDBOX-009).** The kernel allows one seccomp
  listener per chain of filters, so a Jolt sandbox started inside a job
  (Jolt's own tests in `jolt.verify`) can't install its listener, and the
  outer job's supervisor would report the inner jobs' deliberate
  violations as its own. A job whose rule grants `caps.sandbox` therefore
  runs without the outer listener and DNS trap: its first process installs
  a filter that only refuses `io_uring_setup`, `open_by_handle_at` and
  foreign architectures' calls, and the sandboxes it starts install their
  own listeners. The namespaces confine it as before; only the reporting
  is off.

## Amendment (2026-12-07): 32-bit ABIs and registered emulators (SANDBOX-010)

The filter no longer refuses every foreign architecture's calls. On x86-64
it also accepts i386 (`AUDIT_ARCH_I386`), and on AArch64 AArch32
(`AUDIT_ARCH_ARM`), each with its own table of the path and network calls
the supervisor inspects; i386's `socketcall` is decoded into connect,
sendto and sendmsg. `io_uring_setup` and `open_by_handle_at` stay refused in
every ABI, and x32 stays refused. The supervisor reads a 32-bit process's
arguments as 32-bit values and its structures in the 32-bit layout. The
filter of a `caps.sandbox` job (SANDBOX-009) accepts the same ABIs.

An emulator registered with binfmt_misc with the F flag is opened by the
kernel at registration and runs in any mount namespace. One registered
without F is looked up by path when a program is executed, inside the job's
mount namespace: a job granted `caps.emulation` has each enabled
registration's interpreter (and, if dynamically linked, its loader and
libraries) bound read-only at its path. The emulator runs inside the
sandbox as a native program, so its calls are checked as usual.


## Amendment (2026-12-25): detection only in a build that audits (SANDBOX-011)

Enforcement and detection were decided together, and measured apart since.
Enforcement is the namespaces: what a job can't use isn't in its sandbox.
Detection is the seccomp filter that sends every path and network call to
the supervisor, which only reports. A compile with hundreds of include
directories makes thousands of such calls, most of them failed lookups of a
header in a directory that doesn't hold it, and each one costs the trip to
the supervisor and back: about 10 µs of CPU time, which the 2026-12-05
amendment found well within budget for the builds measured then.

On the reference workspace (vision.md O1; 2,000 tasks, 20,000 compiles, up
to 2,000 include directories for a compile; cold caches, 8 CPUs) it isn't:

| | 243 tasks | all 2,000 tasks |
| --- | --- | --- |
| every job watched | 24.3 s, 177 CPU-s | 553 s, 3,816 CPU-s |
| no job watched | 18.5 s, 129 CPU-s | 325 s, 2,016 CPU-s |
| Bazel 9.4 with its sandbox | 24.3 s, 163 CPU-s | 384 s, 1,898 CPU-s |

Watching is about 43% of the whole build's CPU time there, and it doesn't
make artifacts any more correct: a job that isn't watched still can't read,
write or reach what its sandbox doesn't show.

So detection becomes something a build asks for (SANDBOX-011): a build that
audits (`--audit`, or `audit = true` in the workspace block) runs every job
with the filter and the supervisor as before, and any other build runs
every job as a `caps.sandbox` job runs (SANDBOX-009), with the filter that
only refuses `io_uring_setup` and `open_by_handle_at` and no listener. The
mechanism of detection is unchanged.

Not chosen now: keeping detection on for every build and making it cheap,
by watching only the calls that write, execute or connect with the filter
and catching reads below the workspace, the local cache and the home
directory with a file system of Jolt's own mounted there (FUSE), which
would see only the lookups of what the sandbox hides. It needs `/dev/fuse`
on every machine that runs jobs and a second mechanism beside the first.
It stays open as a way to make audits themselves cheaper.

## Amendment (2026-12-28): the macOS spike

The spike that "Consequences" asks for ran on macOS 15.8 (Apple silicon):

- An account in the group `admin` reads its processes' Seatbelt denials with
  `log stream`, without `sudo` or a password. A stream started before the
  job had all of them 0.1 s after the last command ended, with the program,
  its process ID, the access and the path.
- A standard account can read neither the stream ("Must be admin to run
  'stream' command") nor the stored log.
- An outside connection's denial has the port and not the address
  (`network-outbound remote:*:80`).

So macOS detects violations for administrators. For other accounts Jolt
refuses the audit instead of running one that would report nothing
(SANDBOX-011 rule 9), and a blocked connection is named by its program and
port (SANDBOX-001 rule 14). Both were approved by the user on 2026-12-28.
Builds that don't audit need no administrator.

## Amendment (2026-12-29): what the macOS sandbox can't do

Building it (docs/macos-port.md) found four limits, which the user accepted
the same day (SANDBOX-001 rule 14, SANDBOX-011 rule 9):

- `file-test-existence` must be allowed, or a missing path would look
  forbidden, so an existence check alone isn't reported.
- `getcwd` opens the working directory for reading, so a job can list it. It can also list the directories that directly hold
  files it reads, where Python looks for modules.
- A filter on the address `localhost` matches every address of the machine,
  so these count as its loopback.
- A worker whose account isn't an administrator's can't audit: an audited
  job fails there.

A read of `~/.CFUserTextEncoding` isn't reported either, as Apple's frameworks
make it in every program that uses them.
