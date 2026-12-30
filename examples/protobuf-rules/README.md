# protobuf-rules: protobuf and gRPC with the builtin rules, in C++, Go and Rust

The builtin rules `rule.protobuf.cxx` and `rule.protobuf.go` run protoc
for a task's `.proto` files and pass what they generate to the C++ and Go
rules as a result; nothing generated is checked in. (`examples/protobuf`
builds protobuf from source with CMake and wraps protoc in a rule of its
own instead.) The configuration names three toolchains, `["gcc", "go",
"rust-musl"]`.

The two `.proto` files are in `proto/`: `common/types.proto` declares the
message `Person`; `greeter/greeter.proto` imports `"types.proto"` and
declares two messages and the service `Greeter`.

- `types` (`proto/common`) generates C++ for `types.proto`
  (`pb = use rule.protobuf.cxx`, PROTO-001) and compiles it into a static
  library with `use rule.cxx.library { use pb }`, which receives the
  result's sources, headers and include path. Its `proto` artifact
  publishes `types.proto` and its import path.
- `greeter.cxx` (`proto/greeter`) generates C++ for `greeter.proto` with
  gRPC (`grpc = true`: protoc also runs `grpc_cpp_plugin`). It requires
  `types`, whose `proto` artifact adds `proto/common` to protoc's import
  paths, so `import "types.proto"` resolves; protoc generates code only for
  `greeter.proto`, and the code of `types.proto` comes from the library
  `types`. The protobuf and gRPC runtimes are system libraries described
  by their pkg-config modules (`rules/system.rules`, PKGCONFIG-002).
- `hello.cxx` (`cpp/`) implements the service and calls it directly,
  without a server. It requires only `greeter.cxx`; the `headers` and
  `archive` artifacts of `types` and the system libraries reach it
  through it.
- `hello.go` (`go/`) generates Go for both files into the package `pb`
  of the module in `go/` (`rule.protobuf.go`, PROTO-002) and passes the
  generated files to `rule.go.executable` as `sources`, which `go build`
  adds to the package with `-overlay`. One use of the rule with
  `grpc = true` covers both files: Jolt reads each `.proto` file's
  `service` declarations when it evaluates the task, so `greeter.proto`
  gets `greeter_grpc.pb.go` and `types.proto`, which declares none, gets
  only `types.pb.go` (protoc-gen-go-grpc writes no file for it). The
  import paths are the directories of the two files, so
  `import "types.proto"` resolves. The Go protobuf and gRPC runtimes come
  from `go.mod` and `go.sum`.

```sh
cd examples/protobuf-rules
jolt                                                 # builds default: hello.cxx, hello.go, hello.rust, hello.rust.grpc
.jolt/out/linux-amd64/hello.cxx/bin/hello.cxx Jolt
.jolt/out/linux-amd64/hello.go/bin/hello Jolt
```

Both programs print the same:

```text
greeter.Greeter: 10 bytes on the wire
Hello, Jolt! (visit 3)
```

The first build (the compiles of the gRPC headers print deprecation
warnings of the gRPC and Abseil headers, left out here):

```text
succeeded types@linux-amd64 protobuf.generate cpp/ (0.1 s)
succeeded greeter.cxx@linux-amd64 protobuf.generate cpp/ (0.1 s)
succeeded hello.go@linux-amd64 protobuf.generate pb/types.pb.go (0.1 s)
succeeded hello.go@linux-amd64 go.modules go (4.9 s)
succeeded greeter.cxx@linux-amd64 cxx.compile cpp/greeter.pb.cc.o (4.2 s)
succeeded types@linux-amd64 cxx.compile cpp/types.pb.cc.o (4.2 s)
succeeded greeter.cxx@linux-amd64 cxx.compile cpp/greeter.grpc.pb.cc.o (6.8 s)
succeeded hello.cxx@linux-amd64 cxx.compile main.cpp.o (6.5 s)
succeeded types@linux-amd64 cxx.archive libtypes.a (0.1 s)
succeeded greeter.cxx@linux-amd64 cxx.archive libgreeter.cxx.a (0.1 s)
succeeded hello.cxx@linux-amd64 cxx.link hello.cxx (1.4 s)
succeeded hello.go@linux-amd64 go.build hello (49 s)
build succeeded in 50 s
```

`hello.go`'s one protobuf.generate job writes `pb/types.pb.go`,
`pb/greeter.pb.go` and `pb/greeter_grpc.pb.go`, as
`jolt inspect -vv hello.go` shows:

```text
  hello.go@linux-amd64 protobuf.generate pb/types.pb.go
      fingerprint  171176f1f4e96ff2f8ffa7186e43e14caa3e8d47eae94af07e18f54684bfa0a8 (in the local cache)
      inputs       proto/common/types.proto, proto/greeter/greeter.proto
      outputs      pb/types.pb.go, pb/greeter.pb.go, pb/greeter_grpc.pb.go
```

Editing `proto/common/types.proto` reruns the generate jobs of `types`,
`greeter.cxx` and `hello.go` (their fingerprints cover the `.proto` files
they may import) and what compiles their output.

It needs, on `PATH`, protoc, grpc_cpp_plugin, protoc-gen-go,
protoc-gen-go-grpc and go; the pkg-config modules `protobuf` and `grpc++`
of protoc's version, as static libraries for musl with the repository's
`shell.nix`, which provides all of them; and access to the Go module
proxy for the `go.modules` job.

## gRPC for some of the .proto files, in C++

`greeter.all` (`proto/`) generates C++ for both `.proto` files with one
use of `rule.protobuf.cxx` and `grpc = true`, and compiles them into one
library. As for Go, Jolt reads each file's `service` declarations when it
evaluates the task (PROTO-001 rule 4, S10): `greeter.proto` gets
`greeter.grpc.pb.cc` and `greeter.grpc.pb.h`, and `types.proto`, which
declares no service, only `types.pb.cc` and `types.pb.h`, so no empty
`types.grpc.pb.cc` is compiled. `hello.all` (`cpp/`) is the program of
`hello.cxx`, built on `greeter.all`.

```text
$ jolt build hello.all
succeeded greeter.all@linux-amd64 protobuf.generate cpp/ (0.1 s)
succeeded greeter.all@linux-amd64 cxx.compile cpp/types.pb.cc.o (4.2 s)
succeeded greeter.all@linux-amd64 cxx.compile cpp/greeter.pb.cc.o (4.3 s)
succeeded hello.all@linux-amd64 cxx.compile main.cpp.o (6.2 s)
succeeded greeter.all@linux-amd64 cxx.compile cpp/greeter.grpc.pb.cc.o (7.4 s)
succeeded greeter.all@linux-amd64 cxx.archive libgreeter.all.a (0.0 s)
succeeded hello.all@linux-amd64 cxx.link hello.all (1.1 s)
build succeeded in 10 s
$ .jolt/out/linux-amd64/hello.all/bin/hello.all Jolt
greeter.Greeter: 10 bytes on the wire
Hello, Jolt! (visit 3)
```

`jolt inspect -vv greeter.all` shows the generate job's outputs, `.grpc.pb`
files for `greeter.proto` only, also before the job has run:

```text
  greeter.all@linux-amd64 protobuf.generate cpp/
      fingerprint  3be45a83acc4aea749199958802082cf140332fd5930abf3ae684bd8dedb284a (in the local cache)
      inputs       proto/common/types.proto, proto/greeter/greeter.proto
      outputs      cpp/, cpp/types.pb.cc, cpp/types.pb.h, cpp/greeter.pb.cc, cpp/greeter.pb.h, cpp/greeter.grpc.pb.cc, cpp/greeter.grpc.pb.h
      command      ${host.protoc} -Iproto/common -Iproto/greeter --cpp_out=${out}/cpp --plugin=protoc-gen-grpc=${host.grpc_cpp_plugin} --grpc_out=${out}/cpp proto/common/types.proto proto/greeter/greeter.proto
```

## Rust

`rule.protobuf.rust` generates Rust with prost, and with `grpc = true` also
tonic's service code, for `rule.rust.executable` (PROTO-003), which gets
the generated directory as `generated` and cargo as `JOLT_GENERATED_DIR`.
prost writes one file per protobuf package, `greeter.rs`, for both
`.proto` files, which the program includes.

- `hello.rust` (`rust/`) encodes a `HelloRequest` with prost and decodes
  it again. Its crates, prost and what it needs, come from `Cargo.lock`
  (`rust.crates`, RUST-003).
- `hello.rust.grpc` (`rust-grpc/`) generates with `grpc = true`: prost's
  `greeter.rs` includes protoc-gen-tonic's `greeter.tonic.rs`. The program
  implements the service `Greeter` and calls it directly, without a server
  or an async runtime. tonic's generated client needs its feature
  `channel`, so `Cargo.lock` locks 61 crates (tokio, hyper, tower, ...).

The configuration's rust toolchain is `rust-musl`
(`rules/toolchains.rules`): `shell.nix`'s `rustc` runs on glibc, so
building for musl cross-compiles, and the build scripts and procedural
macros of the crates (`proc-macro2`'s build script, `prost-derive`) link
with the toolchain of the builtin configuration `host`, which
`jolt.workspace` names with `host_toolchain = "gcc-gnu"`, the glibc gcc
`shell.nix` has as `x86_64-unknown-linux-gnu-gcc`, for `rustc`'s host
triple (RUST-001 rule 8, DSL-011). The programs link with the
configuration's gcc for musl.

```sh
cd examples/protobuf-rules
jolt build hello.rust hello.rust.grpc
.jolt/out/linux-amd64/hello.rust/bin/hello Jolt
.jolt/out/linux-amd64/hello.rust.grpc/bin/hello Jolt
```

```text
10 bytes on the wire
Hello, Jolt! (visit 3)
```

```text
greeter.Greeter: Hello, Jolt! (visit 3)
```

Building them (put together from two runs, the second with
`hello.rust` found in the cache; the `rust.crates` job of `hello.rust`
was found in the local cache; the 61 crates of `hello.rust.grpc` take
most of the time, and its `Compiling` lines are left out):

```text
succeeded hello.rust.grpc@linux-amd64 protobuf.generate rust/ (0.1 s)
succeeded hello.rust.grpc@linux-amd64 rust.crates rust-grpc (3.4 s)
succeeded hello.rust@linux-amd64 rust.build hello (11 s)
   Compiling proc-macro2 v1.0.107
   Compiling quote v1.0.47
   Compiling unicode-ident v1.0.27
   Compiling anyhow v1.0.105
   Compiling either v1.19.0
   Compiling itertools v0.15.0
   Compiling syn v2.0.119
   Compiling prost-derive v0.14.6
   Compiling bytes v1.12.2
   Compiling prost v0.14.6
   Compiling hello v0.1.0 (.../examples/protobuf-rules/rust)
    Finished `release` profile [optimized] target(s) in 11.06s
succeeded hello.rust.grpc@linux-amd64 rust.build hello (1 min 22 s)
    Finished `release` profile [optimized] target(s) in 1m 22s
the builtin configuration host uses gcc-gnu for linux/amd64
build succeeded in 1 min 26 s
```

They need `rustc` with the standard library of
`x86_64-unknown-linux-musl`, cargo, protoc-gen-prost and protoc-gen-tonic,
a glibc gcc as `x86_64-unknown-linux-gnu-gcc` and `-g++` on `PATH`
(`shell.nix` provides them), and access to `https://static.crates.io`.
