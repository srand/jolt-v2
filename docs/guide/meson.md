# Meson projects

Third-party code such as libdrm, pixman or GLib comes with a Meson build.
Jolt builds it with the builtin rule `rule.meson`, and C/C++ tasks then use
what it installs like any library. Like [rule.cmake](cmake.md), its param
`meson.opaque` chooses how the project is built:

- **`meson.opaque = false`**, the default, configures the project, reads
  the Ninja graph Meson writes, and runs **one job per edge** of it, each
  cached and scheduled on its own.
- **`meson.opaque = true`** configures, builds and installs the project in
  **one opaque job**, whose parts Jolt can't see or cache.

Both modes build with the configuration's toolchain, run in the sandbox
and export the same artifacts. msvc toolchains, and configurations that
cross-compile (whose `os` or `arch` differs from their execution
platform's), are an evaluation error. All params start with `meson.`; see
the [reference](../reference/builtin-rules.md#rulemeson).

## Building a project

```jolt
task pix {
  use rule.meson {
    srcdir   = "src"
    libs     = ["pix"]
    programs = ["pixtool"]
    hosts    = ["rm"]  # see "What Meson projects may do"
  }
}

task app {
  use rule.cxx.executable
  requires    = [pix]
  cxx.sources = ["main.cpp"]
}
```

`pix` builds and installs the project in `src/`. `app` compiles against the
installed `include/` and links the installed `libpix.a`, as it would a
`rule.cxx.library` task.

- **`srcdir`** is the directory with the top-level `meson.build`, in the
  workspace (default: the recipe's directory) or in a direct dependency's
  artifact, such as a [download](downloads.md). Every file below a
  workspace `srcdir` is an input. A `srcdir` without a `meson.build` is an
  error.
- **`libs`** names the libraries the project installs, as `-l` takes them:
  the `archive` artifact (`install/lib/lib<name>.a`), or with
  `shared = true` the `shared` artifact, `lib<name>.so` copied beside the
  executables that link it. A library listed here that the install doesn't
  produce fails the build, naming the missing file.
- **`programs`** names programs the project installs in `bin`. They become
  a `bin` artifact, so the task can be a
  [tool](../rules/tools-and-hosts.md#tools).
- **`options`** are Meson options, `NAME=VALUE`, passed as `-D<entry>`.
- **`hosts`** names host programs that the project's custom targets and
  generators may run, such as `python3`.
- `buildtype` (default `release`), `targets` (default: the project's
  default targets) and `shared` (`default_library=shared` or `static`)
  complete the settings.

Configure passes, in order: `buildtype`; `prefix=/install`; `libdir=lib`;
`default_library`; `wrap_mode=nodownload`; a native file with the
toolchain's C and C++ compilers and archiver, and its sysroot if it has
one; `cmake_prefix_path`; with `meson.opaque = true`, `c_args` and
`cpp_args` with the prefix maps that make builds identical on every
machine; and then your `options`. An entry of `options` for one of these
settings, such as `buildtype=debug`, replaces the rule's value instead of
adding to it, since Meson rejects an option given twice.

## One job per edge (the default)

A build of `pix` runs a **`meson.configure`** job, which writes
`build.ninja` at fixed paths that are the same on every machine; a
**`meson.import`** job, which reads it and creates one `meson.edge` job
per edge that the targets and the install need; one **`meson.edge`** job
per edge, such as `libpix.a.p/a.c.o` and `libpix.a`; and a
**`meson.install`** job, which runs `meson install` on what they built.
Edges that run `meson --internal`, as for a shared library's symbols, run
the `meson` of the machine that runs the job.

A changed source reruns only the edges that compile and link it; a changed
header only the compiles that read it. The import job fails, naming the
edge, for an edge that names an absolute path outside the source and build
directories, the dependencies' installed trees, the toolchain, `meson`
and the host programs; for an edge with `dyndep`; and for a `build.ninja`
it can't parse. Meson's regenerate edge isn't imported.

## One job: meson.opaque = true

The `meson` job runs `meson setup`, `meson compile` with as many parallel
jobs as CPUs it was given (4 unless `resources meson { cpus = ... }` says
otherwise), and `meson install` into `install/`. Every run starts from an
empty build directory. A failing step fails the job, naming the step.

## Dependencies

`cmake_prefix_path` lists the installed trees of the task's `rule.cmake`
and `rule.meson` dependencies, so that `dependency('ZLIB', method :
'cmake')` finds the CMake packages they installed. Meson's `cmake` method
runs `cmake`, which the task then lists in `hosts`:

```jolt
task pix {
  requires = [zlib]
  use rule.meson {
    srcdir = "src"
    libs   = ["pix"]
    hosts  = ["cmake", "rm"]
  }
}
```

The configure job sees those trees at fixed paths, and an edge that
compiles with their headers or links their libraries reads them from the
dependency's artifact, so it hits the cache on every machine.

Subprojects whose sources are in `srcdir/subprojects` are built; one that
Meson would have to download fails configure with Meson's message (Jolt
passes `wrap_mode=nodownload`). Download its sources with
[rule.http.get](downloads.md) instead.

## What Meson projects may do

- `meson` and `ninja` are builtin
  [host programs](../rules/tools-and-hosts.md#host-programs). A `meson`
  that is a Python script runs with the interpreter its `#!` line names,
  which jobs may read and run with its library directories; its
  executable is part of the fingerprint like the host programs'. Jobs may
  also run `/bin/sh`.
- A project that writes into its source directory, or reaches the network,
  fails, naming the path or the host.
- Meson's rule for static libraries runs `rm -f` before `ar`, and `rm` is
  none of the programs above: a project that builds static libraries needs
  a host program `rm` defined in the workspace (`host rm`) and listed in
  `meson.hosts`.

Next: [Downloads](downloads.md).
