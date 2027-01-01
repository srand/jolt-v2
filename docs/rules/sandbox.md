# The sandbox

Every job that runs a command runs in a **sandbox**: a confinement in
which the command sees only the files it was given, can write only to its
own directories, and has no network.

The sandbox is what makes a cached result trustworthy. Jolt reuses a
job's result whenever the job's **fingerprint** is unchanged; the
fingerprint is a hash of everything that influences the result, such as
the command and the contents of the input files (see
[Caching and fingerprints](../caching.md)). That is only safe if the
fingerprint really covers everything the command read. In the sandbox, a
job can't read something that isn't in its fingerprint, and can't leave
anything behind that a later job could pick up. There is no option to
turn it off; a job whose sandbox can't be set up fails.

Read this page when a command can't find a file or program that is on
your machine, when a job fails with a sandbox violation in an
[audit](#audits), when you write a
rule (see [Rules and jobs](writing-rules.md)) and need to know what its
jobs may do, or when you set up a machine to run Jolt
([What the machine needs](#what-the-machine-needs)).

A sandbox is not a container: a job sees the machine's real toolchain and
host programs at their real paths. Most of this page describes Linux;
[Other platforms](#other-platforms) says what differs elsewhere.

## What a job can read

A job can read what its rule and task declare for it, and a fixed set of
system files. In detail:

- its declared `inputs` (the files that the job block of its rule
  lists, see [job](writing-rules.md#job));
- the dependency artifacts its rule reads, including the programs of its
  [tools](tools-and-hosts.md#tools). An artifact is the cached output of
  a job; the dependency artifacts are those of the tasks that the job's
  task requires;
- its toolchain, the compiler suite of the configuration the task is
  built in: the toolchain's installation directory, the compiler's
  default include and library directories (for a clang with which
  `-stdlib=libc++` works, also libc++'s include directories, such as
  `/usr/lib/llvm-21/include/c++/v1`, whatever `-stdlib` the job uses),
  the configuration's sysroot,
  and the loader and shared libraries of the toolchain's programs (for a
  toolchain from a task or from Nix, see
  [Configurations and toolchains](../guide/configurations.md)). Of the
  machine's system library directories, though, only the toolchain's
  runtime files ([below](#system-library-directories));
- its declared [host programs](tools-and-hosts.md#host-programs), the
  programs installed on the machine that its rule names with
  `use host.<name>`, and their `dirs`;
- for a link, the [system libraries](../guide/system-libraries.md) it
  links;
- for a dynamically linked program of a dependency artifact that its
  command runs, such as a test program built with the machine's gcc: the
  loader and the shared libraries it needs, found as the machine's loader
  finds them (its RUNPATH, the loader cache, then the default
  directories), such as `libstdc++.so.6` in `/usr/lib/x86_64-linux-gnu`
  and the system libraries it links. They aren't the job's inputs: the
  program's own fingerprint covers what it was linked with. A library the
  machine doesn't have is no error of Jolt's; the program fails as its
  loader reports. Libraries beside the program in its artifact are read
  with the artifact, and in a configuration that
  [runs its jobs inside an image](../guide/containers.md#running-jobs-inside-an-image)
  the image's own libraries serve;
- its own output, temp and home directories;
- the system files and devices that ordinary programs need (below).

Everything else looks to the job as if it doesn't exist. A command that
opens such a file gets "No such file or directory", exactly as if the
file weren't on the machine, and what it does next is up to the command:
a compiler stops with an error, a script that ignores the error carries
on without the file. Either way the job's result doesn't depend on the
file, which is all the cache needs.

When a command can't find something you know is there, the usual reason
is that the job didn't declare it. An [audit](#audits) tells you which
file, program or address it was.

## Audits

A build can **audit** its jobs: watch what every command tries, and fail
a job that reaches for something it didn't declare, naming it. Such an
attempt is a **violation**. A build audits only when you ask it to:

```console
$ jolt build --audit app
failed app@linux-amd64-gcc job out.txt (0.0 s)
sh: 1: cannot open secret.txt: No such file
app@linux-amd64-gcc job out.txt: the sandbox forbids what it tried: read /home/you/ws/app/secret.txt
build failed in 0.1 s: 11 succeeded, 1 failed
```

Here the job's command, a shell script, opened `app/secret.txt`, a file
of the workspace that isn't among the job's inputs. The second line is
the script's own complaint: it saw no such file, as it would without
`--audit`. The script ignored that and exited with 0, so without
`--audit` the job would have succeeded, and the build would have said
nothing more about it. In the audit the job fails, with the third line
naming what it reached for, and publishes no artifact.

These are violations:

- reading, listing or checking a path that exists below the workspace
  root, the local cache's directory or your home directory, where the job
  would see your files;
- running a program that exists anywhere on the machine, such as
  `/usr/bin/git` when the rule doesn't use `host.git`;
- writing anywhere outside [what the job may write](#what-a-job-can-write);
- connecting to anything but the job's own loopback, or looking up a
  host name ([Network](#network)).

Anything else is fine in an audit too: a program that looks for
`/etc/ssl`, `/dev/tty`, locale files or a name in each directory of
`PATH` just sees that they don't exist. Programs probe for such things
all the time, and failing them for it would fail every job.

To fix a violation, declare what the job needs: add the file to the
job's `inputs`, name the program as a
[host program](tools-and-hosts.md#host-programs) or build it as a
[tool](tools-and-hosts.md#tools), or make the command write below
`${out}`.

**Why a build doesn't audit by default.** The job is confined the same
with and without an audit: the file is hidden, the write is refused and
the connection fails in both. What an audit adds is the report, and the
report is expensive. To know what a command tried, Jolt has the Linux
kernel stop the command at every system call that names a path or an
address and ask Jolt about it, and a compiler makes thousands of those.
On a workspace of 20,000 small C++ files, a build from scratch took 504 s
with `--audit` and 313 s without, on the same 8 CPUs. So builds
run without it, and you audit when you want the answer.

**When to audit.** Audit when a command fails because it can't find
something, when you write or change a rule, and from time to time in
continuous integration, to catch a job that quietly depends on a file it
doesn't declare. Such a job isn't wrong to cache, since it never gets
the file; it is usually a sign that the recipe forgot an input, and that
the command does something else than you think.

**An audit checks the jobs that run.** Whether a build audits isn't part
of a job's fingerprint, so an audit uses the artifacts that builds
without one made, and the other way round. A job whose artifact is in the
cache doesn't run and isn't checked. To audit jobs that are already
built, run them again:

```console
$ jolt build --audit --force app        # the jobs of app
$ jolt build --audit --salt audit app   # app and everything it requires
```

`--force` runs the jobs of the tasks you name; a salt gives every job
another fingerprint, so that all of them run, and the artifacts of those
builds are kept apart from the others (see [`jolt build`](../reference/cli.md#jolt-build)).

**For every build of a workspace.** To have every build of a workspace
audit, set `audit` in the workspace block of `jolt.workspace`:

```jolt
workspace {
  audit = true
}
```

`jolt build --no-audit` then builds once without it. The command line
always wins: `--audit` audits whatever the workspace says. `jolt monitor`
takes both options too; the jobs that other commands run, such as
`jolt generate`'s, follow the workspace's setting.

In a build that uses a cluster, the build's choice goes with each job:
a [worker](../cluster-by-hand/workers.md) audits the jobs of a build that
audits, and no others. A worker's sandbox holds only the job's declared
files, not your workspace, so a workspace file the job didn't declare
isn't there to be named; an audit on a worker names the programs,
writes and connections.

The jobs of a rule that uses [`caps.sandbox`](#capabilities) are never
audited.

### System library directories

A machine keeps every installed library in a few shared directories. If a
job could read all of them, a link could pick up any library the machine
happens to have, and the result would differ from machine to machine. So
a job reads only the toolchain's own files there, and links any other
library only when its task requires it as a
[system library](../guide/system-libraries.md). The rest of this section
says exactly which directories and files those are; you need it only when
a link doesn't find a library that is installed.

`/lib`, `/lib32`, `/lib64`, `/libx32`, `/usr/lib`, `/usr/lib32`,
`/usr/lib64`, `/usr/libx32`, `/usr/local/lib` and `/usr/local/lib64`; a
cross toolchain's `/usr/<triple>/lib`, `lib32`, `lib64` and `libx32`, and
those of `/usr/local/<triple>`, such as Debian's
`/usr/aarch64-linux-gnu/lib`; and the directories directly in them, such
as the multiarch directory `/usr/lib/x86_64-linux-gnu`, are the machine's
**system library directories**, where every library the machine has
installed lives. When
the compiler reports one of them among its default library directories, a
job reads of it only the toolchain's **runtime files**, the files that its
toolchain's identity covers:

- what the C and C++ drivers read when they link a minimal program, as an
  executable, as a shared library and as a static executable (`-static`),
  as their `-v` output and the linker's `--trace` name them, following
  linker scripts. With Ubuntu's gcc 15 and clang 21 that is, from the
  system library directories, `Scrt1.o`, `crti.o`, `crtn.o`, `libc.so` and
  the files it names (`libc.so.6`, `libc_nonshared.a` and the loader
  `ld-linux-x86-64.so.2`), `libm.so` and the files it names (`libm.so.6`,
  `libmvec.so.1`) and `libgcc_s.so.1`, and for the static link `crt1.o`,
  `libc.a`, and `libm.a` and the files it names (`libm-2.43.a`,
  `libmvec.a`). A toolchain that can't link statically, without `libc.a`,
  goes without these: only a job's `-static` link then fails;
- for a clang with which `-stdlib=libc++` works, what its C++ driver reads
  when it links a minimal program with `-stdlib=libc++`: with Ubuntu's
  clang 21, `libc++.so` and the files it names (`libc++.so.1`,
  `libc++abi.so`);
- and, where the library directories hold them, `crt1.o`, `rcrt1.o`,
  `crti.o`, `crtn.o`, `libc.so`, `libc.a`, `libm.so`, `libm.a`,
  `libpthread`, `libdl`, `librt`,
  `libutil`, `libresolv` and `libatomic` (`.so` and `.a`), `libstdc++.so`,
  `libstdc++.a`, `libsupc++.a`, `libc++.so`, `libgcc.a`, `libgcc_s.so` and
  `libgcc_eh.a`, each the first the compiler's `-print-file-name` finds.

The compiler's own directories below them, such as gcc's
`/usr/lib/gcc/x86_64-linux-gnu/16` or clang's `/usr/lib/llvm-21/lib`, it
reads whole: that is where clang finds the GCC installation whose
libstdc++ it uses. Any other library of a system library directory, such
as `libz.so` of `/usr/lib/x86_64-linux-gnu` or of
`/usr/aarch64-linux-gnu/lib`, a job links only as a
[system library](../guide/system-libraries.md) it requires: a link with
`cxx.libs = ["z"]` doesn't find it.

## What a job can write

Only three directories, plus devices such as `/dev/null`:

- its output directory (`${out}`), where the command writes the outputs
  the job declares;
- its temp directory;
- its home directory.

On Linux the job sees them at `/jolt/out`, `/jolt/tmp` and `/jolt/home`,
and the dependency artifacts it reads below `/jolt/deps`. These are the
same paths on every machine, whatever the local cache's path (the local
cache is the cache on the machine that runs the job, where these
directories really are) and your user name.

macOS can't show a program a file elsewhere than where it is, so a job sees
its own directories at their real paths there. Some rules need a fixed path
all the same: CMake, for example, writes the names of the source and build
directories into the files it generates, which later jobs read. On Linux those
are `/jolt/src` and `/jolt/build`. On a Mac each job gets a private directory,
such as `/private/tmp/jolt-job-3f9a1c07be52`, with `src` and `build` in it.
When the job ends, Jolt replaces that name in everything the job wrote with
`jolt-job-000000000000`, so that the result is the same whichever job made it.
You may meet the name with the zeros in an installed file, for example when a
program has its source directory compiled in. Jolt can't replace a name inside
a compressed file, such as a zip archive that the project's build makes.

The home and temp directories are empty when the command starts and
removed when the job ends, so nothing passes from one job to the next
through them. After the command ends, every process it started is killed:
a job can't leave a daemon running.

## Network

A job has no network beyond its own loopback. What a server answers isn't
part of a job's fingerprint, so a job that downloads could give another
result tomorrow.

A job has a private loopback interface (`127.0.0.1` and `::1`) that only
its own processes can reach, so tests can run local servers. Any other
connection fails, and so does a DNS lookup: the command gets an error
such as "Network is unreachable", and usually fails with it. A CMake
project that downloads with `FetchContent` during its build fails this
way; download sources with [rule.http.get](../guide/downloads.md)
instead. In an [audit](#audits), the job fails with an error naming the
address or host it tried to reach, whatever its command made of the
failed connection.

A job whose rule grants it the [network capability](writing-rules.md#capabilities),
`use caps.network`, uses the network of the machine that runs it instead,
on your machine or on a [worker](../cluster-by-hand/workers.md) (a process that
runs jobs on a machine of a build cluster): it can resolve host names
and connect to any address. On Linux it can also read what name resolution
and TLS trust need: `/etc/resolv.conf`, `/etc/hosts` (the machine's, not
the one with only `localhost`), `/etc/nsswitch.conf`, `/etc/ssl/certs`,
and the files their symbolic links name. Everything else in this page
applies to it unchanged.

## Capabilities

A **capability** is a permission beyond the sandbox that a rule, or a
task in a use block, grants to jobs with `use caps.<name>`;
[Rules and jobs](writing-rules.md#capabilities) shows how. Besides the
network, a rule can grant its jobs `/dev/kvm`, a named device, a secret
or the machine's emulators. This section says what each gives a job and
what the machine must offer for it.

They come from the machine that runs the job. On your machine, what it
offers is declared in your **machine file**,
`$XDG_CONFIG_HOME/jolt/machine.conf` (by default
`~/.config/jolt/machine.conf`), and on a worker in
[`worker.conf`](../reference/cli.md#jolt-worker). A machine file looks
like this:

```text
machine {
  cpus        = 8                                # the machine's CPU limit (default: logical CPUs)
  devices {
    board1 = "/dev/ttyUSB0"
  }
  secrets_dir = "/home/me/.config/jolt/secrets"  # chmod 700, its files chmod 600
}
```

`devices` gives names to device paths, for `caps.device.<name>`, and
`secrets_dir` names the directory that holds the secrets' values, one
file per secret. `cpus` has nothing to do with capabilities: it sets the
machine's CPU limit (see [Resources](resources.md#how-the-machine-uses-them)).
A `cpus` that isn't an integer of at least 1 is an error naming the file,
its line and the value, and no build starts.

Windows machines offer no devices: on Windows (where the machine file is
`%APPDATA%\jolt\machine.conf`) a `devices` block, in the machine file or in
`worker.conf`, is an error naming the file and its line, and no build or
worker starts. A job that needs `caps.device.<name>` fails there as on any
machine that doesn't declare the device, and a distributed build never
sends it to a Windows worker. Nor does a Windows machine offer `caps.kvm`.

What each capability gives:

- **`caps.kvm`**: the job can read and write `/dev/kvm`, on a machine where
  it exists and your user can read and write it; any number of jobs may
  use it at once. On a machine without it, the job fails before its command
  runs, saying the machine has no usable `/dev/kvm`.
- **`caps.device.<name>`**: the job can read and write the path the machine
  declares as `<name>`, and no other device beyond those below. One job at
  a time uses a device, across every Jolt build and worker of the machine:
  another job that needs it waits, without holding CPUs. A machine that
  doesn't declare the device, or whose path for it doesn't exist, fails
  the job, naming it.
- **`caps.secret.<name>`**: for jobs that need a credential, such as an
  upload token, which must not be written in a recipe.
    - The job gets the secret's value as the environment variable
      `JOLT_SECRET_<NAME>` and as the file `secrets/<name>` in its temp
      directory, readable only by it; no other secret of the machine.
    - The value comes from `JOLT_SECRET_<NAME>` in the environment of
      `jolt`, or else the file `<name>` of `secrets_dir`.
    - A `secrets_dir` or file that others can read or write is refused,
      saying to run `chmod 700` or `chmod 600`. On Windows, one is refused
      whose ACL grants any access to a user or group other than its owner,
      SYSTEM and the Administrators group; the error names that user or
      group and says to remove the entry, for example with
      `icacls <path> /inheritance:r /grant:r <owner>:F`.
    - A build that would run such a job on your machine without the secret
      fails before it starts, naming the secret and where it was looked
      for.
    - Every occurrence of the value in the job's output and log is shown
      as `****`, and the value never appears in Jolt's output, logs,
      fingerprints, `jolt inspect` or anything sent to the scheduler or
      the shared cache (the servers of a build cluster). Changing it
      doesn't run the job again.
- **`caps.sandbox`**: for jobs that start Jolt sandboxes of their own, such
  as Jolt's own tests. On Linux the job is never audited, not even in a
  build that [audits](#audits). Jolt detects violations with a seccomp
  listener, a kernel mechanism that reports a process's system calls, and
  Linux allows one per process: so the job gets none, and the sandboxes
  it starts can install theirs and detect their own jobs' violations.
  The job itself is confined as any other: what it can't see still looks
  as if it doesn't exist, its writes outside its directories are refused
  and its connections fail, but none of that is reported or fails the
  job; it fails only when its command does. Any machine offers it. On macOS and Windows it changes nothing but the fingerprint.
- **`caps.emulation`**: for jobs that run programs of another architecture
  through an emulator registered with the kernel's `binfmt_misc`, such as
  `qemu-user`. (`binfmt_misc` is the Linux mechanism that starts a
  registered interpreter when a program of a given format is run.) The job can read the interpreter of each enabled
  registration, at the path the registration names, and, for one that is
  dynamically linked, its loader and libraries; they aren't the job's
  inputs, and changing the emulator doesn't run the job again. A machine
  offers it when `/proc/sys/fs/binfmt_misc` has at least one enabled
  registration; on one that doesn't, the job fails before its command
  runs, saying no emulator is registered with binfmt_misc. Only emulators
  registered without the `F` flag need it (see below).

## 32-bit and emulated programs

This section matters when a job runs programs that aren't native 64-bit
programs of the machine: the tools of an older or embedded SDK, or
programs built for another architecture, such as the tests of a
cross-compiled library.

On Linux a job's programs may be 32-bit: i386 programs on an x86-64
machine, such as the tools of a Yocto SDK built for i686, and AArch32
programs on an AArch64 machine whose CPU runs them. They run in the
sandbox as 64-bit ones do, and in an [audit](#audits) what they try is
checked the same way: a read of a hidden file of the workspace or a
connection (through i386's `socketcall` too) is a violation exactly as
it is for a 64-bit program.
The x32 ABI isn't supported.

A program of an architecture the machine doesn't run natively runs when the
kernel has an emulator for it registered with `binfmt_misc`. An emulator
registered with the `F` flag (as Debian's and Ubuntu's `qemu-user-binfmt`
registers them) runs in every job's sandbox: the kernel opened it when it was
registered. One registered without `F` is looked up by its path when the
program starts, inside the sandbox, so it runs only in the jobs of a rule
that uses `caps.emulation`; in any other job such a program doesn't
start, and the command that ran it gets "No such file or directory",
which is about the emulator, not the program. In an [audit](#audits) the
job fails with an error that names the program, the emulator and
`caps.emulation`. A job that ran a program under emulation is cached like
one that ran it natively.

## Environment

A job doesn't inherit the environment of your shell: a variable that is
set on one machine and not on another would change results without
changing a fingerprint. A job's environment holds only:

| Variable | Value |
| --- | --- |
| `PATH` | The directories of its toolchain's programs, not of its runtime files or libraries, and of its host programs. A gcc or clang of the machine finds `as`, `ld` and `ar` there in its own directories, never in those of your shell's `PATH` ([Configurations and toolchains](../guide/configurations.md#toolchains-installed-on-the-machine)). |
| `HOME` | Its private home directory. |
| `TMPDIR`, `TEMP`, `TMP` | Its private temp directory. |
| `LANG` | `C.UTF-8` |
| `TZ` | `UTC` |
| `USER`, `LOGNAME` | `jolt` |
| | The variables its task lists in `env` ([No hidden inputs](../language/hermetic.md#environment-variables)). |
| | The variables its dependencies export with `export env`, whose `PATH` entries come first ([Configurations and toolchains](../guide/configurations.md#environment-variables-from-a-task)). |
| `JOLT_SECRET_<NAME>` | Each secret its rule grants it ([capabilities](#capabilities)). |

## System files and devices

Ordinary programs expect a few files and devices of a Unix system to be
there. On Linux, a job also gets:

- `/dev/null`, `/dev/zero`, `/dev/random`, `/dev/urandom`, `/dev/fd/*`,
  `/dev/stdin`, `/dev/stdout`, `/dev/stderr`, and a private, empty
  `/dev/shm`. There is no terminal: `/dev/tty` doesn't exist. Other
  devices only through [capabilities](#capabilities).
- a `/proc` that shows only the job's own processes, and of `/sys` only
  `/sys/devices/system/cpu`;
- as many CPUs, through `nproc` and similar, as the job was given;
- a user and group named `jolt` (uid and gid 1000), the only entries of
  `/etc/passwd` and `/etc/group`. Your own user name never appears in the
  job or its fingerprint;
- `/tmp` and `/var/tmp` as its private temp directory;
- an `/etc/hosts` with only `localhost` and the host name the job sees,
  both on the loopback, so that a program that resolves its own host
  name gets 127.0.0.1 without a DNS lookup; unless it has the network
  capability (above).

None of this is part of a job's fingerprint.

## Dependency artifacts

Before a job's command starts, Jolt prepares a **staging directory** for
it in the local cache, with the job's output, temp and home directories
and the artifacts it reads. A job reads the artifacts of its dependencies
where its command names
them, below its own staging directory (`deps/<fingerprint>/` and
`deps/<config>/<task>/<artifact>/`). On Linux these are read-only views of
the local cache's own copy, mounted in the job's sandbox: staging an
artifact costs the same however many files it holds, writes nothing per
file, and many jobs share one copy. A job that tries to write into one
gets a read-only file system error, and the cache's copy stays as it was.
On macOS and Windows each job gets its own copy instead, which its sandbox
lets it read and not write (on Windows a plain copy for now: ReFS's block
cloning isn't used yet).

## Paths in the artifacts

Compilers write paths into what they produce, in debug information and
in `__FILE__`. If those were the paths of your checkout, two machines
would build different objects from the same sources, and a cached object
would name someone else's directories. Jolt avoids both.

Jobs see the real paths of the workspace, the toolchain and host
programs, and on Linux their own directories at fixed paths (above). The
C/C++ compiles and links write fixed paths into what they produce: the workspace
root is `/jolt/ws`, the job's output directory `/jolt/out`, a staged
dependency artifact `/jolt/deps/<config>/<task>/<artifact>`, the temp
directory `/jolt/tmp` and the home directory `/jolt/home`. Debug information and `__FILE__` therefore name
`/jolt/ws/lib/a.cpp`, whoever built the object, and two machines with
different checkout paths build byte-identical objects. Paths in job output
and logs are shown with your real workspace root.

On Windows, the jobs of `rule.cmake` and `rule.meson` do see fixed paths:
`J:/jolt/src`, `J:/jolt/build`, `J:/jolt/deps` and so on. A drive letter
usually belongs to a whole logon session, so that two jobs couldn't both
have a `J:`; but each job has a session of its own there, and with it a
`J:` that no other program on the machine sees. CMake and Meson write
absolute paths into the build directory that they configure, and these
paths are right in every job that builds a part of it, on every machine.

## What the machine needs

Jolt needs no root rights to sandbox jobs, but the kernel
must allow what it uses. On Linux the sandbox is made of unprivileged
user namespaces (the kernel feature that lets an ordinary user give a
process its own view of the file system, the network and the process
list), which need
Linux 5.10 or newer with user namespaces enabled. Before the first job,
`jolt` tries in a short-lived process what the sandbox does (create the
namespaces, map your user, mount a tmpfs); if something fails, the job
fails with an error naming the step and how to enable it:

- `user.max_user_namespaces` must be positive, and on Debian
  `kernel.unprivileged_userns_clone` must be 1.
- Ubuntu 23.10 and newer restrict unprivileged user namespaces with AppArmor
  (`kernel.apparmor_restrict_unprivileged_userns=1`) to programs whose
  AppArmor profile allows them. Jolt's
  [install script](../getting-started.md#install-jolt) installs such a
  profile for the `jolt` it installs. To do it by hand: Jolt's profile is
  `packaging/apparmor/jolt`
  in Jolt's sources. It allows user namespaces for the `jolt` binary and
  confines nothing else. Its name is the binary's real path,
  `/usr/local/bin/jolt`; if yours is elsewhere, change it, then install it
  once:

  ```sh
  sed "s|^profile [^ ]*|profile $(readlink -f "$(command -v jolt)")|" packaging/apparmor/jolt > jolt
  sudo install -m 644 jolt /etc/apparmor.d/jolt
  sudo apparmor_parser -r /etc/apparmor.d/jolt
  ```

  The first command writes a copy of the profile named after the real
  path of your `jolt`; the other two install it and load it.
  The profile follows the path, not the file: replacing the binary at the
  same path keeps it. Setting `kernel.apparmor_restrict_unprivileged_userns=0`
  also works, for every program on the machine.

## Other platforms

The sandboxes of macOS and Windows do the same job with what those
systems offer, and differ in documented ways, such as denying access with
a permission error instead of hiding paths. macOS's is still being
ported. See [Status](../index.md#status-of-this-documentation).

On macOS each command runs with a Seatbelt profile, the sandbox that macOS
itself uses for applications.

- **Files.** A path that the job may not read gives a permission error. A job
  can still check whether such a path exists, and list the names in its
  working directory and in each folder that directly holds a file it may
  read, undeclared files' names included; an audit reports none of this.
- **Network.** Without `caps.network` a job reaches only the machine's
  loopback, which it shares with everything else on the machine. The
  machine's own network addresses count as loopback.
- **Audits.** macOS tells only an administrator's account what the sandbox
  blocked. `jolt build --audit` is refused for another account, and an
  audited job fails on a worker that runs as one, with an error that names
  the worker. An audit names a blocked connection by its program and port.
  macOS leaves a few blocked attempts out of its log each minute. Jolt
  notices when one of a job's may have been among them: if the audit then
  has nothing else to report for the job, the job fails with an error that
  says to build it again.

On Windows each command runs with an AppContainer token of its own, in a
job object. An AppContainer is Windows's confinement for applications: a
process in one can reach only what its identity, a SID, has been granted.
A job object is a group of processes that Windows manages as one.

- **Set-up.** Jolt creates an AppContainer profile for the command,
  deleted when the command ends. Profiles that a killed Jolt left are
  deleted the next time a Jolt process sets up its sandbox.
- **Files.** Jolt gives the profile's SID ACL entries: read and execute on
  the job's inputs, its copies of the dependency artifacts, its toolchain
  and host programs; write on its output, temp and home directories; and
  on its working directory only the right to enter it. The entries are
  removed when the command ends. A path that every AppContainer may read
  already (most of `C:\Windows` and `C:\Program Files` grant ALL
  APPLICATION PACKAGES read access) gets no entry.
- **Directories.** On Linux a directory looks to a job as if it held only
  what the job may read. Windows can't show a directory with only some of
  its entries, and tools such as Go, Cargo and Python fail on a directory
  they can't list. In the workspace, a job can therefore list the
  directories that hold its inputs, and sees the names of all the files
  there. It can't read those it doesn't declare. A tool that picks up
  every file it finds by name fails on such a file: declare it, or move it
  elsewhere. Jobs other than C and C++ compiles, archives and links can
  also list the directories on their `PATH` and those of the programs and
  files they read, because `cmd`, Node.js and Zig need it.
- **The NUL device.** `NUL` is Windows's `/dev/null`. Go, Cargo, CMake,
  Node.js and .NET open it for each program they start. Windows Server
  lets no AppContainer use it, so there Jolt gives each job a `NUL` of its
  own that does the same: reading finds nothing, and what is written is
  dropped. You don't have to be an administrator. A program that asks what
  kind of file `NUL` is finds a pipe there.
- **Tools that an administrator installed.** A job may read a tool's files
  only if Windows's permissions let AppContainers read them. Jolt adds that
  permission itself where you may change it, as in a directory that you
  installed the tool in. `C:\Program Files` mostly has it already. For
  other directories, such as `C:\mingw64`, Jolt's error names an `icacls`
  command that an administrator runs once.
- **Zig on Windows Server.** Zig asks a Windows service for its own path,
  which Windows Server refuses to an AppContainer. Zig tasks run on
  Windows 11 and fail on Windows Server.
- **Symbolic links.** A job can't create any: Windows refuses that in the
  sandbox. A task whose job writes links as outputs has to run on Linux or
  macOS.
- **Named pipes.** Ninja, CMake, Zig and Node.js talk to the programs they
  start through named pipes. Each job has its own: it can't reach another
  job's or the machine's.
- **Violations.** Everything else gets an access-denied error, which
  doesn't fail the job: Windows can't report it, so an
  [audit](#audits) runs the jobs there as any build does. `--audit` and
  `audit = true` are accepted.
- **Network.** The job has no network, not even a loopback, unless its
  rule grants `caps.network`, which gives it the internetClient,
  internetClientServer and privateNetworkClientServer capabilities.
- **Environment.** Its environment has `USERPROFILE` (its home directory),
  `TEMP`, `TMP`, `TMPDIR`, `SystemRoot`, `LOCALAPPDATA` and
  `NUMBER_OF_PROCESSORS`, the number of CPUs it was given, which are also
  its job object's CPU affinity. `TMPDIR` is its private temp directory.
  Windows sets `LOCALAPPDATA`, `TEMP` and `TMP` to directories below that
  one, which belong to the job's AppContainer.
- **Ending.** At its time limit its process group gets `CTRL_BREAK_EVENT`,
  and its job object is terminated 10 s later. When its command ends, the
  job object ends every process still running.
- **Requirements.** A machine that can't create an AppContainer profile
  or a job object (Windows before 8, wine) runs no job: each fails with an
  error naming what is missing.

Next: [C and C++](../guide/cxx.md).
