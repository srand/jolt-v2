# CMake projects

Third-party code often comes with a CMake build. You don't have to
rewrite that build as Jolt recipes: the builtin rule `rule.cmake` runs the
project's own CMake build inside a Jolt task, and C/C++ tasks then use
what it installs like any library. This page shows how to build such a
project, how Jolt runs it, how projects find each other, and what a
project may and may not do during its build.

It builds on [C and C++](cxx.md), which explains the terms used here: a
**task** is a named unit of work in a `jolt.build` file, a **rule** is the
build logic a task applies with `use rule.<name>`, a **job** is one
unit of work that Jolt schedules, runs and caches, and a task's **artifacts**
(`headers`, `archive`, `bin`, ...) are what the tasks that require it
read.

The first thing to know is that the rule can run a project in two ways.
Its param `cmake.opaque` chooses:

- **`cmake.opaque = false`**, the default, has CMake generate build files
  for Ninja, reads the graph of build steps they describe, and runs **one
  job per edge** of it. An edge is one build step of Ninja's: one command
  with its input and output files, such as one compile or one link. Each
  edge's job is cached and scheduled on its own. A change rebuilds only
  what it affects, and a [remote build](../remote-builds.md) spreads the
  project over the cluster.
- **`cmake.opaque = true`** configures, builds and installs the project
  in **one opaque job**: Jolt can't see or cache its parts. Use it for a
  project whose build can't be read in as separate jobs (see
  [Limits](#limits)), such as one with custom commands that run programs
  Jolt can't provide, or one that needs the `Unix Makefiles` generator.

Both modes build with the toolchain (the compiler suite) of the
[configuration](configurations.md) the task is built in. An msvc
toolchain is an error. Both run in the [sandbox](../rules/sandbox.md),
the confinement in which a job reads only its declared inputs and has no
network, and both export the same artifacts. All params start with
`cmake.`; see the [reference](../reference/builtin-rules.md#rulecmake).
[Which mode to use](#which-mode-to-use) compares the two.

## Building a project

```jolt
task zlib {
  use rule.cmake
  cmake.srcdir  = "src"
  cmake.options = ["ZLIB_BUILD_EXAMPLES=OFF"]
  cmake.libs    = ["z"]
}

task app {
  use rule.cxx.executable
  requires    = [zlib]
  cxx.sources = ["main.c"]
}
```

The task `zlib` configures, builds and installs the CMake project in
`src/`, a directory beside this `jolt.build`. The install doesn't go to
the machine's `/usr/local`, but into a directory `install/` of the job's
output, which is what the task publishes.

`app` is an ordinary C program that requires `zlib`. It compiles with
`-I` for the installed `include/` and links the installed `libz.a`, as it
would for a `rule.cxx.library` task. Jolt can't know which of the files
the project installs are its libraries, so `cmake.libs` says it.

The params:

- **`cmake.srcdir`** is the directory with the top-level `CMakeLists.txt`,
  in the workspace (default: the recipe's directory) or in a direct
  dependency's artifact, such as a download:
  `cmake.srcdir = protobuf_src.download.dir`. Every file below a workspace
  `srcdir` is an input, so a change to one of them can rebuild the
  project, and a change outside it doesn't.
- **`cmake.libs`** names the libraries the project installs, as `-l` takes
  them. They become the `archive` artifact
  (`install/lib/lib<name>.a`), or with `cmake.shared = true` the `shared`
  artifact. A library listed here that the install doesn't produce fails
  the build, naming the missing file.
- **`cmake.pkgconfig`**, in place of `cmake.libs`, names pkg-config modules
  the project installs; the task's libraries and their link order come
  from them (see [Libraries from pkg-config modules](#libraries-from-pkg-config-modules)).
- **`cmake.programs`** names programs the project installs in `bin`. They
  become a `bin` artifact, so the task can be a
  [tool](../rules/tools-and-hosts.md#tools), a program that a rule's
  jobs run: `${protoc}` in a rule's command runs `install/bin/protoc`. A program installed as a link, as a target with
  `VERSION` installs `protoc` as a link to `protoc-3.21.12.0`, is staged
  with what it names.
- **`cmake.options`** are cache entries, `NAME=VALUE` or
  `NAME:TYPE=VALUE`, passed after the rule's own entries so they can
  override them.
- `cmake.build_type` (default `Release`), `cmake.targets` (default: the
  project's default target) and `cmake.shared` (`BUILD_SHARED_LIBS`)
  complete the settings.

A param can also be set in a **use block**, the braces after the `use`
line, by its name without `cmake.`. Some examples on this page are
written that way; both forms set the rule's params (see
[How values reach rules](../language/data-flow.md)):

```jolt
task zlib {
  use rule.cmake {
    srcdir  = "src"
    options = ["ZLIB_BUILD_EXAMPLES=OFF"]
    libs    = ["z"]
  }
}
```

You don't pass the compiler, the install prefix or the build type to
CMake yourself. Configure passes these cache entries, in order: `CMAKE_BUILD_TYPE`;
`CMAKE_INSTALL_PREFIX=/install`; `CMAKE_INSTALL_LIBDIR=lib`;
`BUILD_SHARED_LIBS`; the toolchain's C and C++ compilers and archiver;
`CMAKE_SYSROOT` if the toolchain has a sysroot; `CMAKE_PREFIX_PATH`; the
generator's program; deterministic archive commands;
`CMAKE_PLATFORM_NO_VERSIONED_SONAME=ON`; in a configuration for macOS,
`CMAKE_USER_MAKE_RULES_OVERRIDE`, a file that Jolt writes; and then your
`cmake.options`.

On macOS CMake turns rpaths off when it can't ask for the system's version,
which a job can't. The file, one line that sets
`CMAKE_SHARED_LIBRARY_RUNTIME_C_FLAG` to `-Wl,-rpath,`, turns them on again, so
that a shared library's install name is `@rpath/lib<name>.dylib` and not a path
in the job's build directory. If your `cmake.options` name a
`CMAKE_USER_MAKE_RULES_OVERRIDE` of your own, set that variable in it too.

A project whose `CMakeLists.txt` isn't at the top of a download names its
directory with the [path operator](../language/types.md#the-path-operator)
`/`, which appends a relative path to a path:
`cmake.srcdir = blake3_src.download.dir / "c"`. Here `blake3_src` is a
task that downloads and unpacks the sources (see
[Downloads](downloads.md)), and `blake3_src.download.dir` reads the
directory it unpacked them into.

### Directories of the install tree

By default the task's `headers` artifact names one include directory,
`install/include`. Some projects install their headers elsewhere, and the
task must then name that directory itself.

For this, `rule.cmake` provides `install`, the job's `install/`
directory, as a [result](../language/data-flow.md): assign the `use` line
to a name (`r = use rule.cmake`), and `r.install` is that directory. With
the path operator, a task reaches any directory of its installed tree,
for example an include directory that isn't `install/include` itself:

```jolt
task eigen {
  r = use rule.cmake
  export headers { incpaths = [r.install / "include/eigen3"] }
}

task app {
  use rule.cxx.executable
  requires    = [eigen]
  cxx.sources = ["main.cpp"]
}
```

`export headers { incpaths = [...] }` adds an include directory to the
task's `headers` artifact, for the tasks that require it. `app` compiles
with `-I` for eigen's staged `install/include/eigen3` (staged: placed
where `app`'s compile job can read it), so `#include <Eigen/Dense>` finds
`install/include/eigen3/Eigen/Dense`. The path is a path into eigen's own
artifact, not one relative to its recipe. Without an assigned result, the
task's later use lines read the directory as `cmake.install`.

## One job per edge (the default)

In this mode Jolt lets CMake configure the project, and then runs the
build steps itself instead of running `ninja`. A build of `zlib` above
runs:

- a **`cmake.configure`** job, which writes `build.ninja`, at fixed paths
  that are the same on every machine;
- a **`cmake.import`** job, which reads `build.ninja` and creates one
  `cmake.edge` job per edge that the targets (or `all`) and the install
  need. It runs no command;
- one **`cmake.edge`** job per edge, such as `adler32.c.o` and `libz.a`,
  each running the edge's command with `/bin/sh -c`. The edge that makes a
  target's versioned links (`cmake -E cmake_symlink_library` or
  `cmake_symlink_executable`, for a target with `VERSION` or `SOVERSION`:
  `libz.so` and `libz.so.1` to `libz.so.1.3.1`) runs in the job that links
  the target, after its command, so that the links and their target are in
  one artifact;
- a **`cmake.install`** job, which installs what the edges built into
  `install/`.

`jolt inspect -v zlib` lists these jobs without running any. Before the
import job has run once, it can't list the edge jobs, and says that they
are created when the import job runs.

Because each edge is a job with a fingerprint of its own (the hash of
everything that influences its result), the second build of a project
does only what a change requires. What reruns after a change:

- A changed source reruns only the edges that compile it and link or
  archive its object, and the install.
- A changed header reruns only the compiles that read it: edges with a
  depfile are fingerprinted by the headers they actually read, like
  `cxx.compile` jobs.
- Configuring again, for example after a new `cmake.options` entry that no
  command uses, reruns the configure job but no edge: unchanged edges keep
  their fingerprints and hit the cache.

The project is always generated for Ninja: setting `cmake.generator` to
anything but `Ninja` is an error that names the task, the param and where
it is set, and asks for `cmake.opaque = true`.

### Limits

Not every edge can become a job. The import job fails, naming the edge and the problem, for:

- an edge that names an absolute path, such as `/opt/tools/data.txt`,
  outside the source and build directories, the dependencies' installed
  trees, the toolchain and its host programs;
- an edge with an output outside the build directory;
- an edge with `dyndep`, which isn't supported yet (C++20 modules use it);
- a `build.ninja` it can't parse.

Phony edges aren't jobs, and CMake's rerun edge isn't imported. A project
that runs into one of these limits can be built with
`cmake.opaque = true` instead.

## One job: cmake.opaque = true

```jolt
task zlib {
  use rule.cmake
  cmake.opaque  = true
  cmake.srcdir  = "src"
  cmake.options = ["ZLIB_BUILD_EXAMPLES=OFF"]
  cmake.libs    = ["z"]
}
```

This is the same task with `cmake.opaque = true`. `zlib` now has one
`cmake` job, whose command has three steps:

1. **Configure**: `cmake` with a fresh build directory in the job's temp
   directory, the generator, and the cache entries above, with compiler
   flags that hold the prefix maps that make builds identical on every
   machine.
2. **Build**: `cmake --build` with as many parallel jobs as CPUs the job
   was given. The job asks for 4; give it more with
   `resources cmake { cpus = 8 }` in the task (see
   [Resources](../rules/resources.md)), which doesn't change its
   fingerprint.
3. **Install**: `cmake --install` into `install/` in the job's output
   directory. `install/` is the job's artifact; the build directory isn't.

There are no incremental builds: every run starts from an empty build
directory, and a change to any file below `srcdir` rebuilds the whole
project. A failing step fails the job, naming the step, with CMake's
output shown.

`cmake.generator` chooses `Ninja` (the default) or `Unix Makefiles`; the
job needs `ninja` or `make` on the machine accordingly.

## Dependencies between CMake projects

A CMake project usually looks for the libraries it needs with
`find_package`. In a Jolt build it must find the ones that other tasks
built, not whatever the machine has. When a `rule.cmake` task requires
another, `CMAKE_PREFIX_PATH` lists the installed trees of its
dependencies, so `find_package` finds them:

```jolt
task png {
  use rule.cmake
  requires     = [zlib]
  cmake.srcdir = "src"
  cmake.libs   = ["png"]
}
```

`requires = [zlib]` is all it takes. If the project calls
`find_package(ZLIB CONFIG REQUIRED)`, it finds the package `zlib`
installed.

The installed tree of a `rule.cmake` task is its `cmake` artifact.
Configure waits for its dependencies' `cmake` artifacts, and nothing else
of theirs. The `cmake` artifact is transitive, like `headers` and
`archive`: a task sees those of its dependencies' dependencies too. If
`png` requires a task that requires `zlib`, `CMAKE_PREFIX_PATH` lists
`zlib`'s installed tree too, unless that task requires `zlib` privately,
with `private` before its `requires` entry (see
[Named artifacts and dependencies](../language/artifacts.md)).

With one job per edge, the configure job sees its dependencies' installed
trees at fixed paths, the same on every machine
(`/jolt/deps/<config>/<task>/cmake/install/`). An `-I` or `-L` into one of
them in an edge, as `find_package` gives, makes that edge read the
dependency's artifact: the edge job waits for the job that installs it,
and its fingerprint covers that job's fingerprint rather than where a
machine staged it, so the edge hits the cache on every machine.

A shared library may itself need the shared library of another package, as
`libpng.so` needs `libz.so`. When a dependency's library is shared, the rule
passes the linker option `-Wl,-rpath-link` with the `lib` directory of each
installed tree, so that the linker finds the second library when the project
links the first. It does so with `CMAKE_EXE_LINKER_FLAGS`,
`CMAKE_SHARED_LINKER_FLAGS` and `CMAKE_MODULE_LINKER_FLAGS`. An entry of
`cmake.options` for one of these replaces the rule's value, so add the option
to it yourself if the project then doesn't link. Nothing of this is written
into the program: where it finds its libraries when it runs is still the
project's own concern (`CMAKE_INSTALL_RPATH`).

### pkg-config

Projects also look for libraries with pkg-config.
`pkg_check_modules(ZLIB REQUIRED zlib)` finds the pkg-config files (`.pc`
files) that the task's `rule.cmake` and `rule.meson` dependencies
installed. It does so through a pkg-config that Jolt provides:

- Every job that runs the project's commands (the opaque job, the
  configure job and the imported jobs) finds Jolt's pkg-config first on
  its `PATH`. The machine's `pkg-config` is never run and needn't be
  installed.
- It searches the dependencies' files, in dependency order, then the
  modules of the
  [system libraries](system-libraries.md#libraries-described-by-pkg-config)
  the task requires, and nothing of the machine.
- Its answers name the dependencies where the job sees them:
  `ZLIB_INCLUDE_DIRS` names the staged dependency's `install/include`
  (`/jolt/deps/<config>/zlib/cmake/install/include` with one job per
  edge).

See [Meson projects](meson.md#pkg-config) for how it relocates `prefix`,
resolves `Requires` and which options it answers.

### Libraries from pkg-config modules

A project such as abseil installs dozens of static libraries whose link
order only its pkg-config modules know. Instead of listing them in
`cmake.libs`, name the modules the task's users need:

```jolt
task abseil {
  use rule.cmake {
    pkgconfig = ["absl_log", "absl_strings"]
  }
}

task protobuf.lib {
  requires = [abseil]
  use rule.cmake {
    pkgconfig = ["protobuf"]
  }
}
```

`abseil` names the two modules that its users need, and `protobuf.lib`,
which requires `abseil`, names its own. Neither lists a library.

After the install step, Jolt's pkg-config resolves the modules together,
as `pkg-config --static --libs absl_log absl_strings` would. It looks in
the task's own `install/lib/pkgconfig` and `install/share/pkgconfig`
first, then in its dependencies' install trees and the modules of its
system libraries, so that `Requires` and `Requires.private` are followed
across tasks. Of the libraries it names, in its order:

- one the task installed is one of the task's libraries;
- one in a dependency's install tree, such as the absl libraries that
  `protobuf.pc` requires, is left to that dependency, whose own artifact
  links it;
- any other, such as `pthread`, is linked by its `-l` name after the
  task's libraries, with the modules' other link flags.

A task that requires `protobuf.lib` and links statically links
`libprotobuf.a`, then abseil's libraries in pkg-config's order, then
`-lpthread`.

A module that isn't installed fails the `cmake.install` job (or the
`cmake` job), naming the module. `cmake.pkgconfig` can't be set together
with `cmake.libs`, nor with `cmake.shared = true`: a task's shared
libraries can't be taken from its modules, and such a task sets
`cmake.libs` instead. Either is an evaluation error (an error reported
while Jolt evaluates the recipes, before any job runs) naming the task
and both params.

Which libraries the modules name is known only once the project is
installed, after the recipes are evaluated. So the job writes the
libraries it resolved to a file, `jolt-pkgconfig.libs`, at the top of its
output, and the `archive` artifact names that file in place of the
archives. A link that reads the artifact expands the file, when it runs,
into the libraries it lists, in their order. This is why
`jolt inspect abseil` shows `jolt-pkgconfig.libs` as the archive
artifact's file, not the libraries.

## Custom commands

A project's `add_custom_command` and `add_custom_target` commands run
programs of their own choosing. In the sandbox, a job can run only the
programs it was given: the toolchain, `cmake`, the generator's program
(`ninja`, or `make`) and `/bin/sh`.

Any other program must be a **host program**: a program installed on the
machine that runs the job, which the workspace defines by name in a
`*.rules` file (`host python3`), so that its executable becomes part of
the fingerprint of the jobs that use it (see
[Host programs](../rules/tools-and-hosts.md#host-programs)). The task
grants it to the project's commands with `use host.<name>` in the rule's
use block, in either mode:

```jolt
task mini {
  use rule.cmake { use host.python3 }
  cmake.srcdir = "src"
  cmake.libs   = ["mini"]
}
```

Here the project's custom commands may run `python3`. Without the grant,
the command doesn't find `python3` and its job fails; in an audit
([`jolt build --audit`](../rules/sandbox.md#audits)) the job
fails with the sandbox's error, which names the program it tried to run.

## Running the project's tests

A project's own tests can run as part of the Jolt build.
`use rule.cmake.test` after `use rule.cmake` runs the tests the project
declares with `add_test`, against that build, which must be in the
default mode, `cmake.opaque = false`
([reference](../reference/builtin-rules.md#rulecmaketest)):

```
task calc {
  cmake.srcdir      = "src"
  cmake.shared      = true
  cmake.libs        = ["calc"]
  cmake.test_labels = "parse"
  use rule.cmake
  use rule.cmake.test
}
```

`jolt build calc` builds the project and runs its tests; here
`cmake.test_labels` selects the tests with a label that matches `parse`,
as ctest's `-L` does.

- Jolt lists the tests with ctest and runs each in its own job. A test's
  job stages (gets to read) only the test's program, the libraries it
  links and the files its command names. So a changed source runs again
  only the tests whose programs it changes, and a repeated build runs
  only the tests that failed: the passed ones are in the cache.
- `cmake.test_data` limits the source files tests may read; a test that
  reads another doesn't find it, and in an audit
  ([`jolt build --audit`](../rules/sandbox.md#audits)) fails with the
  sandbox's error naming the file.
- With `cmake.test_per_test = false`, one job runs ctest instead.
- The merged JUnit report is the task's `report` artifact.

## Generating headers from config.h.in

Sometimes it is simpler to compile a small project's sources directly
with the [C/C++ rules](cxx.md) than to run its CMake build. Such a
project still needs the files its `configure_file` calls generate, most
often a `config.h` from a `config.h.in`. `use rule.cmake.template`
expands those templates without running cmake, as cached jobs that work
in every configuration
([reference](../reference/builtin-rules.md#rulecmaketemplate)):

```
task calc {
  cfg = use rule.cmake.template {
    templates = ["config.h.in"]
    values    = {
      "CALC_VERSION" = "1.2.3",
      "HAVE_UNISTD_H" = "1",
      "HAVE_THREADS" = "ON",
    }
  }
  use rule.cxx.library {
    sources     = ["calc.c"]
    incpaths   += cfg.incpaths
    candidates += cfg.headers
  }
}
```

The first `use` line expands the template and is assigned to the result
`cfg`. The second builds the library, and reads two fields of that
result: `cfg.incpaths`, the directory that holds the expanded files, so
that `#include "config.h"` finds it, and `cfg.headers`, the expanded
headers, which it adds to the files its compiles may read
(`candidates`). The compiles wait for the expanded headers.

`config.h.in` becomes `config.h`, byte for byte as CMake writes it:

- `@CALC_VERSION@` is replaced by `1.2.3`;
- `#cmakedefine HAVE_UNISTD_H` turns into `#define HAVE_UNISTD_H` (or
  `/* #undef HAVE_UNISTD_H */` for a false or missing value);
- `#cmakedefine01 HAVE_THREADS` turns into `#define HAVE_THREADS 1`;
- `${...}` is kept, so shell scripts and CMake scripts can be templates
  too.

A name the template uses as `@NAME@` without a value in `values` fails
the job, naming the template's line.

Two variations:

- `use rule.cxx.library { use cfg }`, in place of the `incpaths` and
  `candidates` lines, passes on everything the template rule provides: the library
  then also compiles the expanded sources, and publishes the expanded
  headers in its `headers` artifact.
- `template_dir = "calc"` places the files below `calc/`, for
  `#include "calc/config.h"`.

## What CMake projects may do

Every job of these rules runs in the sandbox like any job. A build that
works on your machine outside Jolt may therefore fail at first, for one of
these reasons:

- `cmake`, `ctest`, `ninja` and `make` are builtin
  [host programs](../rules/tools-and-hosts.md#host-programs) and must be
  on the machine's `PATH` when a job needs them. Jobs may also run
  `/bin/sh`. Their executables are part of the fingerprint.
- A project that downloads during configure or build (`FetchContent`,
  `ExternalProject`) fails, naming the host it tried to reach. Download
  the sources with [rule.http.get](downloads.md) and build them from
  there, or grant the rule's jobs the network with
  `use rule.cmake { use caps.network }`
  ([capabilities](../rules/writing-rules.md#capabilities)).
- A project that writes into its source directory fails, naming the path.
- A project may find libraries in the toolchain's default library
  directories; only the [system libraries](system-libraries.md) the task
  requires count in its fingerprint.
- Cross-compiling settings such as `CMAKE_SYSTEM_NAME` aren't derived from
  the configuration; pass them in `cmake.options`.

[The sandbox](../rules/sandbox.md) describes what a job can read, write
and reach.

## On Windows

`rule.cmake` works on Windows as it does elsewhere: CMake writes a Ninja
file, and in the default mode each of its edges is a job of its own that
runs in parallel with the others and is cached by itself.

CMake writes the absolute paths of the source and build directories into
the files it generates, and many jobs share those files. So each job sees
the two at the same place: `J:/jolt/src` and `J:/jolt/build`. `J:` is a
drive that Jolt makes for the job. No other program sees it, and a drive
`J:` of your own keeps working. You meet these paths in error messages.

There is no `/bin/sh`. The project's commands run directly, or with
Windows' `cmd.exe`, which jobs may run there. A command written for a
Unix shell fails.

`rule.cmake.test` runs the project's tests on Windows too. A filter such as
`cmake.test_regex` can't hold a double quote, a percent sign or a line break
there: Jolt passes it on through `cmd.exe`, which would change it.

A program in `cmake.programs` is named without its `.exe`: with `programs =
["info"]`, a configuration whose `os` is `windows` expects the project to
install `bin/info.exe`. Shared libraries of such a project
(`cmake.shared = true`) aren't supported for Windows yet: `libs` looks for
`lib<name>.so`, not for a DLL. Build them static.

## Which mode to use

| | `cmake.opaque = false` (default) | `cmake.opaque = true` |
| --- | --- | --- |
| Jobs | Configure, import, one per edge, install | One |
| A one-file change | Recompiles that file, relinks, reinstalls | Rebuilds the whole project |
| Generators | Ninja | Ninja or Unix Makefiles |
| Resources | One command per edge job | `resources cmake { cpus = ... }`, 4 CPUs by default |
| Good for | Most projects, and large projects you work on | Projects whose Ninja graph doesn't import |

Example: `examples/cmake-meson` in the Jolt repository builds a small CMake project and uses it from a C++ program.

Next: [Meson projects](meson.md).
