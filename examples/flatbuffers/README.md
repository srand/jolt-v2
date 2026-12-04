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

## Rust

`rule.flatbuffers.rust` generates Rust for `rule.rust.executable`. It isn't
part of this example yet: in `shell.nix`, the build script of the crate
`flatbuffers` fails to link for the host with the configuration's gcc for
musl (`undefined reference to 'fstat64'`, ...).
