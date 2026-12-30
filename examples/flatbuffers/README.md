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
- `monster.rust` (`rust/`) generates `monster_generated.rs` with
  `rule.flatbuffers.rust` and passes its directory to
  `rule.rust.executable` as `generated`; `src/main.rs` includes it from
  `JOLT_GENERATED_DIR`. The Rust FlatBuffers runtime, the crate
  `flatbuffers` 25.12.19, and what it needs come from `Cargo.lock`
  (`rust.crates`, RUST-003). The configuration's rust toolchain is
  `rust-musl` (`rules/toolchains.rules`): `shell.nix`'s `rustc` runs on
  glibc, so building for musl cross-compiles, and the build script of
  `flatbuffers` (which runs `rustc_version`) links with the toolchain of
  the builtin configuration `host`, which `jolt.workspace` names with
  `host_toolchain = "gcc-gnu"`, the glibc gcc, for `rustc`'s host triple
  (RUST-001 rule 8, DSL-011).

```sh
cd examples/flatbuffers
jolt                                             # builds default: monster.cxx, monster.go and monster.rust
.jolt/out/linux-amd64/monster.cxx/bin/monster    # 44 bytes: orc hp 80 at (1.5, -2)
.jolt/out/linux-amd64/monster.go/bin/monster     # 44 bytes: orc hp 80 at (1.5, -2)
.jolt/out/linux-amd64/monster.rust/bin/monster   # 44 bytes: orc hp 80 at (1.5, -2)
```

```text
succeeded monster.cxx@linux-amd64 flatbuffers.generate cpp/ (0.0 s)
succeeded monster.rust@linux-amd64 flatbuffers.generate rust/ (0.0 s)
succeeded monster.go@linux-amd64 flatbuffers.generate game/monster_generated.go (0.0 s)
succeeded monster.cxx@linux-amd64 cxx.compile main.cpp.o (1.1 s)
succeeded monster.cxx@linux-amd64 cxx.link monster (0.1 s)
succeeded monster.rust@linux-amd64 rust.build monster (2.7 s)
   Compiling semver v1.0.28
   Compiling rustc_version v0.4.1
   Compiling flatbuffers v25.12.19
   Compiling bitflags v2.13.2
   Compiling monster v0.1.0 (.../examples/flatbuffers/rust)
    Finished `release` profile [optimized] target(s) in 2.64s
succeeded monster.go@linux-amd64 go.build monster (12 s)
the builtin configuration host uses gcc-gnu for linux/amd64
build succeeded in 13 s
```

(The `go.modules` and `rust.crates` jobs were found in the local cache
here; a first build also shows them.)

It needs flatc, go, `rustc` with the standard library of
`x86_64-unknown-linux-musl`, cargo and a glibc gcc as
`x86_64-unknown-linux-gnu-gcc` and `-g++` on `PATH`, the pkg-config module
`flatbuffers` (the repository's `shell.nix` provides them) and access to
the Go module proxy and `https://static.crates.io` for the `go.modules`
and `rust.crates` jobs.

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

## Includes through a task in between

The `flatbuffers` artifact is transitive, like `headers` (FLATBUF-001
rule 3, S15). In `army/`, three tasks each generate C++ for one schema:
`squad.fbs` includes `unit.fbs` of the task `unit`, which includes
`geo.fbs` of the task `geo`. `geo` and `unit` are libraries without
sources, `use rule.cxx.library { use fb }`, whose `export headers` passes
on the directory of their generated header. `squad` is the program; it
requires only `unit`, yet flatc finds `geo.fbs`, and its compile
`geo_generated.h`, through `unit`. Code is generated only for each task's
own schema.

```text
$ jolt build squad
succeeded squad@linux-amd64 flatbuffers.generate cpp/ (0.0 s)
succeeded unit@linux-amd64 flatbuffers.generate cpp/ (0.0 s)
succeeded geo@linux-amd64 flatbuffers.generate cpp/ (0.0 s)
succeeded squad@linux-amd64 cxx.compile main.cpp.o (0.7 s)
succeeded unit@linux-amd64 cxx.archive libunit.a (0.0 s)
succeeded geo@linux-amd64 cxx.archive libgeo.a (0.0 s)
succeeded squad@linux-amd64 cxx.link squad (0.1 s)
build succeeded in 4.9 s
$ .jolt/out/linux-amd64/squad/bin/squad
squad red: 2 units
  archer at (3, 4)
  knight at (5, -1)
```

`jolt inspect -vv squad` shows flatc's `-I` for the schemas of both
`unit` and `geo`, and that the job reads all three schemas:

```text
  squad@linux-amd64 flatbuffers.generate cpp/
      ...
      inputs       army/squad/squad.fbs, army/unit/unit.fbs, army/geo/geo.fbs
      outputs      cpp/, cpp/squad_generated.h
      command      ${host.flatc} --cpp -o ${out}/cpp -I army/squad -I army/unit -I army/geo army/squad/squad.fbs
```

