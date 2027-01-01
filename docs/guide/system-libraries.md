# System libraries

This page is about linking C/C++ code with libraries that Jolt doesn't
build: those installed on the machine, such as OpenSSL or zlib from your
distribution. Read it when a task of yours needs `-lssl`, `-lz` or a
library that pkg-config describes. It builds on [C and C++](cxx.md), which
explains tasks that build libraries and programs, their `requires` and
their artifacts. To have Jolt build such a library from source instead, so
that it needn't be installed, see
[Third-party packages (joltpkgs)](../joltpkgs.md).

Why declare such a library, when a linker flag would do? Because Jolt
caches every link under its **fingerprint**, a hash of everything that
influences the result (see [Caching and fingerprints](../caching.md)). A
library that the linker picks up from the machine without Jolt knowing
would be missing from that hash, and an updated library would leave stale
programs in the cache. A declared library is part of the fingerprint of
each link that uses it, and the link's job is allowed to read it.

## Declaring and requiring a system library

A **system library** is a library installed on the machine, such as
OpenSSL or zlib from your distribution, that C/C++ tasks link with
`-l<name>`. Declare it once with `syslib` in a `*.rules` file in the
workspace's rules directory, the directory that `rules` in
`jolt.workspace` names (see
[Where rules live](../rules/writing-rules.md#where-rules-live)):

```jolt
# rules/system.rules
syslib openssl { libs = ["ssl", "crypto"] }

syslib zlib { libs = ["z"] }
```

The name after `syslib` is the name recipes use for the library. `libs`
is a non-empty list of library names, as the linker's `-l` takes them:
OpenSSL is the two libraries `libssl` and `libcrypto`.

Tasks require a system library like a task, with `syslib.<name>` in
`requires`:

```jolt
task net {
  use rule.cxx.library
  requires    = [syslib.openssl]
  cxx.sources = glob("src/*.cpp")
}

task app {
  use rule.cxx.executable
  requires    = [net]
  cxx.sources = ["main.cpp"]
}
```

`net` is a static library whose code calls OpenSSL. `app` requires only
`net`, yet the link of `app` passes `-lssl -lcrypto` after the archive of
`net`. That works as follows:

- To the tasks that require it, a system library looks like a library
  task. It has one artifact, `archive`, whose `libs` field holds its
  names. The artifact holds no files: the library stays where it is
  installed.
- Like every `archive` artifact, it is transitive: a task also sees the
  archives of its dependencies' dependencies. So executables and shared
  libraries link a system library even when they reach it only through
  static libraries, as `app` does through `net`. The exception is a
  private dependency (a `requires` entry marked `private`), which isn't
  passed on; see
  [Named artifacts and dependencies](../language/artifacts.md).

What Jolt does with a system library:

- **Headers.** A system library's headers are those in the toolchain's
  default include directories, such as `/usr/include`. The toolchain's
  identity already covers the files there (see
  [Toolchains installed on the machine](configurations.md#toolchains-installed-on-the-machine)),
  so they need no declaration.
- **Resolution.** On the machine that runs a link, each name resolves to
  the file the linker would use: `lib<name>.so`, or `lib<name>.a` if there
  is no shared library, in the toolchain's default library directories.
  With a [Nix toolchain](configurations.md#nix-toolchains), names also
  resolve in the `-L` directories of `NIX_LDFLAGS`. A name that resolves to
  no file fails the link, naming the library, the name and the machine.
- **Fingerprints.** Each link that sees a system library includes the name
  and the content hash of the file each of its names resolves to. Updating
  `libssl.so` relinks, and only relinks: no compile runs again.

Requiring a system library that isn't defined is an error naming it, and
two definitions of one system library are an error naming both.

## Libraries described by pkg-config

Some libraries, such as GLib or GTK, need compile and link flags that only
their pkg-config module knows: include directories outside the default
ones, defines, further libraries. For such a library, name the module
instead of `libs`:

```jolt
# rules/system.rules
syslib glib {
  pkgconfig = "glib-2.0"
}
```

A task requires it in the same way, with `requires = [syslib.glib]`, and
its compiles and links get the flags of the module `glib-2.0`.

A system library sets `libs` or `pkgconfig`: both, or neither, is an
evaluation error (an error Jolt reports while it evaluates the recipes,
before any job runs) naming the system library and where it is defined.

- **Resolution.** Jolt has a pkg-config of its own built in; the
  machine's `pkg-config` is never run and needn't be installed. Jolt's
  resolves the module on the machine that runs each job that sees the
  library, when the job is staging, that is, while that machine prepares
  the job's sandbox and inputs. It searches, in this order:

    1. the directories of the client's (or worker's) `PKG_CONFIG_PATH`;
    2. the `pkgconfig/` subdirectory of each of the toolchain's default
       library directories;
    3. `<prefix>/share/pkgconfig` for the prefix of each of those
       directories, such as `/usr`.

  The modules that a module's `Requires` lines name are resolved the same
  way. A module that isn't found fails the job, naming the system library,
  the module and the machine.
- **Flags for compiles.** Compiles of C/C++ tasks that see the library,
  of every language, get the module's `--cflags`. Its include directories
  and defines come after the task's. Its other cflags (such as `-pthread`)
  come before `cxx.flags`, in dependency order, so that the task's own
  flags can override them.
- **Flags for links.** Links get the module's `--libs`, after the task's
  libs and inside the link group (see
  [What the settings become](cxx.md#what-the-settings-become)). Like every
  archive artifact it is transitive, except through a private dependency.
- **What the jobs may read.** The jobs may read the include and library
  directories the flags name.
- **Fingerprints.** A compile's fingerprint covers the module's name,
  version and cflags, and the files (by path and content) of the include
  directories its cflags name, except the toolchain's default ones: an
  updated `glibconfig.h` recompiles. A link's covers the module's libs and
  the content hash of the file each `-l` resolves to, in the module's
  `-L` directories or the toolchain's.
- **Meson and CMake.** A third-party project built with `rule.meson` or
  `rule.cmake` often looks for its dependencies with pkg-config itself.
  When such a task requires the system library, the project finds the
  module through Jolt's pkg-config, with the same flags (see
  [Meson projects](meson.md#pkg-config) and
  [CMake projects](cmake.md#pkg-config)). That pkg-config answers only for
  what the task requires, and for no other module of the machine.

> TODO(docs): with `meson.opaque = false` or `cmake.opaque = false`, the
> per-edge modes, a module whose flags name directories of the machine,
> such as `-I/usr/include/glib-2.0`, fails the import job, which accepts
> no such path (CMAKE-002, MESON-002); it is an open question whether it
> should. Use the opaque mode for such projects for now.

In a Nix shell, a library file, or a pkg-config module's include
directory, that lies in a store path of the shell's closure is identified
by that store path's name and its path in it, not by its contents (see
[Building in a Nix shell](../remote-builds.md#building-in-a-nix-shell)).

## With a toolchain from a task

Everything above is about a toolchain installed on the machine. A
configuration can instead use a gcc or clang toolchain that a task
provides, such as an SDK the task downloads and unpacks (see
[A toolchain from a task](configurations.md#a-toolchain-from-a-task)).
Such an SDK usually brings a sysroot with the libraries of its target.
The system libraries of that configuration are then those of the SDK, not
of the machine. The `syslib` definitions and the `requires` entries stay
as they are; what changes is where Jolt looks. It looks only in the
toolchain's artifact, the unpacked SDK:

- **Libraries.** Each name of `libs` resolves to `lib<name>.so`, or
  `lib<name>.a`, in the toolchain's library directories that lie in the
  toolchain artifact, such as the sysroot's `usr/lib`. Those are the
  directories the toolchain's driver reports with `--sysroot`
  (`-print-search-dirs`, run in a sandboxed job).
- **pkg-config modules.** A module is searched in the `pkgconfig/`
  subdirectory of each of those directories, then in `share/pkgconfig` of
  the prefix of each. An SDK's sysroot names its directories as its
  target sees them (`prefix=/usr`), not as they lie in the artifact. So
  when the toolchain's export names a `sysroot`, an absolute `-I` or `-L`
  directory of the module is taken as the sysroot's, as pkg-config's
  `PKG_CONFIG_SYSROOT_DIR` makes it: `-I/usr/include/glib-2.0` is the
  sysroot's `usr/include/glib-2.0`. The answers to `--variable` stay as
  the module defines them.
- **Nothing of the machine.** The machine's library directories,
  `NIX_LDFLAGS` and `PKG_CONFIG_PATH` aren't searched, so a cross build
  never links a library of the build machine. A library or module the
  toolchain artifact doesn't have fails the job, naming the system library,
  the library or module and the toolchain task; so does a module whose
  `-I` or `-L` directory lies outside the toolchain artifact.
- **Fingerprints.** The sysroot is part of the toolchain artifact, which
  the toolchain's identity covers. A job's fingerprint therefore holds
  only the system library's `libs` or module name, not the libraries'
  contents, and a change to the SDK runs the jobs that use it again. Jolt
  finds the libraries when it stages a job, on the machine that runs it,
  and a worker (a machine that runs jobs for a
  [remote build](../remote-builds.md)) needn't have them installed.

This applies to gcc and clang toolchains. An msvc toolchain from a task
finds its system libraries as the sections above describe.

## syslib or cxx.libs

`cxx.libs = ["pthread"]` on a task also links a library by name. That
suits the libraries that belong to the toolchain's C and C++ runtime,
such as `pthread`, `m` and `dl`. Use `syslib` for the other libraries
installed on the machine, whose updates should relink what uses them. A
link doesn't even find those through `cxx.libs`: of the machine's
system library directories, such as `/usr/lib/x86_64-linux-gnu`, a job
may read only the toolchain's runtime files and the system libraries it
requires (see
[System library directories](../rules/sandbox.md#system-library-directories)).

> TODO(docs): no requirement says whether a link's fingerprint covers the
> files that `cxx.libs` names resolve to; DSL-018 specifies this only for
> system libraries.

Next: [Configurations and toolchains](configurations.md).
