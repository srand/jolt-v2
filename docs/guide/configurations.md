# Configurations and toolchains

This page explains how you tell Jolt what to build for and what to build
with. A **configuration** names a target: an operating system, an
architecture and one or more toolchains. A **toolchain** is a compiler
suite (gcc, clang or msvc) or the toolchain of another language, such as
go or rust. You need this page when you:

- build for more than one target, or cross-compile;
- want debug and release builds, or a sanitizer build, of the same
  recipes;
- need a particular compiler version, or a compiler that isn't installed
  on the machine but comes from an SDK;
- want to know why a compiler upgrade, or a change to a configuration,
  rebuilt what it rebuilt.

It builds on [Getting started](../getting-started.md), whose workspace has
one configuration, and on [C and C++](cxx.md). The sections are in the
order you are likely to need them: configurations first, then the ways to
choose and define toolchains.

Example: `examples/configs` in the Jolt repository builds one program in two configurations that differ in an attribute of their own.

## Configurations

A **configuration** is a named set of attributes that says what to build
for: target OS, architecture and toolchain, optionally a sysroot, any
attributes of your own, and the execution platform its jobs run on.
Configurations are defined in `jolt.workspace`, the file at the root of
the workspace, one `config <name> { ... }` block each. Every task is built
in a configuration, and its output lands in a directory named after it,
`.jolt/out/<config>/`.

```jolt
workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc14"
}

config linux-arm64-clang {
  os        = "linux"
  arch      = "arm64"
  toolchain = "clang"
  sysroot   = "sysroots/arm64"
}

config cortex-m4-gcc {
  os        = "none"
  arch      = "armv7em"
  toolchain = "gcc"
  board     = "stm32f4"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
```

where `rules/toolchains.rules` defines the toolchain `gcc14` (see
[Named toolchains](#named-toolchains)):

```jolt
toolchain gcc14 : gcc { version = "14" }
```

This file does the following:

- The `workspace` block names the configuration that builds use when a
  request names none (`default_config`), and the rules directory, the
  directory whose `*.rules` files define the workspace's rules and
  toolchains.
- `linux-amd64-gcc` builds for Linux on x86-64 with gcc 14. The
  configuration's name is yours to choose; Jolt doesn't read meaning into
  it.
- `linux-arm64-clang` builds for Linux on 64-bit ARM with clang, against
  the headers and libraries of a sysroot.
- `cortex-m4-gcc` builds firmware for a microcontroller, without an
  operating system (`os = "none"`). `board` is an attribute of the
  workspace's own, which recipes read as `config.board`. A compiler can't
  run on a microcontroller, so the `exec` block names the **execution
  platform**: the OS and architecture of the machines that run the
  configuration's jobs, here Linux on x86-64. The other two configurations
  have no `exec` block, so their jobs run on machines of their own OS and
  architecture.

The attributes of a `config` block:

| Attribute | Required | Meaning |
| --- | --- | --- |
| `os` | yes | `linux`, `macos`, `windows` or `none` (bare metal). |
| `arch` | yes | `amd64`, `arm64`, `armv6m`, `armv7m`, `armv7em`, `armv8m.main`, `riscv32`, `riscv64` or `xtensa`. |
| `toolchain` | yes | A toolchain: builtin (`gcc`, `clang`, `msvc`, `go`, `rust`, `zig`, `python`, `perl`, `java`, `dotnet` or `node`) or [defined](#named-toolchains), or a list of them, at most one of each language, as `["gcc14", "go", "rust"]`. |
| `sysroot` | no | The sysroot every compile and link passes with `--sysroot`. |
| `exec { os, arch }` | for `os = "none"` | The execution platform: the OS and architecture the configuration's jobs run on. Defaults to the configuration's own. |
| anything else | no | Your own attributes, such as `board`, read as `config.board`. Their values are strings, numbers, bools, lists, maps, or names (see below). |

Jolt checks these attributes:

- The values of `os` and `arch` must come from the lists above; anything
  else is an error naming the configuration, the attribute and the value.
- A `toolchain` that isn't builtin or defined is an error naming it and
  the toolchains there are.
- A list with two C/C++ toolchains (or two go or two rust ones), or an
  empty list, is an error naming the configuration.
- A configuration missing `os`, `arch` or `toolchain` is an error too.

Recipes and rules read a configuration's attributes as `config.<name>`,
for example to compile other sources for another OS (see
[Switch and configuration reads](../language/switch.md)).
`config.toolchain` reads the kind of the configuration's C/C++ toolchain:
`gcc`, `clang` or `msvc`, also for a defined toolchain such as `gcc14`.

An attribute of your own can also hold a name, written without quotes,
for a value that a task passes on to a param of an
[enum type](../language/types.md#enum-types), such as `cxx.optimize`,
whose values are the names `off`, `debug`, `speed` and `size`:

```
config debug {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  optimize  = off
}

config release {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  optimize  = speed
}
```

```
task app {
  use rule.cxx.executable
  cxx.sources  = ["main.cpp"]
  cxx.optimize = config.optimize
}
```

A string wouldn't do here: `cxx.optimize` takes a name, and
`optimize = "speed"` in the configuration would be a type error in the
task. The name may be written alone, as above, or as an element of a
list, as `sanitize = [address, thread]`. Jolt takes the names that your
configurations give an attribute as the attribute's type, here
`enum { off, speed }`, so `config.optimize == sped` or a `case sped` in a
`switch config.optimize` is an error that names `off` and `speed`,
rather than a condition that is quietly never true.

A configuration only names its toolchains. A toolchain's version, its
drivers (its compiler programs, such as `gcc` and `g++`) and the task
that provides it belong to the toolchain's definition:
`toolchain.version` and `toolchain.task` in a configuration are errors
that say to define a toolchain instead.

> TODO(docs): DSL-005 doesn't say whether `sysroot` is a workspace path
> or a path on the machine, or relative to what. The example above assumes
> a path relative to `jolt.workspace`.

### Build variants: presets for a configuration

Debug and release builds differ in settings such as the optimization
level, which are params of the rules that tasks use, not attributes of a
target. A **preset** is a named group of such values (see
[Presets](../language/presets.md)). A configuration can apply presets to
every task built in it, with `use preset.<name>` lines in its block. That
is how debug and release builds are written without each task naming the
variant:

```jolt
config linux-amd64-gcc-debug {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.debug
}

config linux-amd64-gcc-release {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.release
}
```

The two configurations have the same target and toolchain and differ
only in the preset they apply. `preset.debug` and `preset.release` are
[builtin presets](../reference/builtin-presets.md), which Jolt ships:

- `preset.release` sets `cxx.optimize = speed`,
  `cxx.debug_info = false` and `cxx.defines += ["NDEBUG"]`, and builds
  Rust with cargo's release profile, Go without symbol table and Zig with
  `ReleaseSafe`.
- `preset.debug` sets `cxx.optimize = debug` and
  `cxx.debug_info = true`, cargo's dev profile and Zig's `Debug`.

A workspace's own [presets](../language/presets.md), defined in its
`jolt.build` files, apply the same way.

`jolt build app@linux-amd64-gcc-release` builds the task `app` in the
release configuration. It compiles with `-O2 -DNDEBUG` and without `-g`,
and so does every task `app` requires, including the tasks of
[included workspaces](../reference/workspace.md#including-another-workspace).

The details, for when a preset doesn't do what you expect:

- The presets apply in the order of the `use preset` lines, before
  everything else a task gets: the values it inherits from a base task,
  the presets of its own `use preset` lines and its own assignments. In
  each of these, `name = value` replaces the configuration's value and
  `name += [...]` appends to it, so a task can still override what it
  needs.
- They are the builtin presets and those of the `jolt.build` files of
  the workspace whose `jolt.workspace` holds the config block. A name
  that isn't one of them is an error naming the preset, the configuration
  and the `use` line.
- A value at an address that no rule of a task declares is ignored for
  that task: `cxx.optimize` doesn't concern a task built only with
  `rule.go.executable`. (An address is the name a param is set by in a
  task, `<family>.<name>`, such as `cxx.optimize`.) An address that no
  rule declares at all, builtin
  or of the rules directories of the workspace and the workspaces it
  includes, and that no use block of a task reads (as `${app.level}` in
  `use rule.cxx.executable { defines += ["LEVEL=${app.level}"] }`), is an
  error naming the address, the preset's line and the configuration: it
  catches a typo such as `cxx.optimise`.
- The `use preset` lines of every config block and `exec` block are
  checked once the recipes are discovered, whichever configuration the
  build uses: a typo in the release configuration's presets fails a debug
  build too, and `jolt list`, `jolt inspect` and the editor's diagnostics
  report it, as for an unknown toolchain.
- A `use preset` line isn't an attribute: it defines no `config.<name>`.
  The presets' values reach fingerprints only through the rules that read
  them, so a job whose rules read none of them, such as the job of a rule
  of your own that declares none of their addresses, has the same
  fingerprint in both configurations and is built once.
- The execution platform `<name>.exec` doesn't get the configuration's
  presets. Its `exec` block may have `use preset` lines of its own, which
  apply to the tools built for it:

  ```jolt
  config linux-amd64-gcc-debug {
    os        = "linux"
    arch      = "amd64"
    toolchain = "gcc"
    use preset.debug
    exec {
      os   = "linux"
      arch = "amd64"
      use preset.release
    }
  }
  ```

  Here a code generator required with `@exec`, that is, built for the
  execution platform so that the build's jobs can run it, is built
  optimized, while the program is built for debugging. When the execution platform has the
  configuration's own OS and architecture and either block has `use
  preset` lines, `<name>.exec` is a configuration of its own: the tools
  built in it get only the `exec` block's presets, and the builtin
  toolchain of the kind of a toolchain that a task provides.

### Configurations derived from another

Configurations that share most of their attributes needn't repeat them. A
configuration can be defined from another with `config <name> : <base>`,
naming only what differs, such as a sanitizer variant:

```jolt
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.release
}

config linux-amd64-asan : linux-amd64 {
  use preset.cxx.asan
}
```

`jolt build app@linux-amd64-asan` builds with the base's OS,
architecture, toolchain and `preset.release`, then
[`preset.cxx.asan`](../reference/builtin-presets.md).

- The derived configuration gets the base's attributes, its `use preset`
  and `use final preset` lines and its `exec` block, as if they were
  written first in its own block. The base may be defined before or after
  it in `jolt.workspace`.
- An attribute it sets replaces the base's (`toolchain` replaces the whole
  value, a single toolchain or a list); the attributes it doesn't set keep
  the base's, so it may leave out `os`, `arch` and `toolchain`.
- Its own `use preset` lines apply after the base's: a preset of its own
  replaces with `=` a value a preset of the base sets, and appends to it
  with `+=`. A `use final preset` of the base stays final, and an inherited
  `use preset` line can't be removed.
- An `exec` block of its own amends the base's field by field: the `os` or
  `arch` it sets replaces the base's, and its `use preset` lines come after
  the base's `exec` block's.
- A base may itself be derived. A base that doesn't exist, `host`, an
  execution platform (`<name>.exec`) and a cycle of configurations are
  errors, and no build starts.
- The derived configuration is a configuration of its own, with task
  instances of its own; its jobs' fingerprints count only the attributes
  and preset values its tasks read, not its name or its base's. A job
  that the derived configuration's presets don't reach has the same
  fingerprint as in the base and is taken from the cache.

### Choosing a configuration

A build request names a configuration after `@`:
`jolt build app@linux-arm64-clang` builds `app` in that configuration, and
`jolt build app` uses `default_config`. One build may ask for several.
Each is a task instance of its own, with its own jobs and its own output
directory, and they build in parallel:

```sh
jolt build app@linux-amd64-gcc app@linux-arm64-clang
```

A workspace needn't define any configuration. Without `default_config`,
a build uses the builtin configuration `host`, which describes your
machine:

- its OS and architecture;
- the C/C++ toolchain that `host_toolchain` in the workspace block names,
  or else, on Linux and macOS, the toolchain that `cc` on your `PATH`
  belongs to (or else gcc, then clang).

The first build of a checkout that uses `host` prints the toolchain it
chose, in a line at its end:

```console
$ jolt build app
the builtin configuration host uses gcc for linux/amd64
build succeeded in 1.2 s
```

Later builds don't repeat it. The line comes back when the choice
changes: when you set or change `host_toolchain`, when `cc` on your
`PATH` becomes another kind of compiler, or when the checkout is built on
another OS or architecture. Jolt remembers what it last printed for each
checkout in the local cache (`~/.cache/jolt/host/<hash of the workspace
root's path>`), so a build with another local cache directory, or after
that directory was deleted, prints it once more.

If no toolchain is found, the error suggests setting `default_config`.
`host` can be named like any
configuration, as in `default_config = host` or `app@host`, so no
configuration of the workspace can be named `host`.

Naming a configuration that isn't defined is an error naming it. How a
dependency's configuration follows from its requiring task's is in
[Which configuration a task instance is built in](../language/tasks.md#which-configuration-a-task-instance-is-built-in),
which also says what the execution platform `<name>.exec` of a
configuration holds, and why a request can't name it.

### Running jobs

Defining a configuration doesn't make your machine able to build it. A
job runs on your machine only if the machine's OS and architecture are
the job's execution platform and it has the job's toolchain (of its
definition's version, if it sets one). Otherwise the job fails with an
error naming what it needs and what the machine has. (A
[remote build](../remote-builds.md) runs jobs on the workers of a cluster
instead, which may be of other platforms than your machine.) A
[toolchain from a task](#a-toolchain-from-a-task) needs no installed
toolchain, only the execution platform. Nor does a configuration with
`root = task <image>`, whose jobs run inside the image and find their
toolchain there; see
[Running jobs inside an image](containers.md#running-jobs-inside-an-image).

Dependencies inherit the configuration of the task that requires them.
A `requires` entry or a tool can switch it, with `@<name>` or `@exec`,
as on the command line, and a task can pin its own configuration with
`use config.<name>`; see [Tasks](../language/tasks.md#dependencies-requires)
and [Tools](../rules/tools-and-hosts.md#tools). `exec` is reserved and
can't name a configuration.

### What a configuration change rebuilds

A job's **fingerprint** is the hash of everything that influences its
result; a job runs only when no result is cached under its fingerprint
(see [Caching and fingerprints](../caching.md)). The fingerprint of every
job includes the configuration's OS, architecture and toolchain identity,
and the other attributes its task reads, not the configuration's name. So
renaming a configuration rebuilds nothing, and changing an attribute
rebuilds only the tasks that read it. See
[Switch and configuration reads](../language/switch.md#reads-decide-what-rebuilds).

## Named toolchains

Jolt has the builtin toolchains `gcc`, `clang` and `msvc` (C/C++), `go`, `rust`, `zig`, `python`, `perl`, `java`, `dotnet` and `node`.
A builtin toolchain is the toolchain of that kind that Jolt finds on the
machine, whatever its version. When a build needs more than that, such as a fixed
version, a compiler at a particular path, or a toolchain that a task
provides, define a toolchain of your own. A definition goes in a `*.rules`
file of the workspace's rules directory, is based on a builtin toolchain
or on another definition, and is named in configurations like a builtin
one (`toolchain = "gcc13"`):

```jolt
toolchain gcc13 : gcc { version = "13" }
toolchain gcc13x : gcc13 { cxx = "/opt/gcc-13/bin/g++" }
toolchain go123 : go { version = "1.23" }
toolchain rust-musl : rust { target = "x86_64-unknown-linux-musl" }
toolchain zig014 : zig { version = "0.14" }
toolchain py312 : python { version = "3.12"  packages = "requirements.lock" }
toolchain perl538 : perl { version = "5.38"  modules = "cpan.lock" }
toolchain net8 : dotnet { version = "8"  packages = ["Humanizer.Core/2.14.1"]  lock = "nuget.lock" }
toolchain poky : gcc { task = poky_sdk }
```

Each line reads `toolchain <name> : <base> { <settings> }`. The first
defines `gcc13` as a gcc of version 13; the second defines `gcc13x` as
`gcc13` with another C++ driver. The settings are:

| Setting | Kinds | Meaning |
| --- | --- | --- |
| `version` | all | The version the machine's toolchain must have: equal to the version the driver reports, or a prefix of it that ends before a dot, so `"13"` matches 13 and 13.2.0 but not 130.1. |
| `cc`, `cxx` | gcc, clang | The C and C++ drivers, by path, instead of `gcc`/`g++` or `clang`/`clang++` on `PATH`. Without `cc`, the C driver is the one beside the C++ driver. |
| `cl` | msvc | The compiler driver, by path. |
| `clang_tidy` | gcc, clang | The clang-tidy that [`rule.cxx.tidy`](../reference/builtin-rules.md#rulecxxtidy) runs, by path, instead of the one in the directory of the C driver or on `PATH`. It isn't part of the toolchain's identity: changing it reruns only the checks. |
| `task` | gcc, clang, msvc, python, perl | The task whose `export toolchain` provides the toolchain; see [A toolchain from a task](#a-toolchain-from-a-task). It decides the drivers, so it can't go with `version`, `cc`, `cxx`, `cl` or `clang_tidy` (its export names that). |
| `target` | rust, zig | The Rust or Zig target triple its jobs build for, instead of the one of the configuration's `os` and `arch`; see [Rust programs](rust.md) and [Zig programs](zig.md). |
| `packages` | python | A requirements file with the packages pinned by their hashes, relative to the `*.rules` file; see [Python packages and pytest](python.md). |
| `packages` | dotnet | The NuGet packages the C# code uses directly, a list of `"<id>/<version>"`; see [C# and NuGet packages](dotnet.md). |
| `target_framework`, `lock`, `source` | dotnet | The target framework (`net8.0`), the lock file `jolt generate nuget.lock` writes, relative to the `*.rules` file, and the NuGet feed's service index; see [C# and NuGet packages](dotnet.md). |
| `modules` | perl | A file of pure-Perl CPAN distributions pinned by their hashes, relative to the `*.rules` file; see [Perl and CPAN modules](perl.md). |

- A definition's kind is that of the builtin toolchain it is ultimately
  based on; settings it doesn't set come from its base. `gcc13x` above is
  a gcc toolchain of version 13 with the C++ driver `/opt/gcc-13/bin/g++`.
- Without `cxx`, a toolchain with a version is looked for as `g++` on
  `PATH` and, if that one has another version, as `g++-13` (or
  `clang++-13`).
- If no toolchain of the machine matches, the build fails before it
  starts, with an error naming the toolchain, its version and the version
  found. With `jolt build --remote`, the scheduler chooses among the
  workers' toolchains of the definition's version instead.
- Errors name the definition and its file and line: an unknown base (with
  the toolchains there are), a cycle of bases, a name that is already
  builtin or defined, a setting other than those above or one that
  doesn't apply to the kind (a go toolchain sets only `version`, a rust
  toolchain and a zig toolchain `version` and `target`, a python toolchain `version`,
  `packages` and `task`, a perl toolchain `version`, `modules` and `task`, a
  dotnet toolchain `version`, `target_framework`, `packages`, `lock` and
  `source`), and an
  empty version.
- The toolchains an
  [included workspace](../reference/workspace.md#including-another-workspace)
  defines are its own: configurations of the workspace root name the
  root's.

Naming a toolchain by a definition doesn't change its identity (what
Jolt puts in fingerprints for it; see the next section): a build of
`gcc13` uses the same toolchain identity, and hits the same cache
entries, as the machine's gcc 13 named any other way.

## Toolchains installed on the machine

By default a configuration uses a toolchain installed on the machine that
runs the job. Two machines can have different compilers under the same
name, so Jolt doesn't trust the name: it computes the toolchain's
**identity** from what is installed, and that identity is part of every
compile and link fingerprint. It covers:

- the toolchain kind and version;
- the content of the driver and the programs it runs (such as `cc1plus`,
  `as` and `ld`);
- the files of its default include directories and of the sysroot;
- its C and C++ runtime files, those its minimal dynamic, shared and
  static links read;
- for clang, when `-stdlib=libc++` works with it, also libc++'s include
  directories and runtime files, whatever `-stdlib` a task uses.

Upgrading the compiler therefore rebuilds what it compiled; your checkout
path or user name never does.

Which assembler, linker and archiver belong to the toolchain is decided
by the toolchain, not by your shell. This concerns the `as` and `ld` that
a gcc or clang of the machine runs by name, and the archiver `ar` that
`cxx.archive` jobs run (and that CMake and Meson are given), each also
with the target as a prefix (`x86_64-linux-gnu-ar`). Jolt takes them
from:

- the toolchain's program directories, as `-print-search-dirs` reports
  them;
- its drivers' directories, both as named or found on `PATH` (`/usr/bin`
  for `/usr/bin/clang++`) and as their links resolve
  (`/usr/lib/llvm-21/bin`).

It never takes those of your shell's `PATH`. In a `nix-shell`, where `ld`
on `PATH` is Nix's wrapper script and `ar` Nix's, the machine's clang
still links with `/usr/bin/ld` and archives with `/usr/bin/ar`, and the
toolchain's identity is the same as outside it. Ubuntu's gcc, whose
target is `x86_64-linux-gnu`, archives with
`/usr/bin/x86_64-linux-gnu-ar`.

### msvc installed on Windows

On a Windows client or worker, the builtin toolchain `msvc` (and a
definition based on it without `task`) is Visual Studio's or the Build
Tools' msvc. You don't start Jolt from a developer command prompt: Jolt
finds the installations with the MSVC tools itself, by running
`%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe`. It
never runs a `vswhere.exe` on `PATH`, and never reads `INCLUDE`, `LIB` or
the prompt's other variables. What it finds, and how:

- Each installation's tools are those of the version its
  `VC\Auxiliary\Build\Microsoft.VCToolsVersion.default.txt` names:
  `cl.exe`, `link.exe` and `lib.exe` in
  `VC\Tools\MSVC\<version>\bin\Host<machine>\<target>` (`x64`, `x86` or
  `arm64` for `amd64`, `386` and `arm64`), its `include` directory and
  its `lib\<target>` directory.
- The Windows SDK is the newest under the Windows Kits root that the
  registry names (`KitsRoot10` of
  `HKLM\SOFTWARE\Microsoft\Windows Kits\Installed Roots`) whose
  `Include\<version>\um` has `windows.h`: its `ucrt`, `um`, `shared`,
  `winrt` and `cppwinrt` include directories, and its `ucrt` and `um`
  library directories for the target. Its `rc.exe` comes with it.
- Compiles get the MSVC and SDK include directories with `/I`, links the
  library directories with `/LIBPATH:`, on the command line.
- An installation's version is the one its `cl.exe` reports, such as
  `19.42.34436`. The builtin `msvc` is the newest installation; a
  definition's `version` picks the newest that matches it:

  ```jolt
  toolchain msvc2019 : msvc { version = "19.29" }
  ```

  A definition's `cl` picks the MSVC tools version whose `bin` directory
  holds that `cl.exe`, even if it isn't the installation's default: its
  `link.exe` and `lib.exe` beside it, that version's `include` and
  `lib\<target>` directories, and the Windows SDK as above; the
  toolchain's version is that `cl.exe`'s:

  ```jolt
  toolchain msvc1438 : msvc {
    cl = "C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC/14.38.33130/bin/Hostx64/x64/cl.exe"
  }
  ```

- The identity covers the version, `cl.exe`, `link.exe`, `lib.exe` and the
  DLLs beside them, and the files of the include and library directories,
  relative to each: every machine with the same installation and SDK has
  the same identity, wherever they are installed.
- No `vswhere.exe`, no installation (of the definition's version), no
  tools for the configuration's architecture (such as no
  `Hostx64\arm64` for `windows-arm64-msvc`), or no Windows SDK fails
  the build before any job runs, naming the toolchain and what is
  missing. Visual Studio's or the Build Tools' "Desktop development with
  C++" workload provides them; a [task](#a-toolchain-from-a-task) can
  provide an msvc toolchain instead, also on Linux and macOS, where no
  installed msvc is found.
- What Jolt finds is kept, in the local cache or a worker's cache
  directory, and the next build uses it without running `vswhere.exe` or
  any `cl.exe`, as for any toolchain. It finds it again when
  `vswhere.exe`, the Visual Studio Installer's instances
  (`%ProgramData%\Microsoft\VisualStudio\Packages\_Instances`, which it
  rewrites when it installs, updates or removes an installation), an
  installation's `Microsoft.VCToolsVersion.default.txt`, a `cl.exe`,
  `link.exe` or `lib.exe` it used, the registry's `KitsRoot10`, or the
  Windows Kits' `Include` and `Lib` directories (an SDK added or removed)
  changed; `jolt build --probe-toolchains` finds it again anyway.
- A [worker](../cluster-by-hand/workers.md) (a process that runs the jobs of remote
  builds) without a `toolchains` list reports, for each installation,
  one toolchain of kind `msvc` for each target architecture (`x64`, `x86`,
  `arm64`) it has tools for on the worker's architecture
  (`bin\Host<machine>\<target>` with `cl.exe`, `link.exe` and `lib.exe`):
  each with its version, its `cl.exe`, its target (as the triple
  `x86_64-pc-windows-msvc`, `i686-pc-windows-msvc` or
  `aarch64-pc-windows-msvc`) and its identity, which differ by target as
  their library directories do. On Windows the builtin configuration
  `host` uses the newest installation, or, if there is none, the `gcc`,
  then the `clang`, on `PATH`.

### Nix toolchains

Nix installs each package in a directory of its own below `/nix/store`
(a store path), and its compiler is a wrapper script that finds headers
and libraries through environment variables rather than in `/usr`. Jolt
identifies such a compiler by its store paths and those variables. When the C++ driver found on `PATH`
is a file in `/nix/store`, as in a `nix-shell` with Nix's cc-wrapper, the
toolchain is a **Nix toolchain**:

- Its store paths are the closures (as `nix-store --query --requisites`
  reports them) of its drivers, its archiver and every store path its Nix
  variables name. Every job of the configuration can read them, read-only;
  no other path of `/nix/store` is readable.
- Its Nix variables, those that cc-wrapper and bintools-wrapper read
  (`NIX_CFLAGS_COMPILE`, `NIX_LDFLAGS`, `NIX_HARDENING_ENABLE`, the
  `NIX_CC_WRAPPER_*` variables and so on), are passed into every job.
- Its identity is its kind, version, the names of its store paths and its
  Nix variables. Two machines in the same `nix-shell` compute the same
  fingerprints; a `shell.nix` that pins another library gives another
  identity and rebuilds.
- [System libraries](system-libraries.md) also resolve in the `-L`
  directories of `NIX_LDFLAGS`, so `syslib openssl` finds the shell's
  OpenSSL.

`nix-store` must be on `PATH`; if it isn't, the jobs fail with an error
saying so. With `jolt build --remote`, the client computes a Nix
toolchain's identity itself and its jobs run on workers with Nix (see
[Building in a Nix shell](../remote-builds.md#building-in-a-nix-shell)).

## A toolchain from a task

A configuration can use a toolchain that a task provides, such as an SDK
downloaded or unpacked by a job, instead of one installed on the machine.
Then no machine needs the compiler installed: the build fetches it like
any other dependency, and every machine uses exactly the same one.

It takes three pieces. First, a task that produces the toolchain's files
and describes them in a `toolchain` artifact (an artifact is what a task
publishes for other tasks; `export <name> { ... }` adds one, see
[Named artifacts and dependencies](../language/artifacts.md)):

```jolt
task arm_sdk {
  use rule.http.get
  http.url    = "https://downloads.example.com/arm-sdk-13.2.tar.gz"
  http.sha256 = "0000000000000000000000000000000000000000000000000000000000000000"
  http.strip  = 1
  export toolchain {
    kind    = "gcc"
    cc      = "tree/bin/aarch64-linux-gnu-gcc"
    cxx     = "tree/bin/aarch64-linux-gnu-g++"
    ar      = "tree/bin/aarch64-linux-gnu-ar"
    sysroot = "tree/aarch64-linux-gnu/libc"
  }
}
```

Here `rule.http.get` (see [Downloads](downloads.md)) downloads the SDK's
archive, checks it against the SHA-256 and unpacks it into a directory
`tree/`; `http.strip = 1` drops the leading directory of each of the archive's
entries. The `export toolchain` block says what kind of toolchain
the tree holds and where its programs and sysroot are in it.

Second, a toolchain definition in the rules directory, whose `task`
setting names that task. Third, a configuration that names the
toolchain:

```jolt
toolchain arm : gcc { task = arm_sdk }
```

```jolt
config linux-arm64-sdk {
  os        = "linux"
  arch      = "arm64"
  toolchain = "arm"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
```

(Replace the URL and the SHA-256 with your SDK's.) The `exec` block is
there because this SDK's compilers are programs for Linux on x86-64 that
build for 64-bit ARM. `jolt build app@linux-arm64-sdk` then downloads the
SDK and compiles and links `app` with it.

The fields of `export toolchain`:

- `kind` is `gcc`, `clang` or `msvc`.
- For gcc and clang the export names `cc`, `cxx` and `ar` (the C driver,
  the C++ driver and the archiver), and optionally `sysroot`; for msvc,
  `cl`, `link`, `lib`, `incpaths` and `libpaths`. A missing field is an
  error.
- Paths are relative to the outputs of the task's jobs, here the `tree/`
  that the download unpacks.

Some features run further programs of the toolchain, which the export
names only when you use the feature:

| Field | Kinds | Needed for | Without it |
| --- | --- | --- | --- |
| `gcov` | gcc | Code coverage. | A test job of a coverage configuration fails, naming the missing field. |
| `llvm_profdata`, `llvm_cov` | clang | Code coverage. | The same. |
| `clang_tidy` | gcc, clang | The clang-tidy that [`rule.cxx.tidy`](../reference/builtin-rules.md#rulecxxtidy) runs. | A task that uses that rule fails before any job runs. |
| `objcopy`; for a clang that targets macOS, `dsymutil` and `strip` | gcc, clang | The programs that [`cxx.split_debug`](../reference/builtin-rules.md#split-debug-information) runs. | A task that splits fails before any job runs, naming the toolchain, the program and the task. |
| `rc` | gcc, clang, msvc | The resource compiler (windres, llvm-rc or rc.exe), which compiles [Windows resources](../reference/builtin-rules.md#windows-resources). It is part of the toolchain's identity. | A task with resources fails before any job runs. |

How such a toolchain behaves:

- The kind of the toolchain definition, here gcc, must equal the export's
  `kind`.
- The toolchain task is built for the execution platform. Every compile,
  archive and link of the configuration waits for its `toolchain` artifact
  only, runs the drivers it names, with `--sysroot` if it names a sysroot,
  and can read it in its [sandbox](../rules/sandbox.md), the confinement
  in which a job reads only what it declares.
- The toolchain's identity is its kind and the fingerprints of the jobs
  that produce the artifact, so it is known without downloading anything.
  A new SDK tarball changes it and rebuilds. Any machine with the execution
  platform can run the jobs, with no compiler installed.
- A gcc or clang toolchain's [system libraries](system-libraries.md#with-a-toolchain-from-a-task),
  such as `syslib openssl { pkgconfig = "openssl" }`, are found in its
  artifact, its sysroot's libraries and pkg-config modules, and never on
  the machine.

### Running what the toolchain built

A program built with a gcc or clang toolchain from a task often needs the
toolchain's own shared libraries when it runs: its `libstdc++.so.6`, or a
library of its sysroot. The machine that runs it may have older ones, or
none. This matters when a job of the build runs such a program: a unit
test run by `rule.googletest.run`, or a
[tool](../rules/tools-and-hosts.md#tools), a program that a task builds
and a rule's jobs run. On Linux, a job whose command starts with such a
program gets the libraries from the toolchain artifact, with no
`LD_LIBRARY_PATH` in the recipe:

- The job also waits for the toolchain artifact and reads it.
- The program is started by the toolchain's own dynamic loader, if the
  sysroot has the loader the program names (`<sysroot>/lib64/ld-linux-x86-64.so.2`
  for a program that names `/lib64/ld-linux-x86-64.so.2`); otherwise by the
  loader it names on the machine.
- Its libraries are searched beside the program first, then in the
  toolchain's run-time library directories, then on the machine. Those
  directories are the ones `runtime_libpaths` names, and then the library
  directories the C++ driver reports (`-print-search-dirs`) that lie in the
  toolchain artifact:

  ```jolt
  export toolchain {
    kind             = "gcc"
    cc               = "tree/bin/gcc"
    cxx              = "tree/bin/g++"
    ar               = "tree/bin/ar"
    sysroot          = "tree/sysroot"
    runtime_libpaths = ["tree/opt/vendor/lib"]
  }
  ```

  A `runtime_libpaths` entry that isn't a directory of the artifact fails
  the job that runs the program. When the machine's loader starts the
  program, the reported directories inside the sysroot are left out, so
  that it never loads the sysroot's C library.
- This applies to that program only. Every other program of the job, and
  every program it starts, runs as before, and the job's environment is
  unchanged. The program sees its own path as `argv[0]`, but
  `/proc/self/exe` is the loader.
- Only the first word of a command gets this: a program that a shell or
  another program of the job starts runs with the machine's loader and
  libraries.
- The program's `bin` artifact is unchanged: the toolchain's libraries
  aren't copied beside it, so running it by hand needs them on the machine.

> TODO(docs): DSL-016's scenarios unpack the SDK with a job of a workspace
> rule; that `export toolchain` paths may point into the `tree/` of
> `rule.http.get`, as above, follows from "relative to the outputs of the
> task's jobs" but no scenario covers it.

### msvc from a task: clang-cl on Linux

An msvc toolchain from a task names its compiler, linker and librarian, and
the include and library directories of the msvc CRT and the Windows SDK,
which every compile and link passes on its command line (never through
`INCLUDE` or `LIB`).

Its programs needn't be Microsoft's. LLVM's clang-cl, lld-link and
llvm-lib stand in for `cl.exe`, `link.exe` and `lib.exe`, and run on
Linux. With them and the CRT and SDK that
[xwin](https://github.com/Jake-Shadle/xwin) downloads, a Linux machine
builds for Windows. Here the task lays out a directory of the workspace,
`files/`, which holds those programs and the CRT and SDK, as its `tree/`
with `rule.tree` (see [Staging and packaging](packaging.md)):

```jolt
task msvc_sdk {
  use rule.tree {
    files = { "." = "files" }
  }
  export toolchain {
    kind     = "msvc"
    cl       = "tree/bin/clang-cl"
    link     = "tree/bin/lld-link"
    lib      = "tree/bin/llvm-lib"
    incpaths = ["tree/VC/Tools/MSVC/14.44.17.14/include",
                "tree/Windows Kits/10/Include/10.0.22621/ucrt"]
    libpaths = ["tree/VC/Tools/MSVC/14.44.17.14/lib/x64",
                "tree/Windows Kits/10/Lib/10.0.22621/ucrt/x64",
                "tree/Windows Kits/10/Lib/10.0.22621/um/x64"]
  }
}
```

```jolt
toolchain winsdk : msvc { task = msvc_sdk }
```

```jolt
config windows-amd64-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "winsdk"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
```

As in the gcc example, the definition names the task, and the
configuration names the definition and the execution platform the
programs run on.

LLVM's programs don't take every option of Microsoft's, in particular
those that keep a machine's paths out of the results. You don't configure
this: the job that runs a program asks it what it is, and passes what it
understands.

- A `cl` that reports itself as clang (clang-cl):
    - maps paths with `/clang:-ffile-prefix-map` instead of `/pathmap`;
    - gets the include directories with `/imsvc` instead of `/I`, so that
      the CRT's and the SDK's headers are system headers;
    - gets `/clang:-gno-codeview-command-line` and
      `/clang:-object-file-name=` with the object's fixed path, so that
      its debug information doesn't record the job's paths.
- llvm-lib gets no `/Brepro`.
- lld-link, instead of `/pathmap`, gets `/pdbsourcepath:` with the fixed
  path of the link's directory (`/jolt/ws/<task directory>`) and
  `/pdbaltpath:%_PDB%`, so that the executable and its PDB don't record
  the link's real directory.

The commands that `jolt inspect -vv` shows have these options as
placeholders, such as `${toolchain.pathmap}`. The task's own `incpaths`
keep `/I`.

Like a gcc or clang toolchain from a task, its jobs run on workers with
`jolt build --remote` (or `-rr`): the job carries the export's `cl`,
`link`, `lib`, `incpaths` and `libpaths`, and the worker stages the
toolchain task's artifact and runs the programs from there.

> TODO(docs): A job that runs a command in the execution configuration of a Windows
> msvc configuration, such as one that unpacks the SDK with tar, fails
> on Linux, where the builtin msvc can't be found; `rule.tree` and
> `rule.http.get` run no command.

## Environment variables from a task

Jobs don't inherit your shell's environment: a job's environment holds
only what the sandbox sets and the variables its task asks for, so that
every variable that can influence a result is part of the job's
fingerprint (see [No hidden inputs](../language/hermetic.md)). Some tools need
variables to work, though, such as an SDK whose programs must be on
`PATH`. The task that provides such a tool can give the variables to the
jobs of every task that requires it, directly or through others (except
through a private dependency, a `requires` entry marked `private`), with
`export env`:

```jolt
task poky_sdk {
  use rule.http.get
  http.url    = "https://downloads.example.com/poky-sdk.tar.gz"
  http.sha256 = "0000000000000000000000000000000000000000000000000000000000000000"
  export env {
    PATH                  += ["${root}/tree/bin"]
    PKG_CONFIG_SYSROOT_DIR = "${root}/tree/sysroots/cortexa53-poky-linux"
  }
}
```

A task that requires `poky_sdk` runs its jobs with the SDK's `bin`
directory first on `PATH` and with `PKG_CONFIG_SYSROOT_DIR` set.

- `NAME = "value"` sets a variable; `LIST += [...]` adds entries, joined
  with the OS's path separator and placed before the variable's other
  value. Entries of earlier dependencies come first, and all exported
  `PATH` entries come before the `PATH` the sandbox sets.
- `${root}` is the directory where the outputs of all the exporting task's
  jobs are staged together, filled in on the machine that runs the job.
- Two dependencies that set one variable with `=` to different values are
  an error naming both. Exporting a variable the sandbox sets itself
  (`HOME`, `TMPDIR`, `LANG`, `TZ`, `USER`, ...) or setting `PATH` with `=`
  is an error.
- The variables are part of the exporting task's artifact, so changing
  them rebuilds the jobs that get them.

The variables that a configuration's toolchain task exports apply to every
job of every task in that configuration, without a `requires` entry.

Next: [CMake projects](cmake.md).
