# Zig programs

Jolt builds Zig programs with the builtin rule `rule.zig.executable`,
libraries with `rule.zig.library`, and runs Zig tests with
`rule.zig.test`. They run `zig build-exe`, `zig build-lib` and `zig test`
with the zig toolchain that the configuration names. Read this page when
your workspace holds Zig sources that you want built and tested as part
of the Jolt build, alone or together with C and C++ code.

What to expect:

- The zig commands run as jobs, in the job's sandbox. They cross-compile
  for the configuration's target, and are cached and distributed to
  workers like any other job.
- Jolt never runs `zig build`: `build.zig` and `build.zig.zon` aren't
  read, and no package is fetched. You describe the build in a recipe
  instead.

The page uses these terms, which the tutorial introduces:

- A **task** is a named unit of work in a `jolt.build` file (a recipe). It
  applies a **rule**, reusable build logic such as `rule.zig.executable`,
  with a `use` line. See
  [Tasks, parameters and dependencies](../language/tasks.md) and
  [How values reach rules](../language/data-flow.md).
- A rule gives the task **jobs**: the units that Jolt schedules, runs and
  caches. Each job runs in a **sandbox**, where it can read only its
  declared inputs, its dependencies' results and its toolchain, and has
  no network ([The sandbox](../rules/sandbox.md)).
- A job's **fingerprint** is a hash of everything that influences its
  result. A job whose fingerprint is already in the cache isn't run: its
  cached result, its **artifact**, is used instead
  ([Caching and fingerprints](../caching.md)).
- A **configuration** is a named set of attributes in `jolt.workspace`
  that says what to build for: the OS, the architecture and the
  **toolchains**, the compilers its jobs run. Its **execution platform**
  is the OS and architecture its jobs run on, the same as the target
  unless the configuration says otherwise
  ([Configurations and toolchains](configurations.md)).
- An **evaluation error** is an error Jolt finds when it evaluates the
  recipes, before any job runs.

## A zig toolchain in the configuration

Zig rules need a zig toolchain, so the configuration must name one in its
`toolchain` list. You can name the builtin toolchain `zig`, or define one
that requires a version, builds for a Zig target triple of your choice,
or both. A definition goes in a `*.rules` file of the workspace's rules
directory, the directory that `jolt.workspace` names with `rules`:

```jolt
# rules/toolchains.rules
toolchain zig014 : zig { version = "0.14" }
toolchain zig_mcu : zig014 { target = "thumb-freestanding-eabi" }
```

```jolt
# jolt.workspace
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "zig014"]
}
```

`zig014` is the builtin `zig` with one more demand: its version must be
0.14. `zig_mcu` is based on `zig014`, so it has that version too, and
builds for a microcontroller target. The configuration `linux-amd64`
names `zig014` after the C/C++ toolchain `gcc`.

Jolt finds the toolchain on the machine:

- It is the `zig` on `PATH`, with its links followed. In a workspace with
  a [Nix shell](configurations.md), it is the `zig` on the shell's `PATH`.
- `zig version` gives its version: `0.14.0`, or
  `0.15.0-dev.233+7c85dc460` for a development build. The definition's
  version matches it as a prefix that ends before a dot, so `"0.14"`
  matches `0.14.0`.
- `zig env` gives its library directory.

When the definition has a version and the machine's zig has another, the
build fails before it starts, with an error naming the toolchain, its
version and the version found.

zig isn't a C/C++ toolchain to Jolt. A zig definition sets only `version`
and `target`, and `zig cc` never compiles C/C++ tasks: those use the
configuration's gcc, clang or msvc.

The toolchain has an **identity**, which the fingerprint of every Zig job
covers, so that a job runs again when the toolchain changes. The identity
is the toolchain's version and the content of the `zig` executable and of
every file below its library directory. Jolt hashes those files once, and
again only when one of them changes. For a zig from the Nix store, the
identity is the names of its store paths instead.

In the sandbox, a Zig job may read the executable and the library
directory.

### In a configuration with an image root

A configuration can run its jobs inside a container image: with
`root = task <image>`, the image's file system is what its jobs see
([Running jobs inside an image](containers.md#running-jobs-inside-an-image)).
The toolchain is then the `zig` on the image's `PATH`, as the
configuration's other toolchains are:

- `zig version`, run inside the image, gives its version, which a
  definition's version must match.
- Its identity is the image's digest and the path of zig inside it, not
  its files.
- The Zig jobs run that zig inside the image. On a build cluster, such a
  job goes to any worker of its execution platform, which runs the zig of
  the image.
- An image without zig on its `PATH` fails the job, with an error naming
  zig, the image and the configuration.

## The target

Zig cross-compiles: every zig can build for every target. Jolt therefore
has to tell zig which target to build for.

Without `target` in the toolchain's definition, the target follows the
configuration's `os` and `arch`. The two halves of this table are
independent: the left maps `arch`, the right maps `os`.

| `arch` | Zig arch | `os` | Zig os |
| --- | --- | --- | --- |
| `amd64` | `x86_64` | `linux` | `linux` |
| `arm64` | `aarch64` | `macos` | `macos` |
| `riscv32`, `riscv64` | the same | `windows` | `windows` |
| | | `none` | `freestanding` |

So `linux-amd64` builds for `x86_64-linux`, and zig uses its default abi
for it.

Three cases need more:

- **Linking C libraries.** With `zig.cc = true` in a configuration that
  names a C/C++ toolchain, the abi is that of the C/C++ toolchain's target
  (`gnu`, `musl`, `msvc` ...), as in `x86_64-linux-gnu`. The program then
  links with libraries that toolchain built.
- **A C/C++ toolchain from a task.** If a task provides that C/C++
  toolchain (`toolchain sdk : gcc { task = sdk }`,
  [A toolchain from a task](configurations.md#a-toolchain-from-a-task)),
  its target isn't known when the Zig task is evaluated, because the
  toolchain isn't built yet. `zig.cc = true` there is an evaluation error
  unless the zig definition sets `target`.
- **Embedded architectures.** The arches `armv6m`, `armv7m`, `armv7em`,
  `armv8m.main` and `xtensa` have no default. A configuration of one of
  them needs a zig toolchain with `target`, or its Zig tasks are an
  evaluation error.

Because zig cross-compiles itself, a job runs on the configuration's
execution platform with that platform's zig, and needs no C/C++
toolchain.

## rule.zig.executable and rule.zig.library

```jolt
task hello {
  use rule.zig.executable { name = "hello" }
}

task zcrc {
  use rule.zig.library { root = "crc.zig" }
  export headers {
    files    = ["zcrc.h"]
    incpaths = ["."]
  }
}
```

The task `hello` builds a program named `hello` from `main.zig`, the
default root source file, in the recipe's directory. The task `zcrc`
builds a static library from `crc.zig`. Its `export headers` block adds a
hand-written C header, `zcrc.h`, to the task's `headers` artifact, so
that C and C++ tasks that require `zcrc` can include it and call the
library ([Named artifacts and dependencies](../language/artifacts.md)).

The params, set in the rule's use block as above, or in the task body as
`zig.<param>` (`zig.optimize = ReleaseSafe`):

| Param | Type | Default | Meaning |
| --- | --- | --- | --- |
| `root` | path | `"main.zig"` | The root source file: a workspace file, a file of a direct dependency's artifact, or one a job of the task produces. |
| `name` | string | root's stem | The program's or library's name. |
| `optimize` | `Debug`, `ReleaseSafe`, `ReleaseFast` or `ReleaseSmall`, written without quotes | `Debug` | zig's `-O`. |
| `args` | list&lt;string&gt; | `[]` | Further arguments of zig, after Jolt's own. |
| `cc` | bool | `false` | Use the C libraries of the task's dependencies and link the target's libc. |
| `shared` | bool | `false` | `rule.zig.library` only: a shared library (`-dynamic`). |

### The job and its inputs

The task gets one `zig.build` job. It runs `zig build-exe` or
`zig build-lib` on `root` with `--name`, `-O` and `-target`, and writes
its output into the job's output directory, which a rule names `${out}`.

- When `root` is a workspace file, the job's declared inputs are every
  file below the directory of `root` (without `.jolt`). The files that
  `root` imports with `@import` and `@embedFile` are among them, so they
  count. Editing a file elsewhere in the workspace doesn't build the task
  again.
- A workspace `root` that doesn't exist is an evaluation error naming the
  file and the task.

Because every file below `root`'s directory is an input, keep each Zig
task's sources in a directory of their own. Otherwise an edit to an
unrelated file in the same directory rebuilds the task.

zig's own caches, `--cache-dir` and `--global-cache-dir`, are in the
job's temp directory. No zig cache is shared between jobs, kept after
one, or read from your home directory. Each job compiles what it needs,
compiler_rt and the target's libc included. Jolt's cache, which keeps the
job's result, is what saves the work the next time.

A source that zig rejects fails the job with zig's output.

### What the task publishes

A program:

- It is the task's `bin` artifact: `hello`, or `hello.exe` for windows.
  Other tasks can use it as a tool
  ([Tools and host programs](../rules/tools-and-hosts.md)).
- With `cc = true`, the shared libraries it links are in its `lib`
  artifact, directly in its root, and it is linked with
  `-rpath $ORIGIN/../lib` (`@loader_path/../lib` on macOS), so that it
  finds them from `bin`. On Windows they are beside it in `bin`.
- Its `lib` artifact is always published, and is empty when the program
  needs no library from it. A task that reads another task's `lib`
  artifact therefore works in every configuration.

A library:

- A static library is the task's `archive` artifact, `lib<name>.a`. It
  holds what it needs of compiler_rt, so a `rule.cxx.executable` task
  that requires it links it with the C/C++ toolchain as it links a
  `rule.cxx.library` archive.
- With `shared = true`, the library is the task's `shared` artifact,
  `lib<name>.so` (`lib<name>.dylib`, `<name>.dll`). A shared library is
  linked with the rpath `$ORIGIN` (`@loader_path`), so that it finds the
  libraries it needs beside it.
- Its `headers` artifact has the C headers that the task's
  `export headers` block adds.

### Using C libraries

With `zig.cc = true`, a Zig task can call the C code of the tasks it
requires. zig also gets:

- `-I` for each include path and `-D` for each define of the
  dependencies' `headers` artifacts, so that `@cImport` sees their
  headers;
- their archives and shared libraries, and `-l` for their `libs`, so that
  the program links them;
- `-lc`, which links the target's libc. zig provides that libc itself.

In this task, `crc` is a library task that `hello` requires:

```jolt
task hello {
  requires = [crc]
  use rule.zig.executable { name = "hello" }
  zig.cc = true
}
```

### Reproducibility

A job's output is the same for the same inputs on one machine. In this
version it isn't the same byte for byte across workspaces at different
paths: zig has no prefix map for Zig sources, so the debug information
holds the workspace's absolute path. Both outputs have the same
fingerprint, and the cache serves whichever was published first.

## rule.zig.test

`rule.zig.test` runs Zig tests as a job, so that a passing test run is
cached like a build.

```jolt
task parse.test {
  param filter: string = ""
  use rule.zig.test { filter = filter }
}
```

The rule has `root`, `optimize`, `args` and `cc` as above. It also has
`filter`, zig test's `--test-filter`, which isn't passed when empty. The
task above declares a param of its own, `filter`, and passes it on. A
task's params can be bound on the command line, so you can choose tests
per build: `jolt build parse.test:filter='number'`.

One `zig.test` job runs `zig test` on `root`. That compiles the tests of
`root` and of the files it imports, and runs them in the job's sandbox.
The job writes `<task>.xml`, a JUnit report with one test case per test,
and the task publishes it in its `report` artifact. Each test case:

- is named as zig names it (`main.test.parse number`);
- is passed, failed with zig's error name and stack trace, or skipped
  (`error.SkipZigTest`).

A failed test fails the job, and the build's error names the task and
each failed test. If the tests didn't compile, the error has zig's output
instead.

A failed run isn't cached. A passing run is found in the cache until an
input changes; `jolt build --force` runs it again anyway.

Zig tests run only for the execution platform, since the job has to run
the test program it built. `rule.zig.test` is an evaluation error in a
configuration whose `os` or `arch` differs from its execution platform's,
or whose zig toolchain's target is for another os or arch.
