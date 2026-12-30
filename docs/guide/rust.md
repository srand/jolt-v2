# Rust programs

Jolt builds Rust programs with the builtin rule `rule.rust.executable` and
runs Rust tests with `rule.rust.test`. Both run the real `cargo build` and
`cargo test`, with the rust toolchain that the configuration names. Read
this page when your workspace holds a Cargo package or a Cargo workspace,
a directory with `Cargo.toml` and `Cargo.lock`, that you want built and
tested as part of the Jolt build.

Two things differ from running `cargo` yourself:

- **Jolt fetches the crates.** The crates of `Cargo.lock` are downloaded
  by Jolt itself and checked against their checksums. `cargo build` and
  `cargo test` then run with the network off.
- **The results are cached.** A build or a test run whose inputs didn't
  change isn't run again, on your machine or on anyone's who shares the
  cache.

The page uses these terms, which the tutorial introduces:

- A **task** is a named unit of work in a `jolt.build` file (a recipe). It
  applies a **rule**, reusable build logic such as `rule.rust.executable`,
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
  **toolchains**, the compilers its jobs run
  ([Configurations and toolchains](configurations.md)).

"Workspace" has two meanings on this page. The Jolt workspace is the
directory tree with `jolt.workspace` at its root. A Cargo workspace is
what `Cargo.toml` describes. Where the text says "the workspace" about
cargo's files, it means the Cargo workspace, the directory the param
`workspace` names.

Example: `examples/rust` in the Jolt repository builds a Rust program for musl and runs its tests.

## A rust toolchain in the configuration

Rust rules need a rust toolchain, so the configuration must name one. Its
`toolchain` attribute becomes a list: the rust toolchain goes next to the
C/C++ one. You can name the builtin toolchain `rust`, or define one that
requires a version, builds for a Rust target triple of your choice, or
both. A definition goes in a `*.rules` file of the workspace's rules
directory, the directory that `jolt.workspace` names with `rules`:

```jolt
# rules/toolchains.rules
toolchain rust199 : rust { version = "1.99" }
toolchain rust-musl : rust { target = "x86_64-unknown-linux-musl" }
```

```jolt
# jolt.workspace
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "rust"]
}
```

The first block defines two toolchains based on the builtin `rust`:
`rust199` must be of version 1.99, and `rust-musl` builds for the musl
target. The configuration `linux-amd64` names the builtin `rust` itself,
after the C/C++ toolchain `gcc`.

On macOS, name `clang` there, Apple's compiler, and not `gcc`. The C/C++
toolchain links the Rust program, and GCC tells Apple's linker to leave out
the tables that Rust needs to unwind the stack. A program that GCC linked
runs, but its first panic ends it with `failed to initiate panic`, even
where the program would catch the panic. In `cargo test`, a test that fails
then ends the whole run, and the report doesn't name it.

Jolt finds the toolchain on the machine:

- It is the `rustc` and `cargo` on `PATH`. In a workspace with a
  [Nix shell](configurations.md), it is those on the shell's `PATH`.
- Its `rustdoc` is the one beside `rustc`: in the directory of `rustc`
  once its symbolic links are followed.
- `rustc -vV` gives its version and its host triple, the platform that
  `rustc` itself runs on. `rustc --print sysroot` gives its sysroot, the
  directory with its standard libraries.
- When `rustc` or `cargo` on `PATH` is a proxy of rustup, Jolt runs the
  sysroot's own programs instead. rustup therefore selects the toolchain
  once, outside the job, and not again inside it.

When the definition has a version and the machine's rust has another, the
build fails before it starts.

### The target

Without `target` in the definition, the target follows the configuration's
`os` and `arch`:

| `os` | `arch` | Target |
| --- | --- | --- |
| `linux` | `amd64`, `arm64` | `x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu` |
| `macos` | `amd64`, `arm64` | `x86_64-apple-darwin`, `aarch64-apple-darwin` |
| `windows` | `amd64`, `arm64` | `x86_64-pc-windows-msvc`, `aarch64-pc-windows-msvc` |

The toolchain must have the target's standard library. One without it (no
`lib/rustlib/<target>/lib` in its sysroot) fails the job, with an error
naming the toolchain and the target.

### The toolchain's identity

The toolchain has an **identity**, which the fingerprint of every Rust job
covers together with the target, so that a job runs again when the
toolchain changes. The identity is:

- its version and its host triple;
- the content of every file under the sysroot, and of `cargo` and
  `rustdoc` when they are outside the sysroot. Jolt hashes the files once,
  and again only when one of them changes.

For a rust from the Nix store, the identity is the names of the store
paths of `rustc`, `rustdoc` and `cargo` instead of the files' content.

In the sandbox, a Rust job may read its sysroot.

A `rustc` installed by a Linux distribution's package manager is a
special case. `/usr/bin/rustc` has the sysroot `/usr`, and identifying it
by all of `/usr` would build every Rust job again after any package
upgrade. Its identity covers only:

- `rustc`, `rustdoc` and `cargo`;
- every file under `/usr/lib/rustlib/`;
- the toolchain's shared libraries that `rustc` loads:
  `librustc_driver-*.so` and the standard library's `libstd-*.so`;
- the shared libraries that `rustc` and `librustc_driver` name as needed
  in their ELF headers (`DT_NEEDED`), where the dynamic loader finds them,
  such as Debian's separately packaged `libLLVM`.

So an unrelated package upgrade doesn't build every Rust job again, while
an upgrade of what `rustc` runs with does. A Rust job then reads
`/usr/lib/rustlib/` and those programs and libraries in the sandbox, not
the rest of `/usr`.

### The linker

Rust programs link with a C linker, so the C/C++ toolchain of the
configuration matters to a Rust build too. If the configuration names a
C/C++ toolchain, a Rust job runs with it as the target's linker
(`CARGO_TARGET_<TARGET>_LINKER`), whether or not the task sets `rust.cc`.
The job's fingerprint then covers that toolchain's identity as well.

Name a C/C++ toolchain that links for the Rust target: a glibc gcc for
`x86_64-unknown-linux-gnu`, and a gcc for musl, or any gcc, for
`x86_64-unknown-linux-musl`.

### Cross-compiling

A Rust build compiles two kinds of code. The program is built for the
target. Build scripts (`build.rs`) and procedural macros are host code:
cargo builds them for `rustc`'s host triple, and they run on the machine
that runs the job. When target and host differ, the two kinds need
different linkers.

A job **cross-compiles** when its target isn't the host triple of the
`rustc` of its execution platform, the OS and architecture that the
configuration's jobs run on. Which `rustc` that is depends on where the
job runs:

- In a local build, it is the `rustc` the job runs.
- With `jolt build --remote`, which runs the jobs on the workers of a
  build cluster ([Remote builds](../remote-builds.md)), it is the rust
  toolchain that the scheduler chose among the workers of that platform,
  as they report it. The `rustc` of your machine, if it has one, doesn't
  matter.

When a job cross-compiles, Jolt gives cargo two linkers:

- The program is linked with the configuration's C/C++ toolchain.
- The build scripts and procedural macros are linked with the C driver of
  the C/C++ toolchain of `host`, as cargo's linker for the host triple.
  `host` is a builtin configuration that describes the machine itself:
  its OS, its architecture and its C/C++ toolchain
  ([Choosing a configuration](configurations.md#choosing-a-configuration)).

The job's fingerprint covers both toolchains' identities.

This configuration builds for arm64 on amd64 machines (`exec` sets the
execution platform). `gcc-aarch64` links the program, and `host`'s
toolchain links the build scripts:

```jolt
config linux-arm64 {
  os        = "linux"
  arch      = "arm64"
  toolchain = ["gcc-aarch64", "rust"]   # gcc-aarch64 links the program
  exec { os = "linux"  arch = "amd64" }
}
```

`host`'s toolchain is the one that `cc` on `PATH` belongs to, unless
`jolt.workspace` names one with `host_toolchain`. It must build for
`rustc`'s host triple. Jolt checks this by comparing the toolchain's
target, the `Target` line of `gcc -v` or `clang -v`, with the host
triple, whatever their vendors: `x86_64-linux-gnu` matches
`x86_64-unknown-linux-gnu`, and `x86_64-unknown-linux-musl` doesn't. If
they don't match, the build fails before the job runs, with an error
naming the job, the toolchain, its target and the host triple.

A musl target built by a `rustc` that itself runs on glibc is such a
case, and a common one. The configuration's gcc for musl links the
program. The build scripts link with the glibc standard library, so a
glibc gcc must link them, and `host_toolchain` names it:

```jolt
# jolt.workspace
workspace {
  host_toolchain = "gcc-gnu"
  rules          = "rules"
}

config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "rust-musl"]   # gcc targets musl
}
```

```jolt
# rules/toolchains.rules
toolchain rust-musl : rust { target = "x86_64-unknown-linux-musl" }
toolchain gcc-gnu : gcc {
  cc  = "x86_64-unknown-linux-gnu-gcc"
  cxx = "x86_64-unknown-linux-gnu-g++"
}
```

Here `gcc-gnu` is a gcc toolchain whose drivers are the glibc compilers
of those names on `PATH`. The workspace block makes it `host`'s
toolchain, and the configuration keeps the musl `gcc` for the program.

Three more cases:

- **With `--remote`.** `host`'s toolchain is the one for the job's
  execution platform: a toolchain of the same kind and version as
  `host`'s that the workers of that platform report, with the target they
  report for it, not your machine's.
- **The target is the host triple.** The job doesn't cross-compile, and
  the configuration's toolchain links everything.
- **Inside an image.** In a configuration with `root`, whose jobs run
  with a container image's file system
  ([Running jobs inside an image](containers.md#running-jobs-inside-an-image)),
  the image's own toolchain links. The configuration's C/C++ toolchain,
  found in the image, links the program. When cross-compiling, `cc` on
  the image's `PATH`, cargo's default, links the build scripts. The
  toolchain of `host` doesn't apply there. The image's digest, which the
  job's fingerprint covers, stands for its `cc`.

## Building a program

```jolt
# tool/jolt.build
task tool {
  use rule.rust.executable
}
```

This recipe is in the directory of the Cargo package: `tool/Cargo.toml`
declares the package (or a Cargo workspace), and `tool/Cargo.lock` locks
its crates. `jolt build tool` builds the program.

The rule gives the task two jobs:

- `rust.crates` fetches the crates that `Cargo.lock` locks. See
  [Crates](#crates) below.
- `rust.build` runs `cargo build --offline --locked --release --target
  <target> --bin <bin>`. For another profile it passes `--profile
  <profile>`, and `-p <package>` and `--features` when those params are
  set. Its environment:
    - `CARGO_HOME` and `CARGO_TARGET_DIR` are in the job's temp directory.
    - The fetched crates are a source replacement for crates.io, so cargo
      takes every crate from them.
    - `RUSTFLAGS` holds `--remap-path-prefix`, so that paths of the job's
      staging directory don't reach the binary.
    - `RUSTDOC` is set to the toolchain's `rustdoc`.

What the task publishes:

- The binary is the program of the task's `bin` artifact, one of the
  task's named artifacts
  ([Named artifacts and dependencies](../language/artifacts.md)). Other
  tasks can therefore run it as a tool
  ([Tools and host programs](../rules/tools-and-hosts.md)).
- With `cc = true`, the shared libraries that the program links, those of
  the task's dependencies, are in its `lib` artifact, directly in its
  root. The program is linked with the rpath `$ORIGIN/../lib`
  (`@loader_path/../lib` on macOS). It therefore finds them when it runs
  from `.jolt/out/<config>/<task>/bin/`, where Jolt places the artifact,
  and also when you copy `bin` and `lib` to two sibling directories such
  as `/usr/bin` and `/usr/lib`. On Windows the libraries are beside the
  program in `bin`.
- The `lib` artifact is always published, and is empty when the program
  needs no library from it. A task that reads another task's `lib`
  artifact therefore works in every configuration.
- The test programs of `rule.rust.test` find the shared libraries where
  their job has them staged.

### The job's inputs

`rust.build` declares these files as its inputs, and its fingerprint
covers their content:

- `Cargo.toml` and `Cargo.lock` of the Cargo workspace;
- every file below the directories of its packages: the root package, the
  `[workspace]` members (glob patterns, without those of `exclude`) and
  the path dependencies inside the workspace directory.

Files below `target/`, cargo's own output directory, aren't inputs.

Build scripts (`build.rs`) and procedural macros run inside the job's
sandbox, without network.

The Cargo workspace's `.cargo/config.toml`, if it has one, is an input of
every job that runs cargo. The job passes it to cargo with
`--config <path>`, so settings such as `[env]` or `[profile]` apply. No
other cargo configuration is read: not your `~/.cargo/config.toml`, nor
that of a directory above the workspace.

### The params of rule.rust.executable

You set a param in one of two places. In the rule's use block, you write
its short name (`features = [...]`), and the value applies to that use
only. In the task body, outside the use block, you write its task-scope
address (`rust.features = [...]`), and the value applies to every Rust
rule the task uses. [How values reach rules](../language/data-flow.md)
explains the difference.

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `workspace` | `rust.workspace` | `path` | `"."` | The directory of the Cargo workspace: `Cargo.toml` and `Cargo.lock`; a directory of the workspace, not one a job produces. |
| `package` | `rust.package` | `string` | `""` | The package to build when the workspace has several. |
| `bin` | `rust.bin` | `string` | the package's single binary | The binary target. |
| `features` | `rust.features` | `list<string>` | `[]` | `cargo build --features`. |
| `profile` | `rust.profile` | `string` | `"release"` | The cargo profile. |
| `generated` | `rust.generated` | `list<path>` | `[]` | A directory of generated sources (at most one), such as the `dir` of [`rule.protobuf.rust`](protobuf.md#rust) (`generated = [pb.dir]`): read-only to the job, named by `JOLT_GENERATED_DIR` in cargo's environment, its files in the job's fingerprint. |
| `cc` | `rust.cc` | `bool` | `false` | Build scripts compile C/C++ against the task's dependencies. |

`workspace` is relative to the recipe's directory, so a recipe above the
package names it: `rust.workspace = "wordcount"` for a package in
`wordcount/`.

Without `bin`, the package's binaries are its `[[bin]]` targets and,
unless `autobins = false`, `src/main.rs` and the files of `src/bin/`. A
package with more than one binary needs `bin`.

### C and C++ in build scripts

Some crates compile C or C++ in their build script, usually with the `cc`
crate, and link the result into the program. Such a build script needs a
C compiler, and often the headers and libraries of other tasks. With
`rust.cc = true`, `cargo build` also runs with:

- `CC`, `CXX` and `AR` of the configuration's C/C++ toolchain;
- `CFLAGS` and `CXXFLAGS` with `-I` and `-D` of the `headers` artifacts of
  the task's dependencies, the tasks its `requires` lists;
- `RUSTFLAGS` with `-L` for the directories of those dependencies'
  archives and shared libraries, and with the libraries themselves, their
  libs and the system libraries the task sees as link arguments
  (`-C link-arg=`). The linker gets these after the native libraries of
  the crates and their build scripts.

So a build script that compiles C with the `cc` crate builds against the
dependencies' headers, and its library links with theirs. In this task,
`crc` is a C/C++ library task that exports its headers:

```jolt
task tool {
  requires = [crc]   # rule.cxx.library, exporting its headers
  use rule.rust.executable
  rust.cc = true
}
```

A configuration without a C/C++ toolchain can't build with `cc`.

## Testing

`rule.rust.test` runs the tests as a job, so that a passing test run is
cached like a build.

```jolt
task tool.test {
  param filter: string = ""
  param parallel: bool = false
  use rule.rust.test { filter = filter  parallel = parallel }
}
```

The task declares two params of its own, `filter` and `parallel`, and
passes them to the rule's params of the same names. A task's params can
be bound on the command line, so this lets you choose tests per build:
`jolt build tool.test:filter=counts` runs only the tests whose name has
"counts".

By default one `rust.test` job runs `cargo test --offline --locked
--workspace --no-fail-fast` for the whole Cargo workspace, or with `-p
<package>` when `package` is set. The filter goes after `--`. Jolt converts the
output of libtest, Rust's test harness, into `tool.test.xml` in the task's
`report` artifact, a JUnit XML report like `rule.googletest.run`'s:

- Each `test <name> ... ok`, `FAILED` or `ignored` line is a test case of
  its package, named `<crate>::<name>`.
- A failed test's section of the output is its failure message.
- Documentation tests keep libtest's name, which names their source. They
  run with the `rustdoc` beside `rustc`, which has the target's standard
  library, not another `rustdoc` on `PATH`.
- A test binary with a custom harness (`harness = false`) is one test case
  named after the binary.

With `parallel = true` (`jolt build tool.test:parallel=true`), the
packages are tested in separate jobs:

1. A `rust.list` job lists the Cargo workspace's packages (`cargo
   metadata`) and creates one `rust.test` job per package with tests,
   named by the package.
2. Each `rust.test` job's inputs are the files of its package and of the
   workspace packages it depends on, and every `Cargo.toml`. The other
   packages' files are staged, because cargo loads the whole workspace,
   but they count only by their paths, not by their content. A passing
   package whose files didn't change is therefore found in the cache when
   you edit another package.
3. A `rust.report` job merges their reports.

A failed test fails its job. The job's line is followed by `cargo test`'s
output, and the build's error names the task, the package and the tests:

```text
tool.test@linux-amd64 rust.test parse: cargo test failed: parse: parse::tests::escape
```

The params of `rule.rust.test`:

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `workspace` | `rust.workspace` | `path` | `"."` | As for `rule.rust.executable`. |
| `package` | `rust.package` | `string` | `""` | The package to test; every package of the workspace by default. |
| `filter` | `rust.filter` | `string` | `""` | libtest's test name filter. |
| `features` | `rust.features` | `list<string>` | `[]` | `cargo test --features`. |
| `profile` | `rust.profile` | `string` | `"test"` | The cargo profile. |
| `parallel` | `rust.parallel` | `bool` | `false` | One job per package. |
| `generated` | `rust.generated` | `list<path>` | `[]` | As for `rule.rust.executable`. |
| `cc` | `rust.cc` | `bool` | `false` | As for `rule.rust.executable`. |
| `coverage` | `rust.coverage` | `bool` | `false` | Instrument the tests with `-C instrument-coverage` and publish a `coverage` artifact; needs the toolchain's `llvm-tools` component. Usually set by a configuration's preset. See [Code coverage](../reference/builtin-rules.md#code-coverage). |
| `exclude` | `coverage.exclude` | `list<string>` | `[]` | Glob patterns, relative to the workspace root, of files the coverage report leaves out. |

### What the rules provide

A task can assign a use line to a name, as in
`exe = use rule.rust.executable`. The name is then the rule's **result**,
whose fields are the values the rule provides to the use lines after it
in the same task ([How values reach rules](../language/data-flow.md)).
The Rust rules provide:

- both rules: `cache`, the directory of the crates;
- `rule.rust.executable`: also `program`, the program;
- `rule.rust.test`: also `report`, the path of `<task>.xml`.

## Crates

Every task that uses a Rust rule gets a `rust.crates` job, which makes the
crates available without giving `cargo` network access.

The job reads `Cargo.lock`. For every package whose source is crates.io,
it:

1. fetches the `.crate` file from
   `https://static.crates.io/crates/<name>/<name>-<version>.crate`;
2. checks it against its checksum in `Cargo.lock`;
3. unpacks it in the layout of `cargo vendor`, with its
   `.cargo-checksum.json`.

Jolt performs the job itself: the job runs no command, and no job gets
network access.

The job publishes the `crates` artifact, whose `dir` is the vendored
crates. It is found in the cache, local or shared, while `Cargo.lock`
doesn't change, so the crates are normally fetched once.

The job fails, publishing nothing and naming the package and its version,
when:

- a crate doesn't match its checksum (the error has both checksums);
- crates.io can't be reached or answers with an error;
- `Cargo.lock` doesn't exist, or a package has no checksum.

Packages from git repositories, alternative registries and path
dependencies outside the workspace directory aren't supported: each is an
error naming the package and `Cargo.lock`.
