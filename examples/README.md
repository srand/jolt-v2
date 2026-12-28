# Examples

Each directory is a workspace of its own, with a `jolt.workspace`, recipes,
sources and a `README.md` that says what each task shows, which
requirements it illustrates, the commands to run and their output. Build
one from inside its directory:

```sh
cd examples/cxx
jolt build
```

The examples are built and run in the repository's Nix shell
(`nix-shell`), which provides gcc, cmake, ninja, meson, protoc and its
plugins, flatc, go, rustc, cargo, dotnet, googletest and the protobuf, gRPC and
FlatBuffers libraries, clang-tidy and a JDK 21. Some fetch from
the network: their READMEs say what. Jolt writes its output to `.jolt/`
in each example, which `.gitignore` ignores.

`tutorial/` is different: it holds the example workspace of the
documentation's tutorial (`docs/getting-started.md` and `docs/language/`)
as each page leaves it, one directory per page, named like the page's file
(DOCS-003). `tutorial/getting-started/` is where the tutorial begins and
`tutorial/hermetic/` is the finished workspace; each builds with only a
C/C++ compiler and no network. `scripts/check_tutorial.py` checks them
against the pages.

| Example | What it shows |
| --- | --- |
| [hello](hello/README.md) | A static library and an executable (`rule.cxx.library`, `rule.cxx.executable`). |
| [cxx](cxx/README.md) | A shared library with hidden visibility and its `library` result, a private dependency, headers exports, googletest with `rule.googletest.run`, each test suite in a job of its own with `jolt inspect -v` of the jobs a list job creates, and a request with a quoted param value. |
| [checks](checks/README.md) | Checks of the toolchain (`cc.*` and `cxx.*`): headers, functions, types, members, sizes, byte order, sources of our own, compiler and linker flags and libraries. `rule.cxx.config` writes the answers into `config.h`, a library uses zlib only where the checks find it, and a program picks its C++ standard and its flags from them; `jolt inspect` and the check logs show the answers. |
| [configs](configs/README.md) | Two gcc configurations with an attribute of their own and one of clang, `switch config.<attr>`, a preset, `@<config>` in requests and `-j`. |
| [coverage](coverage/README.md) | Code coverage: a preset that sets `cxx.coverage`, a coverage configuration that uses it, a googletest task whose HTML coverage report leaves a function, a line and a branch untested, and `rule.coverage.report` merging the test tasks' coverage. |
| [catch2](catch2/README.md) | A test framework Jolt doesn't know: a workspace rule runs a Catch2 program in shards (`--shard-count`, `--shard-index`), each a `keep_going` job, and an `after_failure` job merges their JUnit reports into the session artifact `junit`, also when a shard fails; `fail_fast` cancels the shards that haven't started. Catch2's amalgamated sources come from `rule.git` pinned by commit. |
| [tidy](tidy/README.md) | `rule.cxx.tidy`: clang-tidy from the gcc toolchain checks a library and an executable with their compile settings, a nearer `.clang-tidy` that inherits the root's, `cxx.checks`, and a task whose warning fails the build. |
| [requests](requests/README.md) | The request syntax (params, quoted values, `@<config>`, one job by its output), task params, `jolt inspect`, `jolt list`, and a workspace rule whose param default reads `deps`. |
| [downloads](downloads/README.md) | `rule.http.get` pinned by SHA-256, `rule.patch` with a diff and a git rename, `rule.git` with a sparse checkout, and CMake building the patched tree. |
| [sbom](sbom/README.md) | `rule.sbom`: a bill of materials of a program and its third-party packages in CycloneDX and SPDX, without compiling the program, and `rule.sbom.license` with a license file pinned by its hash. |
| [cmake-meson](cmake-meson/README.md) | A CMake project (`rule.cmake`) and a Meson project (`rule.meson`), one job per Ninja edge, used from `rule.cxx.executable`, directly and through a task in between, `find_package` of a dependency's dependency, and `jolt inspect -v` of the edge jobs. |
| [go](go/README.md) | `rule.go.executable` and `rule.go.test`: a module with `go.mod` and `go.sum`, modules fetched by Jolt, a JUnit report. |
| [rust](rust/README.md) | `rule.rust.executable` and `rule.rust.test` with a named rust toolchain for musl, `host_toolchain` for build scripts, crates fetched by Jolt, a doc test, a JUnit report. |
| [protobuf](protobuf/README.md) | protobuf built from its release tarball with CMake, and a workspace rule that runs its `protoc`. |
| [protobuf-rules](protobuf-rules/README.md) | `rule.protobuf.cxx`, `rule.protobuf.go` and `rule.protobuf.rust` (prost, and tonic for gRPC) with gRPC, generated only for the `.proto` files with a service, and a `.proto` import served by a dependency's `proto` artifact. |
| [flatbuffers](flatbuffers/README.md) | `rule.flatbuffers.cxx`, `rule.flatbuffers.go` and `rule.flatbuffers.rust`, a Go module in a subdirectory, and C++ schemas that include a schema of a dependency's dependency. |
| [python](python/README.md) | Job commands written in inline Python (`python { ... }`): a header generated from a rule's params and exported with its include directory, and a manifest of the dependencies' programs read through `deps`. |
| [pytest](pytest/README.md) | A python toolchain with packages pinned by their hashes in a requirements file, installed by Jolt in a cached environment, and `rule.pytest` running a few tests in one job or one job per test file, with `-k` and `-m` from the request and a JUnit report. |
| [dotnet](dotnet/README.md) | A dotnet toolchain with a NuGet package pinned by `jolt generate nuget.lock`, fetched by Jolt in a cached job, a C# library (`rule.dotnet.library`) that uses the package and a program (`rule.dotnet.executable`) that uses the library, with its launcher. |
| [java](java/README.md) | A java toolchain with Guava and the JUnit console launcher locked by `jolt generate maven.lock`, jars fetched by Jolt, `rule.java.library`, a program with `rule.java.executable` and its launcher, and `rule.java.test` with JUnit Jupiter tests in one job or one job per class, a filter and a tag from the request. |
| [oci](oci/README.md) | `rule.oci.pull` pinned by digest, `rule.oci.build` from a Dockerfile, `rule.oci.push` after a build or a pull in one task, two pulls in one task, and a program run inside an image (`root = task <image>`). |
