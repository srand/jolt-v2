# Common recipes

This page collects complete, worked setups for situations that come up in
most projects: a library with tests and an application, generated code, a
cross build, third-party packages, and debug and release builds. Each one
shows every file involved and then says what the parts do. Use it to find
a starting point to copy, or to see how features from the other pages of
this guide fit together.

It assumes [Getting started](../getting-started.md). The examples use
these ideas, each explained where it first appears and in the page linked
here:

- a **task** is a named unit of work in a recipe, a `jolt.build` file,
  and `requires` lists the tasks it depends on
  ([Tasks, parameters and dependencies](../language/tasks.md));
- a **rule**, such as `rule.cxx.library`, is the reusable logic a task
  uses to do its work, and the task sets the rule's params
  ([How values reach rules](../language/data-flow.md));
- a **configuration** is a named target in `jolt.workspace`: OS,
  architecture and toolchain ([Configurations and toolchains](configurations.md)).

## A library, its tests and an application

The most common shape of a C++ project: a library, a googletest program
that tests it, and an application that links it. A bare `jolt build`
should build the application and run the tests.

```text
ws/
├── jolt.workspace
├── jolt.build              # preset and default task
├── rules/
│   └── system.rules        # googletest, from the machine
├── net/
│   ├── jolt.build          # net, net.tests, net.check
│   ├── include/net/*.h
│   ├── src/*.cpp
│   └── tests/*.cpp
└── app/
    ├── jolt.build          # app
    └── src/*.cpp
```

`jolt.workspace` marks the root of the workspace and defines its
configurations:

```jolt
# jolt.workspace
workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
```

- `config linux-amd64-gcc` defines one configuration: Linux on amd64,
  compiled with gcc. `default_config` makes it the one a build uses when
  the command line names none.
- `rules = "rules"` names the rules directory, where the workspace keeps
  its `*.rules` files. This workspace has one, `rules/system.rules`.

The recipe at the root holds what the whole workspace shares:

```jolt
# jolt.build
# The C++ settings of our own code.
preset project.cxx {
  cxx.std      = "c++23"
  cxx.warnings = "error"
}

task default {
  requires = [app, net.check]
}
```

- `preset project.cxx` is a [preset](../language/presets.md): a named
  group of values that tasks apply with `use preset.project.cxx`. Here it
  holds the C++ standard and makes warnings errors, so that the three C++
  tasks below don't each repeat them.
- `task default` is the task a bare `jolt build` builds. It uses no rule
  and does nothing itself; it only requires the application and the test
  run, so building it builds both.

googletest isn't built by this workspace. It is taken from the machine,
as a [system library](system-libraries.md):

```jolt
# rules/system.rules
syslib googletest { libs = ["gtest"] }
```

This line says that a library named `googletest` exists on the machine
and is linked with `-lgtest`. Tasks require it as `syslib.googletest`.

The library and its tests:

```jolt
# net/jolt.build
# The networking library.
task net {
  use rule.cxx.library
  use preset.project.cxx
  cxx.sources = glob("src/*.cpp")
  cxx.headers = glob("include/**/*.h")
  export headers { incpaths = ["include"] }
}

# The unit tests of net, a googletest program with its own main().
task net.tests {
  use rule.cxx.executable
  use preset.project.cxx
  requires    = [net, syslib.googletest]
  cxx.sources = glob("tests/*.cpp")
}

# Runs the unit tests: jolt build net.check, or a subset with
# jolt build net.check:filter='Socket*'.
task net.check {
  param filter: string = "*"
  requires = [net.tests]
  use rule.googletest.run { filter = filter }
}
```

- `net` builds a static library from the sources that `glob` finds,
  relative to the recipe's directory `net/`. `cxx.sources` and
  `cxx.headers` are params of the rule; the prefix `cxx.` is how a task's
  body addresses the params of the C/C++ rules.
- `export headers { incpaths = ["include"] }` adds `net/include` to the
  include path of every task that requires `net`. Without it, they would
  link the library but not find its headers
  ([Named artifacts and dependencies](../language/artifacts.md)).
- `net.tests` builds an executable from the test sources.
  `requires = [net, syslib.googletest]` makes it compile against the
  headers of `net` and link `net` and googletest.
- `net.check` runs that program. Building a test program and running it
  are separate tasks: `rule.googletest.run` runs the programs of the
  tasks it requires ([googletest programs](googletest.md)).
- `param filter` gives `net.check` a param of its own, which
  `{ filter = filter }` forwards to the rule. That is what lets you
  choose tests on the command line: `jolt build net.check:filter='Socket*'`.

The application:

```jolt
# app/jolt.build
task app {
  use rule.cxx.executable
  use preset.project.cxx
  requires    = [net]
  cxx.sources = glob("src/*.cpp")
}
```

`app` requires only `net`. It gets the library and its include path from
that one line.

`jolt build` builds the application and runs the tests. The test run is
cached like any job: it runs again only when the test program, or the
filter, changes. A failing test fails the build, which names it, and its
output is shown. See [googletest programs](googletest.md).

## Code generated from .proto files

A code generator adds a step before the compile: a program reads a
description and writes source files, which are then compiled like the
rest. This recipe shows the whole chain for protocol buffers, including
building the generator itself.

The `examples/protobuf` workspace of the Jolt repository downloads
protobuf, builds it with its CMake build, and generates C++ from a
`.proto` file with the resulting `protoc`. It has four parts.

First, protobuf itself, from its release tarball:

```jolt
# third_party/protobuf/jolt.build
# protobuf 3.21.12, downloaded pinned by its SHA-256 and built with its own
# CMake build.
task protobuf_src {
  use rule.http.get
  http.url    = "https://github.com/protocolbuffers/protobuf/releases/download/v21.12/protobuf-cpp-3.21.12.tar.gz"
  http.sha256 = "4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460"
  http.strip  = 1
}

task protobuf {
  use rule.cmake
  requires       = [protobuf_src]
  cmake.srcdir   = protobuf_src.download.dir
  cmake.options  = ["protobuf_BUILD_TESTS=OFF", "protobuf_WITH_ZLIB=OFF"]
  cmake.libs     = ["protobuf"]
  cmake.programs = ["protoc"]
}
```

`protobuf_src` downloads and unpacks the sources, and `protobuf` builds
them with CMake and offers the library `protobuf` and the program
`protoc` to other tasks. [Downloads](downloads.md) explains both tasks
line by line.

Second, a rule of the workspace that runs `protoc`. The builtin rules
don't know this workspace's generator, so the workspace defines a rule
for it in its rules directory:

```jolt
# rules/proto.rules
# C++ code generated from .proto files with protoc, the program of the
# protobuf task. It provides the generated sources, headers and their
# directory as sources, headers and incpaths.
rule proto.cxx {
  param protos: list<path>
  tool protoc = task protobuf@exec

  for each p in protos {
    job {
      inputs  = [p]
      outputs = ["gen/", "gen/${p.stem}.pb.cc", "gen/${p.stem}.pb.h"]
      run     = ["${protoc}", "--cpp_out=${out}/gen", "-I", p.dir, p]
    }
  }
  provide sources += outputs(".pb.cc")
  provide headers += outputs(".pb.h")
  provide incpaths += outputs("gen/")
}
```

- `param protos` declares the rule's one input: the `.proto` files.
- `tool protoc = task protobuf@exec` names the program the rule runs: the
  program of the task `protobuf`. A task that uses the rule therefore
  waits for protobuf to be built. `@exec` is explained in
  [the next section](#a-generator-for-a-cross-build).
- `for each p in protos { job { ... } }` declares one job per `.proto`
  file. A job is one command that Jolt runs, caches and can distribute.
  `inputs` are the files it may read, `outputs` the files it writes, and
  `run` its command line. `${out}` stands for the job's output directory
  and `${protoc}` for the tool's executable.
- The three `provide` lines hand the generated `.pb.cc` files, `.pb.h`
  files and their directory to the rules that come after this one in a
  task.

[Rules and jobs](../rules/writing-rules.md) explains how to write rules.
For protocol buffers alone you don't need your own: the builtin
[protobuf rules](protobuf.md) do this. The rule is shown here because the
pattern is the same for any generator.

Third, a library that uses the rule:

```jolt
# greeting/jolt.build
# A library that keeps a greeting in a protobuf message. Its API,
# greeting/greeting.h, doesn't expose the generated code.
task greeting {
  requires = [protobuf]
  pb = use rule.proto.cxx { protos = ["proto/greeting.proto"] }
  use rule.cxx.library { use pb }
  cxx.sources = ["src/greeting.cpp"]
  cxx.headers = ["include/greeting/greeting.h"]
  cxx.libs    = ["pthread"]

  export headers {
    incpaths = ["include"]
  }
}
```

And fourth, the application:

```jolt
# app/jolt.build
task app {
  use rule.cxx.executable
  requires    = [greeting]
  cxx.sources = ["main.cpp"]
}

task default {
  requires = [app]
}
```

How the parts work together:

- `greeting` requires `protobuf`, so its compiles see protobuf's installed
  headers and `app` links `libgreeting.a` and then `libprotobuf.a`, which
  `greeting` passes on.
- `greeting` uses two rules, and they run in the order of their `use`
  lines: `rule.proto.cxx` before `rule.cxx.library`. The first use is
  assigned to the name `pb`, which makes it a result: `pb` holds what
  the rule provides. `use pb` in the use block of `rule.cxx.library`
  appends the generated sources, headers and include directory to that
  rule's `sources`, `headers` and `incpaths`. The library is therefore
  compiled from `src/greeting.cpp` and the generated `greeting.pb.cc`.
- A changed `.proto` file reruns `protoc`, the compiles of `greeting`, its
  archive and the link, but not protobuf's CMake build. The download runs
  once and is reused by every later build and configuration.
- It needs `cmake` and `ninja` on the machine, which `rule.cmake` runs to
  build protobuf.

## A generator for a cross build

When you build for another target, such as an ARM board from an amd64
desktop, a code generator must still run on the build machine. A `protoc`
compiled for the board couldn't run there.

Jolt separates the two with a configuration's execution platform: the OS
and architecture its jobs run on, which a configuration sets with `exec`
and which is otherwise the same as its target. `@exec` on the `tool`
line, as in `proto.cxx` above, builds the tool for the execution platform
of the jobs that run it, rather than for the target.

With a configuration for an ARM board whose `exec` is `linux`/`amd64`,
`protoc` is built for `linux`/`amd64` while `greeting` is compiled for
the board. Nothing in `greeting`'s recipe changes.

A `requires` entry can switch configuration the same way:
`requires = [codegen@exec]`.

## Package recipes from a pinned archive

Recipes for common third-party packages, such as zlib or OpenSSL, are the
same in every workspace that uses them. Instead of copying them into each
one, keep them in one place, publish them as an archive, and name that
archive in `jolt.workspace`, pinned by its SHA-256:

```jolt
# jolt.workspace
workspace {
  default_config = linux-amd64-gcc
  include        = [{ url = "https://example.com/pkgs/rev1.tar.gz", sha256 = "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08" }]
}
```

```jolt
# app/jolt.build
task app {
  use rule.cxx.executable
  requires    = [zlib]
  cxx.sources = ["main.cpp"]
}
```

`include` lists workspaces whose recipes become part of this build. An
entry with `url` and `sha256` is a remote include: Jolt fetches the
archive and checks its hash. `app` then requires `zlib` as if the task
were defined in this workspace, although no `zlib` recipe is checked in
here.

- The archive is a workspace of its own, with a `jolt.workspace` at its
  root or in its one top-level directory. Its tasks are required by their
  own names.
- The first build fetches it and keeps it in the local cache, the cache
  on your machine; later builds, also of other checkouts, work without
  network access.
- To move to a new revision, change `url` and `sha256`. Only the jobs
  whose recipes or sources changed are built again.
- To change one package, define a task of the same name in your own
  workspace: `zlib/jolt.build` with `task zlib` replaces the archive's
  `zlib` for every task that requires it, the archive's own included, and
  Jolt prints a note naming both definitions.

See [Remote includes](../reference/workspace.md#remote-includes) for
every rule.

### Another version of an included package

Replacing a task, as in the last point above, means writing its whole
recipe again. Often you want the collection's recipe and only another
version of the sources. For that, override the task instead of replacing
it: an `override task` block names an included task and holds only the
values to change.

```jolt
# jolt.build
override task zlib.src {
  http.url    = "https://example.org/zlib-1.3.1.tar.gz"
  http.sha256 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
}
```

Here `zlib.src` is the collection's task that downloads zlib's sources,
and the override gives it another URL and hash. Every task that requires
`zlib.src`, the collection's own included, builds from zlib 1.3.1; the
task's other values stay as the collection wrote them.

`override task zlib { cmake.options += ["ZLIB_COMPAT=ON"] }` adds a CMake
option the same way: `+=` appends to the list the collection's recipe
set. See [Overriding included tasks](../language/overrides.md).

## Debug and release builds

To build the same program in two ways, give its task a parameter and
switch on it:

```jolt
task app {
  param debug: bool = false
  use rule.cxx.executable
  cxx.sources = glob("src/*.cpp")
  switch debug {
    case true {
      cxx.optimize = "none"
      cxx.defines  = ["APP_DEBUG"]
    }
    case false { cxx.optimize = "speed" }
  }
}
```

- `param debug: bool = false` declares a param named `debug`, a boolean
  that is `false` unless a build binds it.
- `switch debug { ... }` sets different values for each case: without
  optimization and with the define `APP_DEBUG` for a debug build,
  optimized for speed otherwise
  ([Switch and configuration reads](../language/switch.md)).

A plain `jolt build app` builds the release variant. The command line
binds the param after the task's name and a colon:
`jolt build app:debug=true` builds the debug variant and puts the result
in `.jolt/out/<config>/app+debug=true/`, next to the default build's
`app/`. The two are different task instances, each cached by itself, so
both stay cached and switching between them rebuilds nothing.

A parameter applies to its task only: `app:debug=true` still links the
libraries that `app` requires as they are built by default. To build a
dependency differently too, bind it in the `requires` entry
(`requires = [net { debug = debug }]`) or use a configuration attribute
that every task reads
([Configurations and toolchains](configurations.md)).

> TODO(docs): binding a dependency's parameter from the requiring task's
> own parameter, as in `net { debug = debug }`, isn't shown by any
> scenario of DSL-007; confirm that a `requires` binding may read the
> task's parameters.
