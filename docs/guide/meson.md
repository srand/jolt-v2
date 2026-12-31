# Meson projects

Third-party code such as libdrm, pixman or GLib comes with a Meson build.
You don't have to rewrite that build as Jolt recipes: the builtin rule
`rule.meson` runs the project's own Meson build inside a Jolt task, and
C/C++ tasks then use what it installs like any library. This page shows
how to build such a project, how Jolt runs it, how it finds its
dependencies, and what it may do during its build.

It builds on [C and C++](cxx.md), which explains the terms used here: a
**task** is a named unit of work in a `jolt.build` file, a **rule** is the
build logic a task applies with `use rule.<name>`, a **job** is one unit
of work that Jolt schedules, runs and caches, and a task's **artifacts**
(`headers`, `archive`, `bin`, ...) are what the tasks that require it
read. The rule works like [rule.cmake](cmake.md), and this page refers to
[CMake projects](cmake.md) where the two are the same.

Like rule.cmake, the rule can run a project in two ways. Its param
`meson.opaque` chooses:

- **`meson.opaque = false`**, the default, configures the project, reads
  the Ninja graph Meson writes, and runs **one job per edge** of it. An
  edge is one build step of Ninja's: one command with its input and
  output files, such as one compile or one link. Each edge's job is
  cached and scheduled on its own, so a change rebuilds only what it
  affects.
- **`meson.opaque = true`** configures, builds and installs the project in
  **one opaque job**, whose parts Jolt can't see or cache. Use it for a
  project whose Ninja graph Jolt can't read in as separate jobs (see
  [One job per edge](#one-job-per-edge-the-default)).

Both modes build with the toolchain (the compiler suite) of the
[configuration](configurations.md) the task is built in, run in the
[sandbox](../rules/sandbox.md), the confinement in which a job reads only
its declared inputs and has no network, and export the same artifacts.
Two kinds of configurations are an evaluation error, an error reported
while Jolt evaluates the recipes, before any job runs: those with an
msvc toolchain, and those that cross-compile (whose `os` or `arch`
differs from their execution platform's, the OS and architecture their
jobs run on). All params start with `meson.`; see the
[reference](../reference/builtin-rules.md#rulemeson).

## Building a project

```jolt
task pix {
  use rule.meson {
    use host.rm  # see "What Meson projects may do"
    srcdir   = "src"
    libs     = ["pix"]
    programs = ["pixtool"]
  }
}

task app {
  use rule.cxx.executable
  requires    = [pix]
  cxx.sources = ["main.cpp"]
}
```

The task `pix` configures, builds and installs the Meson project in
`src/`, a directory beside this `jolt.build`. The install goes into a
directory `install/` of the job's output, which is what the task
publishes. `app` is an ordinary C++ program that requires `pix`: it
compiles against the installed `include/` and links the installed
`libpix.a`, as it would for a `rule.cxx.library` task.

The braces after `use rule.meson` are a **use block**. It sets the rule's
params by their short names: `srcdir` there is the param that a task body
sets as `meson.srcdir` (see
[How values reach rules](../language/data-flow.md)). The `use host.rm`
line grants the project's commands a program of the machine, `rm`;
[What Meson projects may do](#what-meson-projects-may-do) says why a
project with a static library needs it.

The params:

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
- **`pkgconfig`**, in place of `libs`, names pkg-config modules the project
  installs; the task's libraries and their link order come from them, as
  for [CMake projects](cmake.md#libraries-from-pkg-config-modules):
  `use rule.meson { pkgconfig = ["glib-2.0"] }`. Setting it together with
  `libs`, or with `shared = true`, is an evaluation error naming the task
  and both params (`meson.pkgconfig` and `meson.shared`): shared libraries
  aren't taken from modules. `jolt inspect` shows the file
  `jolt-pkgconfig.libs` as the `archive` artifact's file, which a link
  expands into the libraries it lists when it runs.
- **`programs`** names programs the project installs in `bin`. They become
  a `bin` artifact, so the task can be a
  [tool](../rules/tools-and-hosts.md#tools).
- **`options`** are Meson options, `NAME=VALUE`, passed as `-D<entry>`.
- **`use host.<name>`** grants a
  [host program](../rules/tools-and-hosts.md#host-programs), a program
  installed on the machine that the workspace defines by name, that the
  project's custom targets and generators may run, such as `python3`.
- `buildtype` (default `release`), `targets` (default: the project's
  default targets) and `shared` (`default_library=shared` or `static`)
  complete the settings.

You don't pass the compiler, the prefix or the build type to Meson
yourself. Configure passes, in order: `buildtype`; `prefix=/install`; `libdir=lib`;
`default_library`; `wrap_mode=nodownload`; a native file with the
toolchain's C and C++ compilers and archiver, and its sysroot if it has
one; `cmake_prefix_path`; with `meson.opaque = true`, `c_args` and
`cpp_args` with the prefix maps that make builds identical on every
machine; and then your `options`. An entry of `options` for one of these
settings, such as `buildtype=debug`, replaces the rule's value instead of
adding to it, since Meson rejects an option given twice.

### Directories of the install tree

By default the task's `headers` artifact names one include directory,
`install/include`. For a project that installs its headers elsewhere,
the task names that directory itself.

For this, `rule.meson` provides `install`, the job's `install/`
directory, as a [result](../language/data-flow.md): assign the `use` line
to a name (`r = use rule.meson`), and `r.install` is that directory. With
the [path operator](../language/types.md#the-path-operator) `/`, which
appends a relative path to a path, a task reaches any directory of its
installed tree:

```jolt
task eigen {
  r = use rule.meson
  export headers { incpaths = [r.install / "include/eigen3"] }
}
```

`export headers { incpaths = [...] }` adds an include directory to the
task's `headers` artifact. A task that requires `eigen` compiles with
`-I` for eigen's staged `install/include/eigen3` (staged: placed where
that task's compile job can read it), so `#include <Eigen/Dense>` finds
`install/include/eigen3/Eigen/Dense`. Without an assigned result, the
task's later use lines read the directory as `meson.install`.

## One job per edge (the default)

In this mode Jolt lets Meson configure the project, and then runs the
build steps itself instead of running `ninja`. A build of `pix` runs:

- a **`meson.configure`** job, which writes `build.ninja` at fixed paths
  that are the same on every machine;
- a **`meson.import`** job, which reads it and creates one `meson.edge`
  job per edge that the targets and the install need;
- one **`meson.edge`** job per edge, such as `libpix.a.p/a.c.o` and
  `libpix.a`;
- a **`meson.install`** job, which runs `meson install` on what they
  built.

Two details of the edge jobs:

- Edges that run `meson --internal`, as for a shared library's symbols,
  run the `meson` of the machine that runs the job.
- A shared library with a `version` or `soversion` has versioned names
  (`libfoo.so` and `libfoo.so.1` to `libfoo.so.1.2.3`). `meson setup`
  writes them as links in the build directory before the library exists.
  They aren't part of the configure job's artifact, which only records
  them: the job that links the library makes them after its command, so
  that the links and the library are in one artifact.

A changed source reruns only the edges that compile and link it; a changed
header only the compiles that read it.

Not every edge can become a job. The import job fails, naming the edge,
for:

- an edge that names an absolute path outside the source and build
  directories, the dependencies' installed trees, the toolchain, `meson`
  and the host programs;
- an edge with `dyndep`;
- a `build.ninja` it can't parse.

Meson's regenerate edge isn't imported.

## One job: meson.opaque = true

With `meson.opaque = true` in the task (or `opaque = true` in the use
block), the task has one `meson` job. It runs three steps:

1. `meson setup`;
2. `meson compile`, with as many parallel jobs as CPUs the job was given:
   4, unless a `resources meson { cpus = ... }` block in the task says
   otherwise (see [Resources](../rules/resources.md));
3. `meson install` into `install/`.

Every run starts from an empty build directory, so there are no
incremental builds: a change to the project builds all of it again. A
failing step fails the job, naming the step.

## Dependencies

A Meson project looks for the libraries it needs with `dependency()`. In
a Jolt build it must find the ones that other tasks built, which the task
names in `requires`, not whatever the machine has. Meson finds a
dependency as a CMake package or through [pkg-config](#pkg-config).

For CMake packages, `cmake_prefix_path` lists the installed trees of the
task's `rule.cmake` and `rule.meson` dependencies, so that
`dependency('ZLIB', method : 'cmake')` finds the CMake packages they
installed. Meson's `cmake` method runs `cmake`, which the task then grants
with `use host.cmake`:

```jolt
task pix {
  requires = [zlib]
  use rule.meson {
    use host.cmake
    use host.rm
    srcdir = "src"
    libs   = ["pix"]
  }
}
```

The configure job sees those trees at fixed paths, and an edge that
compiles with their headers or links their libraries reads them from the
dependency's artifact, so it hits the cache on every machine.

When a dependency's library is shared, the rule sets `c_link_args` and
`cpp_link_args` to the linker option `-Wl,-rpath-link` with the `lib` directory
of each installed tree. The linker then finds the shared libraries that the
dependency's own library needs. An entry of `meson.options` for one of these
replaces the rule's value.

### pkg-config

`dependency('zlib')` finds the pkg-config files (`.pc` files) that the
task's `rule.cmake` and `rule.meson` dependencies installed, in
`install/lib/pkgconfig` and `install/share/pkgconfig`. It does so through
a pkg-config that Jolt provides: every job that runs the project's
commands (the opaque job, the configure job and the imported jobs) finds
it first on its `PATH`, so the machine's `pkg-config` or `pkgconf` is
never run and needn't be installed.

```jolt
task pix {
  requires = [zlib]
  use rule.meson {
    use host.rm
    srcdir = "src"
    libs   = ["pix"]
  }
}
```

```meson
zdep = dependency('zlib', version : '>= 1.2')
```

Here `zlib` is a task that installs a `zlib.pc`, and the project's
`meson.build` finds it because `pix` requires `zlib`. Jolt's pkg-config
differs from the machine's in what it searches and where it says the
files are:

- **Relocated.** In a dependency's `.pc` file, `prefix` is where the job
  sees that dependency's `install/`, whatever the file says, as
  `pkg-config --define-prefix` gives it; `includedir`, `libdir` and other
  variables that start with the prefix follow. So `--cflags` names the
  staged dependency's `include/`, at the fixed path
  `/jolt/deps/<config>/<task>/<artifact>/install/include` with one job per
  edge, and an edge that compiles with it reads the dependency's artifact.
  This also holds for a path that the file writes out, as
  `includedir=/install/include` in a file that defines no `prefix`.
- **Only the dependencies.** It searches the dependencies' `.pc` files in
  dependency order, then the modules of the
  [system libraries](system-libraries.md#libraries-described-by-pkg-config)
  the task requires, and nothing else: not the machine's `.pc` files, and
  not `PKG_CONFIG_PATH`. A module it doesn't find gives pkg-config's
  message "Package png was not found in the pkg-config search path", and
  Meson's own fallback or error applies.
- **Requires.** `Requires`, and with `--static` `Requires.private`, are
  resolved through the same search path, transitively. `--cflags` gives the
  flags of `Requires.private` modules without `--static` too, as pkg-config
  does: the headers of `vorbis` include those of `ogg`.
- **Options.** It answers `--exists`, `--modversion`, `--cflags`,
  `--cflags-only-I`, `--cflags-only-other`, `--libs`, `--libs-only-l`,
  `--libs-only-L`, `--libs-only-other`, `--static`, `--variable=<name>`,
  `--print-errors`, `--short-errors`, `--atleast-pkgconfig-version`,
  `--atleast-version`, `--exact-version` and `--max-version`, with modules
  given as names or with a version constraint such as `"zlib >= 1.2"`. Any
  other option fails with a message naming it.

> TODO(docs): it also answers `--version`, which Meson and CMake run to
> detect pkg-config and which PKGCONFIG-001 doesn't list yet.

Meson subprojects work as long as their sources are there. Subprojects
whose sources are in `srcdir/subprojects` are built; one that Meson would
have to download fails configure with Meson's message, since Jolt passes
`wrap_mode=nodownload` and jobs have no network. Download its sources
with [rule.http.get](downloads.md) instead.

## Running the project's tests

A project's own tests can run as part of the Jolt build.
`use rule.meson.test` after `use rule.meson` runs the tests the project
declares with `test()`, against that build, which must be in the default
mode, `meson.opaque = false`
([reference](../reference/builtin-rules.md#rulemesontest)):

```
task calc {
  meson.srcdir      = "src"
  meson.test_suites = ["parse"]
  use rule.meson
  use rule.meson.test
}
```

`jolt build calc` builds the project and runs its tests; here
`meson.test_suites` selects the suite `parse`, as `meson test --suite`
does. Each test runs in a job of its own, which reads only what the test
needs, as for [CMake projects](cmake.md#running-the-projects-tests): a
changed source runs again only the tests whose programs it changes. The
merged JUnit report is the task's `report` artifact.

Benchmarks never run. With `meson.test_per_test = false`, one job runs
`meson test` instead.

## Generating config.h without Meson

Sometimes it is simpler to compile a small project's sources directly
with the [C/C++ rules](cxx.md) than to run its Meson build. Such a
project still needs the header that its `configure_file` call writes
from a `config.h.in` with `#mesondefine` lines. `use rule.cxx.config`
fills that template from values the recipe names, without running Meson,
as a cached job that works in every configuration: see
[Filling the project's own config.h.in](cxx.md#filling-the-projects-own-confighin).

## What Meson projects may do

Every job of these rules runs in the sandbox, so a job can run only the
programs it was given and read only what it declares. A build that works
on your machine outside Jolt may therefore fail at first, for one of
these reasons:

- `meson` and `ninja` are builtin
  [host programs](../rules/tools-and-hosts.md#host-programs): they must
  be installed on the machine that runs the jobs. A `meson`
  that is a Python script runs with the interpreter its `#!` line names,
  which jobs may read and run with its library directories; its
  executable is part of the fingerprint like the host programs'. Jobs may
  also run `/bin/sh`.
- A project that writes into its source directory, or reaches the network,
  fails, naming the path or the host.
- Meson's rule for static libraries runs `rm -f` before `ar`, and `rm` is
  none of the programs above. A project that builds static libraries
  therefore needs two things: a host program `rm` defined in the
  workspace, with a line `host rm` in a `*.rules` file of its rules
  directory, and a grant, `use host.rm` in the task's use block. This is
  why the examples on this page have that line.

## On Windows

`rule.meson` works on Windows as it does elsewhere: Meson writes a Ninja
file, and in the default mode each of its edges is a job of its own that
runs in parallel with the others and is cached by itself.

Meson writes the absolute paths of the source and build directories into
the files it generates, and many jobs share those files. So each job sees
the two at the same place: `J:/jolt/src` and `J:/jolt/build`. `J:` is a
drive that Jolt makes for the job. No other program sees it, and a drive
`J:` of your own keeps working. You meet these paths in error messages.

There is no `/bin/sh`. The project's commands run directly, or with
Windows' `cmd.exe`, which jobs may run there. The `rm` above
isn't needed. A command written for a
Unix shell fails.

A program in `meson.programs` is named without its `.exe`: with `programs =
["info"]`, a configuration whose `os` is `windows` expects the project to
install `bin/info.exe`. Shared libraries of such a project
(`meson.shared = true`) aren't supported for Windows yet: `libs` looks for
`lib<name>.so`, not for a DLL. Build them static.

Example: `examples/cmake-meson` in the Jolt repository builds a small Meson project and uses it from a C++ program.

Next: [Autotools projects](autotools.md).
