# flatbuffers: FlatBuffers in C++ and Go

The builtin rules `rule.flatbuffers.cxx` and `rule.flatbuffers.go` run
flatc for a task's schemas and pass what they generate to the C++ and Go
rules as a result (FLATBUF-001); nothing generated is checked in. The
configuration names two toolchains, `["gcc", "go"]`. Both programs build
the same `Monster` of `fbs/monster.fbs` (namespace `game`) and read it
back.

- `monster.cxx` (`cpp/`) generates `monster_generated.h` and passes its
  `headers` and `incpaths` to `rule.cxx.executable` in the use block; the
  task's own `cxx.sources` are `main.cpp`. The FlatBuffers headers are a
  system library described by a pkg-config module, `flatbuffers`
  (`rules/system.rules`, PKGCONFIG-002), of flatc's version.
- `monster.go` (`go/`) generates `monster_generated.go` into the package
  `game` of the module in `go/` (`package = "game"`) and passes it to
  `rule.go.executable` as `sources`, which `go build` adds to the package
  with `-overlay`. The Go FlatBuffers runtime,
  `github.com/google/flatbuffers v25.12.19+incompatible`, comes from
  `go.mod` and `go.sum`.

```sh
cd examples/flatbuffers
jolt build                                      # builds default: monster.cxx and monster.go
.jolt/out/linux-amd64/monster.cxx/bin/monster   # 44 bytes: orc hp 80 at (1.5, -2)
.jolt/out/linux-amd64/monster.go/bin/monster    # 44 bytes: orc hp 80 at (1.5, -2)
```

```text
succeeded monster.cxx@linux-amd64 flatbuffers.generate cpp/ (0.0 s)
succeeded monster.go@linux-amd64 flatbuffers.generate game/monster_generated.go (0.0 s)
succeeded monster.go@linux-amd64 go.modules go (1.0 s)
succeeded monster.cxx@linux-amd64 cxx.compile main.cpp.o (0.8 s)
succeeded monster.cxx@linux-amd64 cxx.link monster (0.1 s)
succeeded monster.go@linux-amd64 go.build monster (12 s)
build succeeded in 13 s
```

It needs flatc and go on `PATH`, the pkg-config module `flatbuffers` (the
repository's `shell.nix` provides them) and access to the Go module proxy
for the `go.modules` job.

## A Go module in a subdirectory

`rule.flatbuffers.go` declares `module` from `go.module`, as
`rule.go.executable` does (FLATBUF-001 rule 2): the directory that holds
`go.mod`, by default the recipe's directory. In `inventory/`, the recipe
is beside the schema `item.fbs` and the Go module is in `inventory/go/`.
`inventory.go` sets `go.module = "go"` in task scope, which both rules
read, and `package = "go/item"`, the module's package `item`: the
generated file is `item/item_generated.go` below the module (S14), which
`main.go` imports as `example.com/inventory/item`.

```text
$ jolt build inventory.go
succeeded inventory.go@linux-amd64 flatbuffers.generate item/item_generated.go (0.0 s)
succeeded inventory.go@linux-amd64 go.modules inventory/go (1.1 s)
succeeded inventory.go@linux-amd64 go.build inventory (11 s)
build succeeded in 12 s
$ .jolt/out/linux-amd64/inventory.go/bin/inventory
36 bytes: 3 x potion
```

`jolt inspect inventory.go` shows the module as both rules got it:

```text
Rules
  flatbuffers.go
    ...
    go.module = inventory/go  from the task "inventory.go" at inventory/jolt.build line 6
    flatbuffers.package = inventory/go/item  from the use block at inventory/jolt.build line 9
    ...
  go.executable
    go.module = inventory/go  from the task "inventory.go" at inventory/jolt.build line 6
    ...
```

## Rust

`rule.flatbuffers.rust` generates Rust for `rule.rust.executable`. It isn't
part of this example yet: in `shell.nix`, the build script of the crate
`flatbuffers` fails to link for the host with the configuration's gcc for
musl (`undefined reference to 'fstat64'`, ...).
