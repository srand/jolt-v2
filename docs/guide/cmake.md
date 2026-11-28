# CMake projects

Third-party code often comes with a CMake build. Jolt builds it with one
of two builtin rules, and C/C++ tasks then use what it installs like any
library:

- **`rule.cmake`** configures, builds and installs the project in **one
  job**. Simple and robust: use it for most third-party projects.
- **`rule.cmake.native`** configures the project with Ninja, reads the
  Ninja graph, and runs **one job per edge** of it, each cached on its own.
  Use it for large projects you change or rebuild often, where recompiling
  only what changed pays off.

Both build with the configuration's toolchain (not msvc, which is an
error for both), run in the sandbox, and export the same artifacts. All
their params start with `cmake.`; see the
[reference](../reference/builtin-rules.md#rulecmake).

## rule.cmake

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

`zlib` configures, builds and installs the project in `src/`. `app`
compiles with `-I` for the installed `include/` and links the installed
`libz.a`, as it would a `rule.cxx.library` task.

- **`cmake.srcdir`** is the directory with the top-level `CMakeLists.txt`,
  in the workspace (default: the recipe's directory) or in a direct
  dependency's artifact, such as a download:
  `cmake.srcdir = protobuf_src.download.dir`. The job's inputs are every
  file below a workspace `srcdir`, so a change to any of them reruns the
  job, and a change outside it doesn't.
- **`cmake.libs`** names the libraries the project installs, as `-l` takes
  them. They become the `archive` artifact
  (`install/lib/lib<name>.a`), or with `cmake.shared = true` the `shared`
  artifact. A library listed here that the install doesn't produce fails
  the job, naming the missing file.
- **`cmake.programs`** names programs the project installs in `bin`. They
  become a `bin` artifact, so the task can be a
  [tool](../rules/tools-and-hosts.md#tools): `${protoc}` runs
  `install/bin/protoc`.
- **`cmake.options`** are cache entries, `NAME=VALUE` or
  `NAME:TYPE=VALUE`, passed after the rule's own entries so they can
  override them.
- `cmake.build_type` (default `Release`), `cmake.generator` (`Ninja` or
  `Unix Makefiles`, default `Ninja`), `cmake.targets` (default: the
  project's default target) and `cmake.shared` (`BUILD_SHARED_LIBS`)
  complete the settings.

### What the job does

1. **Configure**: `cmake` with a fresh build directory in the job's temp
   directory and these cache entries, in order: `CMAKE_BUILD_TYPE`;
   `CMAKE_INSTALL_PREFIX=/install`; `CMAKE_INSTALL_LIBDIR=lib`;
   `BUILD_SHARED_LIBS`; the toolchain's C and C++ compilers and archiver;
   `CMAKE_SYSROOT` if the toolchain has a sysroot; `CMAKE_PREFIX_PATH`;
   the generator's program; compiler flags with the prefix maps that make
   builds identical on every machine; deterministic archive commands;
   `CMAKE_PLATFORM_NO_VERSIONED_SONAME=ON`; and then your `cmake.options`.
2. **Build**: `cmake --build` with as many parallel jobs as CPUs the job
   was given. The job asks for 4; give it more with
   `resources cmake { cpus = 8 }`, which doesn't change its fingerprint.
3. **Install**: `cmake --install` into `install/` in the job's output
   directory. `install/` is the job's artifact; the build directory isn't.

There are no incremental builds: every run starts from an empty build
directory. A failing step fails the job, naming the step, with CMake's
output shown.

### Dependencies between CMake projects

When a `rule.cmake` task requires another, `CMAKE_PREFIX_PATH` lists the
installed trees of its dependencies, so `find_package` finds them:

```jolt
task png {
  use rule.cmake
  requires     = [zlib]
  cmake.srcdir = "src"
  cmake.libs   = ["png"]
}
```

If the project calls `find_package(ZLIB CONFIG REQUIRED)`, it finds the
package `zlib` installed. The cmake job waits for its dependencies'
`cmake` artifacts, and nothing else of theirs.

### What CMake projects may do

The job runs in the sandbox like any job:

- `cmake` and the generator's program (`ninja` or `make`) are builtin
  [host programs](../rules/tools-and-hosts.md#host-programs) and must be
  on the machine's `PATH`. The job may also run `/bin/sh`. Their
  executables are part of the fingerprint.
- A project that downloads during configure or build (`FetchContent`,
  `ExternalProject`) fails, naming the host it tried to reach. Download
  the sources with [rule.http.get](downloads.md) and build them from
  there.
- A project that writes into its source directory fails, naming the path.
- A project may find libraries in the toolchain's default library
  directories; only the [system libraries](system-libraries.md) the task
  requires count in its fingerprint.
- Cross-compiling settings such as `CMAKE_SYSTEM_NAME` aren't derived from
  the configuration; pass them in `cmake.options`.

## rule.cmake.native

```jolt
task mini {
  use rule.cmake.native
  cmake.srcdir = "src"
  cmake.libs   = ["mini"]
}
```

`rule.cmake.native` takes the params of `rule.cmake` with the same
meaning, except `cmake.generator` (it always uses Ninja), plus
`cmake.hosts`. A build of `mini` runs:

- a **configure** job, which writes `build.ninja`, at fixed paths that are
  the same on every machine;
- an **import** job, which reads `build.ninja` and creates one
  `cmake.edge` job per edge that the targets (or `all`) and the install
  need. It runs no command;
- one **`cmake.edge`** job per edge, such as `a.c.o`, `b.c.o` and
  `libmini.a`, each running the edge's command with `/bin/sh -c`;
- an **install** job, which installs what the edges built into `install/`.

The artifacts are those of `rule.cmake`. The difference is in what
reruns:

- A changed `a.c` reruns only the edges of `a.c.o` and `libmini.a`, and
  the install.
- A changed header reruns only the compiles that read it: edges with a
  depfile are fingerprinted by the headers they actually read, like
  `cxx.compile` jobs.
- Configuring again, for example after a new `cmake.options` entry that no
  command uses, reruns the configure job but no edge: unchanged edges keep
  their fingerprints and hit the cache.

### Custom commands

Edges run in the sandbox with the toolchain, `cmake`, `ninja` and
`/bin/sh`. A custom command that runs another program needs it listed in
`cmake.hosts`, by the name of a host program defined in the workspace:

```jolt
task mini {
  use rule.cmake.native
  cmake.srcdir = "src"
  cmake.libs   = ["mini"]
  cmake.hosts  = ["python3"]
}
```

Without it, the edge fails with the sandbox's error naming the path it
tried to run.

### Limits

The import job fails, naming the edge and the problem, for an edge that
names an absolute path outside the source and build directories, the
toolchain and its host programs (such as `/opt/tools/data.txt`); an edge
with an output outside the build directory; an edge with `dyndep`, which
isn't supported yet (C++20 modules use it); and a `build.ninja` it can't
parse. Phony edges aren't jobs, and CMake's rerun edge isn't imported.

## Which one to use

| | `rule.cmake` | `rule.cmake.native` |
| --- | --- | --- |
| Jobs | One | Configure, import, one per edge, install |
| A one-file change | Rebuilds the whole project | Recompiles that file, relinks, reinstalls |
| Generators | Ninja or Unix Makefiles | Ninja |
| Custom commands | Anything the sandbox allows | Only the toolchain, `cmake`, `ninja`, `/bin/sh` and `cmake.hosts` |
| Good for | Third-party code that rarely changes | Large projects you work on |

Next: [Downloads](downloads.md).
