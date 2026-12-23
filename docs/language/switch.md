# Switch and configuration reads

Every build so far ran in one configuration, `linux-amd64-gcc`, and no
recipe cared which. This page gives the workspace a second configuration
and lets a task behave differently in each: it reads the configuration's
attributes, and it chooses statements with `switch`. It builds on
[Named artifacts and dependencies](artifacts.md).

!!! note "The example"
    This page starts from `examples/tutorial/artifacts/` in the Jolt
    repository and leaves the workspace as `examples/tutorial/switch/`. The
    workspace gets a configuration for releases. `hello` is built without
    optimization for everyday work and optimized for a release, and
    `hello --version` says which it is. That changes `jolt.workspace`,
    `hello/jolt.build` and `hello/main.cpp`.

## What the page adds

**A second configuration.** A **configuration** is a named set of
**attributes** in `jolt.workspace`. `os`, `arch` and `toolchain` are
attributes that Jolt itself understands. You can add attributes of your
own, with any name; they mean whatever your recipes make of them. Give
both configurations an attribute `variant`:

**`jolt.workspace`**

```jolt
workspace {
  default_config = linux-amd64-gcc
}

# The configuration for everyday work: quick to build, easy to debug.
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  variant   = "debug"
}

# The configuration releases are built in.
config linux-amd64-gcc-release {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  variant   = "release"
}
```

**A task that reads it.** In the task `hello`, the lines from
`cxx.sources` to the `resources` block become the following. A define
carries the variant into the program, and the two lines that made every
build optimized move into a `switch`:

**`hello/jolt.build`** (part)

```jolt
  cxx.sources  = ["main.cpp"]
  cxx.warnings = "all"
  cxx.defines  = ["HELLO_VARIANT=\"${config.variant}\""]
  switch config.variant {
    case "release" {
      cxx.optimize   = "speed"
      cxx.debug_info = false
    }
    default { cxx.optimize = "none" }
  }
```

Run `jolt fmt` afterwards: with the longer names gone, the `requires` line
above them needs fewer spaces before its `=`, and it becomes

**`hello/jolt.build`** (part)

```jolt
  requires     = [greet { lang = lang }]
```

The program prints the variant:

**`hello/main.cpp`** (part)

```cpp
        std::cout << "hello (" << HELLO_VARIANT << "), with greet " << greet::Version() << "\n";
```

Build in the default configuration, then in the new one. `@<config>` after
a task chooses the configuration for that request:

```console
$ jolt build
succeeded index . (0.0 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.7 s
$ jolt build hello@linux-amd64-gcc-release
succeeded index . (0.0 s)
succeeded hello@linux-amd64-gcc-release cxx.compile main.cpp.o (0.4 s)
succeeded hello@linux-amd64-gcc-release cxx.link hello (0.1 s)
build succeeded in 0.6 s
$ .jolt/out/linux-amd64-gcc-release/hello/bin/hello --version
hello (release), with greet 1.2.0
```

Look closely at the second build. `hello` was compiled and linked for the
release configuration. `greet` and `text` were not built again, although
the program was built in a configuration they had never been built in.
[Reads decide what rebuilds](#reads-decide-what-rebuilds) below explains
why that is correct.

Each configuration has its own directory below `.jolt/out`, so the debug
and the release program don't overwrite each other.

## Reading the configuration

```jolt
cxx.defines = ["HELLO_VARIANT=\"${config.variant}\""]
```

A task is always built in one configuration. Its recipe, and the rules it
uses, read that configuration's attributes as `config.<name>`:
`config.variant` is `"debug"` or `"release"` here, and `config.os` is
`"linux"` in both.

`os`, `arch` and `toolchain` always exist. Any other attribute exists only
in the configurations that define it, and reading one that the
configuration doesn't define is an error naming the attribute and the
configuration. With `config.flavor`:

```text
hello/jolt.build:9:44: the configuration "linux-amd64-gcc" has no attribute "flavor"
```

So an attribute that recipes read should be defined in every
configuration they are built in, as `variant` is.

### Reads decide what rebuilds

While Jolt evaluates a task instance, it records every configuration
attribute that is read for it, including the reads of the rules and
classes it uses. `jolt inspect` shows the record. `hello` reads two
attributes, and `greet` reads none:

```console
$ jolt inspect hello
...
Configuration
  linux-amd64-gcc
  reads os = linux
  reads variant = debug
...
$ jolt inspect greet
...
Configuration
  linux-amd64-gcc

Dependencies
...
```

The record decides two things.

**What counts as the same task instance.** Two configurations that differ
only in attributes a task doesn't read build the same task instance once.
`greet` and `text` never read `variant`, and the two configurations agree
on everything else, so `greet` in `linux-amd64-gcc-release` is the very
instance that was built in `linux-amd64-gcc`. That is why the release
build above built only `hello`.

**What a change rebuilds.** The fingerprint of each of a task's jobs
includes exactly the attributes it reads, plus the OS, the architecture
and the toolchain, always. Changing `variant` in a configuration rebuilds
`hello`, which reads it, and nothing that doesn't.

Without this, adding a configuration would rebuild the world, and every
attribute would be an input of every job. With it, you can add attributes
freely: only the tasks that look at one pay for it.

A read counts wherever the expression that reads is written: in the task's
body or its `requires` entries, a [base task](inheritance.md), an
[override](overrides.md), a [preset](presets.md) it applies, the
[class and component](classes.md) that generate it, a
[file block](file-blocks.md), or a rule it uses, a param's default
included. Only reads in `switch` cases that don't apply don't count
([below](#switches-and-reads)).

A task's reads are its own. `hello.dist` requires `hello` and reads no
attribute itself. Changing `variant` changes `hello`'s jobs, and the jobs
of `hello.dist` that depend on them change through their fingerprints, as
with any change to a dependency.

## switch

```jolt
switch config.variant {
  case "release" {
    cxx.optimize   = "speed"
    cxx.debug_info = false
  }
  default { cxx.optimize = "none" }
}
```

`switch` chooses statements by a value. After the keyword comes the
**subject**, the value to look at, and in the braces one or more `case`
blocks and optionally a `default` block:

- The first case whose values include the subject's value applies: its
  statements count as if they were written in place of the `switch`. There
  is no fall-through to the next case.
- `default` applies when no case does.
- With no matching case and no `default`, the switch adds nothing. That
  isn't an error, and cases don't have to cover every value.

So in the release configuration `hello` gets `cxx.optimize = "speed"` and
`cxx.debug_info = false`, and in every other configuration
`cxx.optimize = "none"`.

The subject isn't limited to the configuration. It can be a task's
parameter, including a `bool`, and a case can list several values. This
task from another project shows both; it isn't part of the tutorial
workspace:

```jolt
task nng {
  param tls: bool = false
  use rule.cmake
  switch tls {
    case true {
      requires      += [mbedtls]
      cmake.options += ["NNG_ENABLE_TLS=ON"]
    }
    case false { cmake.options += ["NNG_ENABLE_TLS=OFF"] }
  }
  switch config.os {
    case "windows" { cmake.libs += ["ws2_32"] }
    case "linux", "macos" { cmake.libs += ["pthread"] }
    default { cmake.libs += ["c"] }
  }
}
```

More rules:

- Case values are literals. A case may list several, separated by commas.
- A case may hold anything the surrounding block allows: assignments,
  `use` lines, `requires`, file blocks, `export`, nested switches, and in
  a class, task blocks.
- `switch` works in tasks, components, file blocks, export blocks (a
  task's or a rule's), rules, classes and host program definitions. In an
  export block its cases hold fields:

  ```jolt
  export headers {
    incpaths = ["include"]
    switch config.os {
      case "windows" { defines += ["LIB_WIN32"] }
      default { defines += ["LIB_POSIX"] }
    }
  }
  ```

  In a rule's export block, a case only assigns or adds to fields declared
  outside the switch: a field declared with a type in a case is an error,
  as an artifact's fields don't depend on the configuration.

### Checked case values

When the subject's possible values are known, a case value outside them is
an error naming the value, the subject and the location. With
`switch config.os` and `case "widnows"`:

```text
hello/jolt.build:11:10: the case "widnows" can never apply: config.os is "linux", "macos", "windows" or "none"
```

The possible values are known for:

- a parameter with allowed values, a value of an
  [enum type](types.md#enum-types), whose case values are its names
  written without quotes, a parameter with a
  [range](tasks.md#a-range-for-an-int-parameter), and a `bool`;
- `config.os`: `linux`, `macos`, `windows`, `none`;
- `config.toolchain`: `gcc`, `clang`, `msvc`;
- `config.arch`: `amd64`, `arm64`, `armv6m`, `armv7m`, `armv7em`,
  `armv8m.main`, `riscv32`, `riscv64`, `xtensa`.

These lists are built into Jolt and are the same in every workspace, so a
case for a toolchain your workspace doesn't configure yet is fine. The
same value in two cases of one switch is an error naming both.

An attribute of your own, such as `variant`, has no known set of values,
so a misspelled case for it is simply a case that never applies.

### Switches and reads

A switch on `config.<attr>` counts as reading that attribute. Attributes
read only inside cases that didn't apply are not recorded. In this task,
which isn't part of the tutorial workspace:

```jolt
task fw {
  use rule.cxx.executable
  cxx.sources = glob("src/*.c")
  switch config.os {
    case "none" { cxx.defines += ["BOARD_${config.board}"] }
    default { cxx.defines += ["HOSTED"] }
  }
}
```

In a configuration with `os = "linux"`, `fw` reads `os` but not `board`,
so changing `board` there doesn't rebuild it.

A task that a class generates inside a case exists only in the
configurations where the case applies; see
[Classes and components](classes.md).

Next: [Per-file values](file-blocks.md).
