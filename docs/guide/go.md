# Go programs

Jolt builds Go programs with the builtin rule `rule.go.executable` and runs
Go tests with `rule.go.test`. Both run the real `go build` and `go test`,
with the go toolchain that the configuration names. Read this page when
your workspace holds a Go module, a directory with a `go.mod`, that you
want built and tested as part of the Jolt build.

Two things differ from running `go` yourself:

- **Jolt fetches the modules.** The modules of `go.mod` are downloaded by
  Jolt itself and checked against `go.sum`. `go build` and `go test` then
  run with the network off.
- **The results are cached.** A build or a test run whose inputs didn't
  change isn't run again, on your machine or on anyone's who shares the
  cache.

The page uses these terms, which the tutorial introduces:

- A **task** is a named unit of work in a `jolt.build` file (a recipe). It
  applies a **rule**, reusable build logic such as `rule.go.executable`,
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

Example: `examples/go` in the Jolt repository builds a Go program and runs its tests.

## A go toolchain in the configuration

Go rules need a go toolchain, so the configuration must name one. Its
`toolchain` attribute becomes a list: the go toolchain goes next to the
C/C++ one. You can name the builtin toolchain `go`, which accepts any
version, or define a toolchain that requires a version. A definition goes
in a `*.rules` file of the workspace's rules directory, the directory that
`jolt.workspace` names with `rules`:

```jolt
# rules/toolchains.rules
toolchain go123 : go { version = "1.23" }
```

```jolt
# jolt.workspace
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "go123"]
}
```

The first block defines `go123` as the builtin `go` with one more
demand: its version must be 1.23. The second names it in the configuration
`linux-amd64`, after the C/C++ toolchain `gcc`.

Jolt finds the toolchain on the machine:

- It is the `go` on `PATH`, with its symbolic links followed. In a
  workspace with a [Nix shell](configurations.md), it is the `go` on the
  shell's `PATH`.
- Its `GOROOT` and version are what `go env GOROOT` and `go env GOVERSION`
  print.

When the definition has a version and the machine's go has another, the
build fails before it starts:

```text
the configuration "linux-amd64" names the toolchain "go123" of version 1.23, but this machine has no go of that version: /usr/lib/go-1.22/bin/go is version 1.22.5
```

The toolchain has an **identity**, which the fingerprint of every Go job
covers, so that a job runs again when the toolchain changes. The identity
is the toolchain's version and the content of every file under `GOROOT`.
Jolt hashes those files once, and again only when one of them changes. For
a go from the Nix store, the identity is the names of its store paths
instead of the files' content.

In the sandbox, a Go job may read its `GOROOT`.

## Building a program

```jolt
# svc/jolt.build
task svc {
  use rule.go.executable
}
```

This recipe is in the directory of the Go module: `svc/go.mod` declares
the module, and `svc/go.sum` pins the modules it depends on. A module
without dependencies needs an empty `go.sum`. `jolt build svc` builds the
program.

The rule gives the task two jobs of its own:

- `go.modules` fetches the modules that `go.sum` lists. See
  [Modules](#modules) below.
- `go.build` runs `go build -trimpath -buildvcs=false`, with this
  environment:
    - `GOOS` and `GOARCH` come from the configuration's `os` and `arch`
      (`macos` is `darwin`).
    - `CGO_ENABLED=0`, unless the task builds with [cgo](#cgo).
    - `GOCACHE` is in the job's temp directory. The job reads
      [the Go build caches](#the-go-build-caches) described below.
    - `GOMODCACHE` is the module cache that `go.modules` fetched, with
      `GOFLAGS=-mod=mod`, `GOPROXY=off` and `GOSUMDB=off`, so go takes
      every module from it and asks no server.

What the task publishes:

- The program is named after the package's directory: `svc` here, or
  `server` for `package = "./cmd/server"`. It is the program of the task's
  `bin` artifact, one of the task's named artifacts
  ([Named artifacts and dependencies](../language/artifacts.md)). Other
  tasks can therefore run it as a tool
  ([Tools and host programs](../rules/tools-and-hosts.md)).
- With `cgo = true`, the shared libraries that the program links, those of
  the task's dependencies, are in its `lib` artifact, directly in its
  root. The program is linked with the rpath `$ORIGIN/../lib`
  (`@loader_path/../lib` on macOS) in `CGO_LDFLAGS`. It therefore finds
  them when it runs from `.jolt/out/<config>/<task>/bin/`, where Jolt
  places the artifact, and also when you copy `bin` and `lib` to two
  sibling directories such as `/usr/bin` and `/usr/lib`. On Windows the
  libraries are beside the program in `bin`.
- The `lib` artifact is always published, and is empty when the program
  needs no library from it. A task that reads another task's `lib`
  artifact therefore works in every configuration.
- The test programs of `rule.go.test` find the shared libraries where
  their job has them staged.

### Which files rebuild the program

`go.build` declares only `go.mod` and `go.sum` as inputs. Every other file
below the module is a **candidate**: the job can read it, but at first it
counts in the fingerprint only by its path, not by its content.

After `go build` succeeds, the job asks `go list -deps` which files of
the module's packages the build read, and records them in a depfile.
These are the packages' Go, cgo, C, header, assembly, `.syso`, embedded
and ignored Go files. The
fingerprint then covers exactly those files by content. The effect:

- Editing a `README.md`, or any file that no package reads, doesn't build
  the program again.
- Editing a file that `//go:embed` names does.
- Adding or removing a file below the module changes the paths of the
  candidates, and builds again.

One exception: C++ files of cgo packages (and Objective-C, Fortran and
SWIG files) aren't among the files the depfile names. They are staged, but
editing one alone doesn't build the program again. Change a file the
depfile names, or the build's params, to rebuild.

### The Go build caches

Without help, every `go.build` and `go.test` job would compile the
standard library and every dependency again, because each job starts with
an empty `GOCACHE`. Jolt adds two jobs that compile them once, and
`go.build` and `go.test` read the caches those jobs publish. Editing the
module's own files then compiles only the module's own packages, and
`go test` vets only its own packages too.

How a job reads the two caches depends on the go version:

- With go 1.24 or later, the job runs go with `GOCACHEPROG` set to Jolt's
  Go helper (`jolt-go cacheprog`). The helper answers go's lookups from
  the two caches in place, read-only, and then from the job's own
  `GOCACHE` in its temp directory, where it keeps everything go writes.
  Nothing reaches the caches, and nothing is copied.
- With an older go, the job's `GOCACHE` starts as a copy of both caches.
  The files are cloned where the file system can, and never hard-linked,
  since go writes to its cache.

The two jobs:

- `go.stdcache` runs `go build std`, which compiles the standard library,
  with the job's toolchain, `GOOS`, `GOARCH`, tags, cgo, race and
  `-trimpath`.
    - Its fingerprint holds those settings and the toolchain's identity
      (with cgo, the C toolchain's too), and nothing of a module. Every Go
      task of the build with the same settings therefore shares one
      `go.stdcache` job, shown as `go@<config> go.stdcache`, and its
      cached artifact.
    - It asks for all the machine's CPUs, which `-j` and the machine's
      limit cap, and compiles that many packages at once (`go build -p`).
    - It also runs the `go vet` that `go test` runs by default, over every
      package of the standard library that another module can import
      (none below `internal/` or `vendor/`). It does so by running
      `go test` on a generated package that imports them. Its cache then
      holds the vet results that `go test` needs of them. The results of
      `go vet std` are kept apart, and `go test` doesn't use them.
- `go.depcache` compiles the dependencies. It starts from a copy of the
  `go.stdcache` cache and runs `go build` for the packages of each module
  whose `.zip` the `go.modules` job fetched, leaving out those that don't
  build for the configuration. It runs `go test`'s vet of the packages the
  module can import in the same way, and publishes the cache entries it
  added.
    - Its fingerprint holds the fingerprints of the `go.stdcache` and
      `go.modules` jobs, so editing the module's own files doesn't run it
      again.
    - A module whose `go.sum` lists no such module gets no `go.depcache`
      job.

The packages of a dependency module that use cgo are compiled again by
`go.build` when the task's dependencies give cgo flags of their own:
`CGO_CFLAGS` and `CGO_LDFLAGS` are part of what go caches them by.

### The params of rule.go.executable

You set a param in one of two places. In the rule's use block, you write
its short name (`tags = [...]`), and the value applies to that use only.
In the task body, outside the use block, you write its task-scope address
(`go.tags = [...]`), and the value applies to every Go rule the task
uses. [How values reach rules](../language/data-flow.md) explains the
difference.

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `module` | `go.module` | `path` | `"."` | The directory that holds `go.mod`: a directory of the workspace, not one a job produces. |
| `package` | `go.package` | `string` | `"."` | The main package, relative to `module`. |
| `name` | `go.name` | `string` | the package's directory | The program's name. |
| `tags` | `go.tags` | `list<string>` | `[]` | `go build -tags`. |
| `ldflags` | `go.ldflags` | `list<string>` | `[]` | `go build -ldflags`, one flag per element. |
| `sources` | `go.sources` | `list<path>` | `[]` | Generated Go files, by their paths below the module, added to their packages through `-overlay`. |
| `cgo` | `go.cgo` | `bool` | `false` | Build with cgo. |
| `race` | `go.race` | `bool` | `false` | `go build -race`, with cgo whatever `cgo` is; see [The race detector](#the-race-detector). |

`module` is relative to the recipe's directory, so a recipe above the
module names it: `go.module = "greeter"` for a module in `greeter/`. `sources` is how generated code, such as the output of
[`rule.protobuf.go`](protobuf.md#go), reaches the build.

This task sets two params in the use block: a build tag, and a linker
flag that sets the variable `main.version`.

```jolt
task svc {
  use rule.go.executable {
    tags    = ["netgo"]
    ldflags = ["-X", "main.version=1.0"]
  }
}
```

### cgo

cgo lets Go code call C. A cgo build needs a C compiler, and the headers
and libraries of the C code it calls. With `go.cgo = true`, `go build`
runs with:

- `CGO_ENABLED=1`;
- `CC` and `CXX` of the configuration's C/C++ toolchain;
- `CGO_CFLAGS` with `-I` and `-D` of the `headers` artifacts of the task's
  dependencies, the tasks its `requires` lists;
- `CGO_LDFLAGS` with those dependencies' archives, shared libraries and
  libs, and the system libraries the task sees.

In this task, `crc` is a C/C++ library task that exports its headers. The
Go code of `svc` includes them and links the library:

```jolt
task svc {
  requires = [crc]   # rule.cxx.library, exporting its headers
  use rule.go.executable
  go.cgo = true
}
```

A configuration without a C/C++ toolchain can't build with cgo.

### The race detector

Go's race detector finds data races while a program or its tests run.
With `go.race = true`, `go build` and `go test` get `-race`. The race
detector needs cgo, so they also run with cgo as `go.cgo = true`
describes, whatever `go.cgo` is.

You seldom set it task by task. The builtin preset `preset.go.race` sets
it, and a configuration can apply a preset to all of its tasks. A
**preset** is a named group of values ([Presets](../language/presets.md)).
This configuration builds every Go program and runs every Go test of its
tasks with the race detector:

```jolt
config race {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "go"]
  use preset.go.race
}
```

`jolt build svc.test@race` then runs the tests of `svc.test` in that
configuration.

`race` is an error, naming the task, `race` and the configuration, in two
cases:

- The configuration has no C/C++ toolchain.
- Go's race detector doesn't support the platform. It supports
  linux/amd64, linux/arm64, macos/amd64, macos/arm64 and windows/amd64.

The C/C++ toolchain must be able to link Go's race runtime. The
fingerprints cover `race` and, with it, the C/C++ toolchain's identity.

## Testing

`rule.go.test` runs the module's tests as a job, so that a passing test
run is cached like a build.

```jolt
task svc.test {
  param run: string = ""
  param parallel: bool = false
  use rule.go.test { run = run  parallel = parallel }
}
```

The task declares two params of its own, `run` and `parallel`, and passes
them to the rule's params of the same names. A task's params can be bound
on the command line, so this lets you choose tests per build:
`jolt build svc.test:run=TestEscape` runs `go test -run TestEscape`.

By default one `go.test` job runs `go test -json` for `./...`, every
package of the module. Jolt converts its output into `svc.test.xml`, a
JUnit XML report like `rule.googletest.run`'s, in the task's `report`
artifact. Like `go.build`, the job counts by content only the files that
go names, here those of `go list -deps -test`. A file that no package
reads doesn't run the tests again.

With `parallel = true` (`jolt build svc.test:parallel=true`), the packages
are tested in separate jobs:

1. A `go.list` job lists the packages and creates one `go.test` job per
   package with tests, named by the package's import path.
2. Each `go.test` job's inputs are exactly the files of its package, its
   tests and the module's packages they import. A passing package whose
   files didn't change is therefore found in the cache, and only the
   packages you touched run again.
3. A `go.report` job merges their reports.

A failed test fails its job. The job's line is followed by `go test`'s
output, and the build's error names the task, the package and the tests:

```text
svc.test@linux-amd64 go.test example.com/svc/parse: go test failed: example.com/svc/parse: TestEscape
```

The params of `rule.go.test`:

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `module` | `go.module` | `path` | `"."` | The directory that holds `go.mod`. |
| `packages` | `go.packages` | `string` | `"./..."` | The packages to test, relative to `module`. |
| `run` | `go.run` | `string` | `""` | `go test -run`. |
| `count` | `go.count` | `int`, at least 1 | `1` | `go test -count`. |
| `short` | `go.short` | `bool` | `false` | `go test -short`. |
| `timeout` | `go.timeout` | `string`, a positive Go duration | `"10m"` | `go test -timeout`. |
| `race` | `go.race` | `bool` | `false` | `go test -race`, with cgo whatever `cgo` is, as for `rule.go.executable`. |
| `tags` | `go.tags` | `list<string>` | `[]` | `-tags`. |
| `vet` | `go.vet` | `bool` | `true` | `false` runs `go test -vet=off`: no `go vet` before the tests. |
| `parallel` | `go.parallel` | `bool` | `false` | One job per package. |
| `sources` | `go.sources` | `list<path>` | `[]` | As for `rule.go.executable`. |
| `cgo` | `go.cgo` | `bool` | `false` | As for `rule.go.executable`. |
| `coverage` | `go.coverage` | `bool` | `false` | Measure the tests' code coverage over every package of the module and publish a `coverage` artifact; usually set by a configuration's preset. See [Code coverage](../reference/builtin-rules.md#code-coverage). |
| `exclude` | `coverage.exclude` | `list<string>` | `[]` | Glob patterns, relative to the workspace root, of files the coverage report leaves out. |

### What the rules provide

A task can assign a use line to a name, as in
`exe = use rule.go.executable`. The name is then the rule's **result**,
whose fields are the values the rule provides to the use lines after it
in the same task ([How values reach rules](../language/data-flow.md)).
The Go rules provide:

- both rules: `cache`, the directory of the module cache;
- `rule.go.executable`: also `program`, the program;
- `rule.go.test`: also `report`, the path of `<task>.xml`.

## Modules

Every task that uses a Go rule gets a `go.modules` job, which makes the
module's dependencies available without giving `go` network access.

The job reads `go.mod` and `go.sum` and fetches each module version that
`go.sum` lists from the module proxy: the module's `.zip`, or for a
`/go.mod` line its `.mod`. It checks each file against its `h1:` hash in
`go.sum`.

The proxy is the one of the client, the `jolt` process you run:

- By default it is `https://proxy.golang.org`.
- If `GOPROXY` is set in the environment of `jolt`, it is the first
  `https://` entry of it: `GOPROXY=https://goproxy.example,direct` uses
  `https://goproxy.example`.
- A `GOPROXY` without an `https://` entry, such as `direct` or `off`,
  fails the job without fetching anything.
- When the job runs on a worker, a machine of a build cluster
  ([Remote builds](../remote-builds.md)), the worker uses the client's
  proxy, never its own `GOPROXY`.

The job publishes the `modules` artifact, whose `dir` is the module cache.
It is found in the cache while `go.mod`, `go.sum` and the proxy's URL
don't change, so the modules are normally fetched once.

The job fails, naming the module and its version, when:

- a file doesn't match `go.sum` (the error has both hashes);
- the proxy can't be reached or answers with an error;
- `go.mod` requires a module whose `go.mod` line `go.sum` doesn't list;
- `go.sum` doesn't exist.

Private modules, `replace` directives naming a directory outside the
module and `vendor/` directories aren't supported.
