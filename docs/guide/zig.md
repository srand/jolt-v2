# Zig programs

Jolt builds Zig programs and libraries and runs Zig tests with the
configuration's zig toolchain. `zig build-exe`, `zig build-lib` and
`zig test` run in the job's sandbox, cross-compile for the configuration's
target, and are cached and distributed to workers like any other job.
Jolt never runs `zig build`: `build.zig` and `build.zig.zon` aren't read,
and no package is fetched.

## A zig toolchain in the configuration

A configuration names a zig toolchain, the builtin `zig` or one you define
in a `*.rules` file of the rules directory, with a version, a Zig target
triple, or both:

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

The toolchain is the `zig` on `PATH` (in a workspace with a
[Nix shell](configurations.md), the shell's `PATH`), with its links
followed. `zig version` gives its version (`0.14.0`, or
`0.15.0-dev.233+7c85dc460` for a development build), which the
definition's version matches as a prefix that ends before a dot, and
`zig env` its library directory. With a version, a zig of another version
fails the build before it starts, naming the toolchain, its version and
the version found.

zig isn't a C/C++ toolchain: a zig definition sets only `version` and
`target`, and `zig cc` never compiles C/C++ tasks.

Its identity, which every Zig job's fingerprint covers, is its version and
the content of the `zig` executable and of every file below its library
directory, hashed once and again only when a file changes; for a zig from
the Nix store, the names of its store paths. A Zig job may read the
executable and the library directory in the sandbox.

### In a configuration with an image root

In a configuration whose jobs run inside an image (`root = task <image>`),
the toolchain is the `zig` on the image's `PATH`, as the configuration's
other toolchains are: `zig version` run inside the image gives its version,
which a definition's version must match, and its identity is the image's
digest and the path of zig inside it, not its files. The Zig jobs run that
zig inside the image. On a build cluster, such a job goes to any worker of
its execution platform, which runs the zig of the image. An image without
zig on its `PATH` fails the job, naming zig, the image and the
configuration.

## The target

Without `target` in the definition, the target follows the
configuration's `os` and `arch`:

| `arch` | Zig arch | `os` | Zig os |
| --- | --- | --- | --- |
| `amd64` | `x86_64` | `linux` | `linux` |
| `arm64` | `aarch64` | `macos` | `macos` |
| `riscv32`, `riscv64` | the same | `windows` | `windows` |
| | | `none` | `freestanding` |

so `linux-amd64` builds for `x86_64-linux`, and zig uses its default abi
for it. With `zig.cc = true` in a configuration that names a C/C++
toolchain, the abi is that of the C/C++ toolchain's target (`gnu`, `musl`,
`msvc` ...), as in `x86_64-linux-gnu`, so that the program links with
libraries that toolchain built. If a task provides that C/C++ toolchain
(`toolchain sdk : gcc { task = sdk }`), its target isn't known when the
Zig task is evaluated: `zig.cc = true` there is an evaluation error
unless the zig definition sets `target`. The embedded arches `armv6m`, `armv7m`,
`armv7em`, `armv8m.main` and `xtensa` have no default: a configuration
of one of them needs a zig toolchain with `target`, or its Zig tasks are
an evaluation error.

zig cross-compiles itself: a job runs on the configuration's execution
platform with that platform's zig and needs no C/C++ toolchain.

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

| Param | Type | Default | Meaning |
| --- | --- | --- | --- |
| `root` | path | `"main.zig"` | The root source file: a workspace file, a file of a direct dependency's artifact, or one a job of the task produces. |
| `name` | string | root's stem | The program's or library's name. |
| `optimize` | `"Debug"`, `"ReleaseSafe"`, `"ReleaseFast"` or `"ReleaseSmall"` | `"Debug"` | zig's `-O`. |
| `args` | list&lt;string&gt; | `[]` | Further arguments of zig, after Jolt's own. |
| `cc` | bool | `false` | Use the C libraries of the task's dependencies and link the target's libc. |
| `shared` | bool | `false` | `rule.zig.library` only: a shared library (`-dynamic`). |

The task gets one `zig.build` job, which runs `zig build-exe` or
`zig build-lib` on `root` with `--name`, `-O`, `-target` and its output
in `${out}`. Its declared inputs are every file below the directory of a
workspace `root` (without `.jolt`); a workspace `root` that doesn't
exist is an evaluation error naming the file and the task. The files
that `root` imports with `@import` and `@embedFile` count, and editing a
file elsewhere in the workspace doesn't build it again. Keep each Zig task's sources in a
directory of their own.

zig's caches, `--cache-dir` and `--global-cache-dir`, are in the job's
temp directory: no cache is shared between jobs, kept after one, or read
from your home directory, and each job compiles what it needs, compiler_rt
and the target's libc included.

A program is the task's `bin` artifact (`hello`, `hello.exe` for
windows), which other tasks can use as a tool. With `cc = true`, the
shared libraries it links are in its `lib` artifact, flat, and it is
linked with `-rpath $ORIGIN/../lib` (`@loader_path/../lib` on macOS); on
Windows they are beside it in `bin`. Its `lib` artifact is always
published, empty when it needs none (DSL-037). A shared library is linked
with the rpath `$ORIGIN` (`@loader_path`), so that it finds those it needs
beside it. A library is its `archive`
artifact, `lib<name>.a`, or with `shared = true` its `shared` artifact,
`lib<name>.so` (`lib<name>.dylib`, `<name>.dll`); its `headers` artifact
has the C headers that the task's `export headers` block adds. A static
library holds what it needs of compiler_rt, so a `rule.cxx.executable`
task that requires it links it with the C/C++ toolchain as it links a
`rule.cxx.library` archive.

With `zig.cc = true`, zig also gets `-I` for each include path and `-D`
for each define of the dependencies' `headers` artifacts, their archives
and shared libraries, `-l` for their `libs`, and `-lc`, so that
`@cImport` sees their headers and the program links their libraries and
the target's libc, which zig provides:

```jolt
task hello {
  requires = [crc]
  use rule.zig.executable { name = "hello" }
  zig.cc = true
}
```

A source that zig rejects fails the job with zig's output.

A job's output is the same for the same inputs on one machine, but in
this version not byte for byte across workspaces at different paths: zig
has no prefix map for Zig sources, so the debug information holds the
workspace's absolute path. Both have the same fingerprint, and the cache
serves whichever was published first.

## rule.zig.test

```jolt
task parse.test {
  param filter: string = ""
  use rule.zig.test { filter = filter }
}
```

It has `root`, `optimize`, `args` and `cc` as above, and `filter`, zig
test's `--test-filter` (not passed when empty), which a task can forward
from the command line: `jolt build parse.test:filter='number'`.

One `zig.test` job runs `zig test` on `root`, which compiles the tests of
`root` and the files it imports and runs them in the job's sandbox. It
writes `<task>.xml`, a JUnit report with one test case per test, named as
zig names it (`main.test.parse number`), passed, failed with zig's error
name and stack trace, or skipped (`error.SkipZigTest`), and the task
publishes it in its `report` artifact.

A failed test fails the job, and the build's error names the task and
each failed test; if the tests didn't compile, zig's output. A failed run
isn't cached; a passing one is found in the cache until an input changes
(`jolt build --force` runs it again).

Zig tests run only for the execution platform: `rule.zig.test` in a
configuration whose `os` or `arch` differs from its execution platform's,
or whose zig toolchain's target is for another os or arch, is an
evaluation error.
