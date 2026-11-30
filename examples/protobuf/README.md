# protobuf: a CMake project, and C++ generated from .proto files

- `protobuf_src` (`third_party/protobuf`) downloads protobuf 3.21.12's
  release tarball with `rule.http.get`, checks its SHA-256 and unpacks it.
- `protobuf` builds and installs that tree with protobuf's own CMake build
  (`rule.cmake`, `cmake.srcdir = protobuf_src.download.dir`), as one job per
  edge of its Ninja graph, the default. It exports its
  headers and `libprotobuf.a`, and `protoc` as a program, so other rules can
  use it as a tool.
- `rules/proto.rules` defines `rule.proto.cxx`. It runs `protoc` on each
  `.proto` file and provides the generated sources, headers and their
  directory. `greeting` assigns its use to the result `pb` and passes them
  to `rule.cxx.library` with `use pb` in its use block.
- `greeting` is a static library (`rule.cxx.library`). It compiles the code
  generated from `proto/greeting.proto` and its own `src/greeting.cpp`, and
  exports only `include/greeting/greeting.h`, which doesn't expose the
  generated code.
- `app` is an executable that requires `greeting`. It links `libgreeting.a`,
  then `libprotobuf.a`, which `greeting` passes on.

```sh
cd examples/protobuf
jolt build                                     # builds default, which requires app
.jolt/out/linux-amd64-gcc/app/bin/app Jolt     # 8 bytes on the wire, then Hello, Jolt! twice
```

The tarball is downloaded once and cached like any artifact: its job is
pinned by the URL and the SHA-256, so later builds and other configurations
reuse it. Jolt itself sends the request; the commands of jobs still have no
network access.

The first build runs protobuf's CMake build as one job per edge of its Ninja
graph (`rule.cmake`'s default mode), so its compiles run in parallel on the
machine's CPUs and are cached one by one. A changed `.proto` file reruns
`protoc`, greeting's compiles and archive, and the link, but not protobuf. It
needs cmake and ninja on the machine.
