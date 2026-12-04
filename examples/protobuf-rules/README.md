# protobuf-rules: protobuf and gRPC with the builtin rules, in C++ and Go

The builtin rules `rule.protobuf.cxx` and `rule.protobuf.go` run protoc
for a task's `.proto` files and pass what they generate to the C++ and Go
rules as a result; nothing generated is checked in. (`examples/protobuf`
builds protobuf from source with CMake and wraps protoc in a rule of its
own instead.) The configuration names two toolchains, `["gcc", "go"]`.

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
jolt build                                           # builds default: hello.cxx and hello.go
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
      fingerprint  003451d34a0e02085a3e34dbc8f8aa3fbf5c9ae8cfb39c58ad79509cc37113a2 (in the local cache)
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

## Rust

`rule.protobuf.rust` generates Rust with prost for `rule.rust.executable`
(PROTO-003). It isn't part of this example yet: in `shell.nix`, the build
script of the crate `proc-macro2`, which prost needs, fails to link for
the host with the configuration's gcc for musl (`undefined reference to
'fstat64'`, ...).
