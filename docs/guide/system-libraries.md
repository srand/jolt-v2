# System libraries

A **system library** is a library installed on the machine, such as
OpenSSL or zlib from your distribution, that C/C++ tasks link with
`-l<name>`. Declare it once with `syslib` in a `*.rules` file in the rules
directory:

```jolt
# rules/system.rules
syslib openssl { libs = ["ssl", "crypto"] }

syslib zlib { libs = ["z"] }
```

`libs` is a non-empty list of library names, as the linker's `-l` takes
them. Tasks require a system library like a task, with `syslib.<name>`:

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

The link of `app` passes `-lssl -lcrypto` after the archive of `net`. A
system library has one artifact, `archive`, whose `libs` field holds its
names and which holds no files. Like every archive artifact it is
transitive (except through a private dependency), so executables and
shared libraries link it even through static libraries.

- **Headers.** A system library's headers are those in the toolchain's
  default include directories, which the toolchain's identity already
  covers.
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
their pkg-config module knows. Name the module instead of `libs`:

```jolt
# rules/system.rules
syslib glib {
  pkgconfig = "glib-2.0"
}
```

A system library sets `libs` or `pkgconfig`: both, or neither, is an
evaluation error naming the system library and where it is defined.

- **Resolution.** The module is resolved by Jolt's own pkg-config on the
  machine that runs each job that sees the library, when the job is
  staging; the machine's `pkg-config` is never run and needn't be
  installed. It searches the directories of the client's (or worker's)
  `PKG_CONFIG_PATH`, then the `pkgconfig/` subdirectory of each of the
  toolchain's default library directories and `<prefix>/share/pkgconfig`
  for the prefix of each, such as `/usr`. `Requires` are resolved the same
  way. A module that isn't found fails the job, naming the system library,
  the module and the machine.
- **Flags.** Compiles of C/C++ tasks that see the library, of every
  language, get the module's `--cflags`: its include directories and
  defines after the task's, and its other cflags (such as `-pthread`)
  before `cxx.flags`, in dependency order, so that the task's own flags
  can override them. Links get its `--libs`, after the task's libs and
  inside the link group. Like every archive artifact it is transitive,
  except through a private dependency. The jobs may read the include and
  library directories the flags name.
- **Fingerprints.** A compile's fingerprint covers the module's name,
  version and cflags, and the files (by path and content) of the include
  directories its cflags name, except the toolchain's default ones: an
  updated `glibconfig.h` recompiles. A link's covers the module's libs and
  the content hash of the file each `-l` resolves to, in the module's
  `-L` directories or the toolchain's.
- **Meson and CMake.** `rule.meson` and `rule.cmake` tasks that require
  the library find its module through Jolt's pkg-config, with the same
  flags (see [Meson projects](meson.md#pkg-config) and
  [CMake projects](cmake.md#pkg-config)); that pkg-config answers no other
  module of the machine.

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

When a configuration's toolchain is a gcc or clang toolchain that a task
provides, such as an SDK the task unpacks (see
[Configurations and toolchains](configurations.md)), its system libraries
are those of the SDK, not of the machine. Jolt looks for them only in the
toolchain's artifact:

- **Libraries.** Each name of `libs` resolves to `lib<name>.so`, or
  `lib<name>.a`, in the library directories the toolchain's driver reports
  with `--sysroot` (`-print-search-dirs`, run in a sandboxed job) that lie
  in the toolchain artifact, such as the sysroot's `usr/lib`.
- **pkg-config modules.** A module is searched in the `pkgconfig/`
  subdirectory of each of those directories, then in `share/pkgconfig` of
  the prefix of each. An SDK's sysroot names its directories as its
  target sees them (`prefix=/usr`): when the export names a `sysroot`, an
  absolute `-I` or `-L` directory of the module is the sysroot's, as
  pkg-config's `PKG_CONFIG_SYSROOT_DIR` makes it, so
  `-I/usr/include/glib-2.0` is the sysroot's `usr/include/glib-2.0`. The
  answers to `--variable` stay as the module defines them.
- **Nothing of the machine.** The machine's library directories,
  `NIX_LDFLAGS` and `PKG_CONFIG_PATH` aren't searched, so a cross build
  never links a library of the build machine. A library or module the
  toolchain artifact doesn't have fails the job, naming the system library,
  the library or module and the toolchain task; so does a module whose
  `-I` or `-L` directory lies outside the toolchain artifact.
- **Fingerprints.** The sysroot is part of the toolchain artifact, which
  the toolchain's identity covers: a job's fingerprint holds only the
  system library's `libs` or module name, and a change to the SDK runs the
  jobs that use it again. Jolt finds the libraries when it stages a job, on
  the machine that runs it, and a worker needn't have them installed.

An msvc toolchain from a task finds its system libraries as before.

`cxx.libs = ["pthread"]` on a task also links a library by name. Use
`syslib` for libraries installed on the machine whose updates should
relink what uses them.

> TODO(docs): no requirement says whether a link's fingerprint covers the
> files that `cxx.libs` names resolve to; DSL-018 specifies this only for
> system libraries.

Next: [Configurations and toolchains](configurations.md).
