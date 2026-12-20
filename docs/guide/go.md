# Go programs

Jolt builds Go programs and runs Go tests with the configuration's go
toolchain. The modules of `go.mod` are fetched by Jolt itself and checked
against `go.sum`, so `go build` and `go test` run in the job's sandbox
with the network off, and are cached like any other job.

Example: `examples/go` in the Jolt repository builds a Go program and runs its tests.

## A go toolchain in the configuration

A configuration names a go toolchain next to its C/C++ one, either the
builtin `go` or one you define with a version in a `*.rules` file of the
rules directory:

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

The toolchain is the `go` on `PATH` (in a workspace with a
[Nix shell](configurations.md), the shell's `PATH`), with its symbolic
links followed. Its `GOROOT` and version are what `go env GOROOT` and
`go env GOVERSION` print. With a version, a go of another version fails
the build before it starts:

```text
the configuration "linux-amd64" names the toolchain "go123" of version 1.23, but this machine has no go of that version: /usr/lib/go-1.22/bin/go is version 1.22.5
```

Its identity, which every Go job's fingerprint covers, is its version and
the content of every file under `GOROOT`, hashed once and again only when
a file changes; for a go from the Nix store, the names of its store paths.
A Go job may read its `GOROOT` in the sandbox.

## Building a program

```jolt
# svc/jolt.build
task svc {
  use rule.go.executable
}
```

`svc/go.mod` declares the module, and `svc/go.sum` pins its modules (an
empty `go.sum` for a module without any). The task has three jobs:

- `go.modules` fetches the modules `go.sum` lists, see below;
- `go.build` runs `go build -trimpath -buildvcs=false` with `GOOS` and
  `GOARCH` from the configuration's `os` and `arch` (`macos` is
  `darwin`), `CGO_ENABLED=0`, `GOCACHE` in its temp directory, reading
  the Go build caches below, and the module cache as `GOMODCACHE`
  with `GOFLAGS=-mod=mod`, `GOPROXY=off` and `GOSUMDB=off`;
- the program, named after the package's directory (`svc`, or `server` for
  `package = "./cmd/server"`), is the task's `bin` artifact's program, so
  other tasks can run it as a tool;
- with `cgo = true`, the shared libraries it links (`deps.shared`) are in
  its `lib` artifact, flat, and it is linked with the rpath
  `$ORIGIN/../lib` (`@loader_path/../lib` on macOS) in `CGO_LDFLAGS`, so
  that it runs from `.jolt/out/<config>/<task>/bin/` and when `bin` and
  `lib` are copied to two sibling directories; on Windows they are beside
  it in `bin`, and `lib` is always published, empty when it needs none
  (DSL-037). The test programs of rule.go.test find them where their job
  has them staged.

`go.build` declares `go.mod` and `go.sum` as inputs; every other file
below the module is a candidate, staged and readable but counted only by
its path. After `go build` succeeds, the job writes a depfile from
`go list -deps` naming the files of the module's packages that the build
read (their Go, cgo, C, header, assembly, `.syso`, embedded and ignored Go
files), and the fingerprint covers exactly those by content. Editing a
`README.md`, or any file no package reads, doesn't build the program again;
editing a file that `//go:embed` names does. Adding or removing a file
below the module changes the paths of the candidates and builds again.

### The Go build caches

`go.build` and `go.test` don't compile the standard library or the
packages of the modules `go.sum` pins: two jobs that Jolt adds compile
them once, and the job reads their caches. With go 1.24 or later it runs
go with `GOCACHEPROG` set to Jolt's Go helper (`jolt-go cacheprog`),
which answers go's lookups from those caches in place, read-only, and
then from the job's own `GOCACHE` in its temp directory, where it keeps
everything go writes: nothing reaches the caches, and nothing is copied.
With an older go, the job's `GOCACHE` starts as a copy of both caches
(cloned where the file system can, never hard-linked, since go writes to
its cache). So editing the module's own files compiles only its own
packages, and `go test` vets only its own packages too.

- `go.stdcache` runs `go build std` with the job's toolchain, `GOOS`,
  `GOARCH`, tags, cgo, race and `-trimpath`. Its fingerprint holds those
  settings and the toolchain's identity (and with cgo the C toolchain's),
  nothing of a module: every Go task of the build with the same settings
  shares one `go.stdcache` job, shown as `go@<config> go.stdcache`, and its
  cached artifact. It asks for all the machine's CPUs, which `-j` and the
  machine's limit cap, and compiles that many packages at once (`go build
  -p`). It also runs the `go vet` that `go test` runs by default over
  every package of std that another module can import (none below
  `internal/` or `vendor/`): `go test` of a generated package that imports
  them, so that its cache holds the vet results `go test` needs of them
  (those of `go vet std` are kept apart, and `go test` doesn't use them).
- `go.depcache` starts from a copy of that cache and runs `go build` for
  the packages of each module whose `.zip` `go.modules` fetched, leaving out
  those that don't build for the configuration, runs `go test`'s vet of
  those the module can import in the same way, and publishes the cache
  entries it added. Its fingerprint holds the `go.stdcache` and
  `go.modules` jobs' fingerprints, so editing the module's own files doesn't
  run it again. A module whose `go.sum` lists no such module gets none.

The packages of a dependency module that use cgo are compiled again by
`go.build` when the task's dependencies give cgo flags of their own
(`CGO_CFLAGS` and `CGO_LDFLAGS` are part of what go caches them by).

C++ files of cgo packages (and Objective-C, Fortran and SWIG files) aren't
among the files the depfile names: they are staged, but editing one alone
doesn't build the program again. Change a file the depfile names, or the
build's params, to rebuild.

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

```jolt
task svc {
  use rule.go.executable {
    tags    = ["netgo"]
    ldflags = ["-X", "main.version=1.0"]
  }
}
```

### cgo

With `go.cgo = true`, `go build` runs with `CGO_ENABLED=1`, `CC` and `CXX`
of the configuration's C/C++ toolchain, `CGO_CFLAGS` with `-I` and `-D` of
the task's dependencies' `headers` artifacts, and `CGO_LDFLAGS` with their
archives, shared libraries and libs, and the system libraries the task
sees:

```jolt
task svc {
  requires = [crc]   # rule.cxx.library, exporting its headers
  use rule.go.executable
  go.cgo = true
}
```

A configuration without a C/C++ toolchain can't build with cgo.

### The race detector

With `go.race = true`, `go build` and `go test` get `-race` and run with
cgo as `go.cgo = true` says, whatever `go.cgo` is, since the race detector
needs it. The builtin preset `preset.go.race` sets it, so that a
configuration builds every Go program and runs every Go test of its tasks
with the race detector:

```jolt
config race {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "go"]
  use preset.go.race
}
```

It is an error naming the task, `race` and the configuration on a
configuration without a C/C++ toolchain, and on a platform Go's race
detector doesn't support: it supports linux/amd64, linux/arm64,
macos/amd64, macos/arm64 and windows/amd64. The C/C++ toolchain must
link Go's race runtime; the fingerprints cover `race` and, with it, the
C/C++ toolchain's identity.

## Testing

```jolt
task svc.test {
  param run: string = ""
  param parallel: bool = false
  use rule.go.test { run = run  parallel = parallel }
}
```

By default one `go.test` job runs `go test -json` for `./...` and its
report becomes `svc.test.xml` in the task's `report` artifact, a JUnit XML
report like `rule.googletest.run`'s. Like `go.build`, it counts the files
`go list -deps -test` names, so a file no package reads doesn't run the
tests again.

With `parallel = true` (`jolt build svc.test:parallel=true`), a `go.list`
job lists the packages and creates one `go.test` job per package with
tests, named by its import path. Each one's inputs are exactly the files
of its package, its tests and the module's packages they import, so a
passing package whose files didn't change is found in the cache. A
`go.report` job merges their reports.

A failed test fails its job, whose line is followed by `go test`'s
output; the build's error names the task, the package and the tests:

```text
svc.test@linux-amd64 go.test example.com/svc/parse: go test failed: example.com/svc/parse: TestEscape
```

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

Both rules provide, as a result for the task's later use lines, `cache`,
the directory of the module cache; `rule.go.executable` also `program`,
and `rule.go.test` `report`, the path of `<task>.xml`.

## Modules

The `go.modules` job reads `go.mod` and `go.sum` and fetches each module
version `go.sum` lists (its `.zip`, or for a `/go.mod` line its `.mod`)
from the module proxy, and checks each against its `h1:` hash. The proxy
is the client's: `https://proxy.golang.org`, or the first `https://` entry
of `GOPROXY` in the environment of `jolt` (`GOPROXY=https://goproxy.example,direct`
uses `https://goproxy.example`). A worker that runs the job uses the
client's proxy, never its own `GOPROXY`. A `GOPROXY` without an `https://`
entry, such as `direct` or `off`, fails the job without fetching
anything.

The job is found in the cache while `go.mod`, `go.sum` and the proxy's URL
don't change, and publishes the `modules` artifact, whose `dir` is the
module cache. The job fails, naming the module and its version, when a
file doesn't match `go.sum` (with both hashes), when the proxy can't be
reached or answers with an error, when `go.mod` requires a module whose
`go.mod` line `go.sum` doesn't list, and when `go.sum` doesn't exist.
Private modules, `replace` directives naming a directory outside the
module and `vendor/` directories aren't supported.
