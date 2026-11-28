# protobuf: a CMake project, and C++ generated from .proto files

- `protobuf` (`third_party/protobuf`) is protobuf 3.21.12, built and
  installed by its own CMake build with `rule.cmake`. It exports its headers
  and `libprotobuf.a`, and `protoc` as a program, so other rules can use it
  as a tool.
- `rules/proto.rules` defines `rule.proto.cxx`. It runs `protoc` on each
  `.proto` file and provides the generated sources, headers and their
  directory to the C/C++ rule listed after it.
- `greeting` is a static library (`rule.cxx.library`). It compiles the code
  generated from `proto/greeting.proto` and its own `src/greeting.cpp`, and
  exports only `include/greeting/greeting.h`, which doesn't expose the
  generated code.
- `app` is an executable that requires `greeting`. It links `libgreeting.a`,
  then `libprotobuf.a`, which `greeting` passes on.

```sh
cd examples/protobuf
./fetch.sh                                     # protobuf's source, into third_party/protobuf/src
jolt build                                     # builds default, which requires app
.jolt/out/linux-amd64-gcc/app/bin/app Jolt     # 8 bytes on the wire, then Hello, Jolt! twice
```

`fetch.sh` downloads the release tarball with curl and checks its SHA-256
before unpacking it. git ignores the unpacked source, because it is about
27 MB. Jobs can't use the network, so the source has to be in the workspace
before the build.

The first build runs protobuf's CMake build, about a minute on 8 CPUs. Its
cmake job gets 8 CPUs from the `resources cmake` block. A changed `.proto` file
reruns `protoc`, greeting's compiles and archive, and the link, but not
protobuf. It needs cmake and ninja on the machine.
