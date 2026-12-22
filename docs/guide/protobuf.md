# Protocol buffers

Jolt generates code from `.proto` files with the builtin rules
`rule.protobuf.cxx`, `rule.protobuf.go` and `rule.protobuf.rust`. They run
protoc, the protocol buffers compiler, for a task's `.proto` files, and
its gRPC plugins if you ask for them. Read this page when your C++, Go or
Rust code uses messages or services defined in `.proto` files. Nothing
generated is checked in: the code is generated during the build, and
cached.

The rules only generate code. They compile nothing. A task that uses one
needs a second rule, of the language, that compiles what the first
generated: `rule.cxx.library`, `rule.go.executable`,
`rule.rust.executable` and so on. The page therefore builds on
[C and C++](cxx.md), [Go programs](go.md) and [Rust programs](rust.md).

The generated files get from the first rule to the second through a
**result**. A task can assign a use line to a name, as in
`pb = use rule.protobuf.cxx { ... }`. The name `pb` is then the rule's
result, and its fields (`pb.sources`, `pb.headers` ...) are the values the
rule provides. Later use lines of the same task read them.
[How values reach rules](../language/data-flow.md) explains results.

Other terms the page uses:

- A **task** is a named unit of work in a `jolt.build` file (a recipe),
  and a **rule** is reusable build logic that the task applies with `use`
  ([Tasks, parameters and dependencies](../language/tasks.md)).
- A rule gives the task **jobs**: the units that Jolt schedules, runs in a
  sandbox and caches. A job's **fingerprint** is a hash of everything that
  influences its result, and a job whose fingerprint is in the cache
  isn't run again ([Caching and fingerprints](../caching.md)).
- A task publishes named **artifacts**, such as `headers`, which the tasks
  that require it read
  ([Named artifacts and dependencies](../language/artifacts.md)).
- An **evaluation error** is an error Jolt finds when it evaluates the
  recipes, before any job runs.

Example: `examples/protobuf-rules` in the Jolt repository generates C++ and Go with gRPC, with an import served by a dependency.

## C++

```jolt
# api/jolt.build
task api {
  pb = use rule.protobuf.cxx { protos = ["api.proto"] }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf]
  export headers { incpaths += pb.incpaths }
}
```

This task turns `api/api.proto` into a C++ library that other tasks link.
Line by line:

- **`pb = use rule.protobuf.cxx { protos = ["api.proto"] }`** generates
  the code. One `protobuf.generate` job runs `protoc --cpp_out` for all of
  `protos`, and writes `api.pb.cc` and `api.pb.h` into the directory
  `cpp/` of its output. The result `pb` has three fields: `sources` (the
  `.pb.cc` files), `headers` (the `.pb.h` files) and `incpaths` (their
  directory).
- **`use rule.cxx.library { use pb }`** compiles it. `use pb` in the
  library's use block passes every field of `pb` that the library
  declares as a param: the generated sources, headers and include path.
  To pass one field only, write it out: `sources = pb.sources`.
- **`requires = [syslib.protobuf]`** makes the protobuf runtime, the
  library that generated code calls, a dependency. Jolt doesn't provide
  the runtime: the task declares it itself, as a
  [system library](system-libraries.md). A system library is declared in
  a `*.rules` file of the workspace's rules directory, for example by its
  pkg-config module: `syslib protobuf { pkgconfig = "protobuf" }`. Its
  version must be protoc's.
- **`export headers { incpaths += pb.incpaths }`** adds the generated
  headers' directory to the task's `headers` artifact. The tasks that
  require `api` can then include `api.pb.h`.

### gRPC

With `grpc = true`, protoc also runs `grpc_cpp_plugin`. For each `.proto`
file that declares a `service`, the plugin writes `api.grpc.pb.cc` and
`api.grpc.pb.h` beside the other files, and they are in the same result
fields. The task then also requires gRPC's library, another system
library (`syslib grpc { pkgconfig = "grpc++" }`):

```jolt
task api {
  pb = use rule.protobuf.cxx {
    protos = ["api.proto"]
    grpc   = true
  }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf, syslib.grpc]
  export headers { incpaths += pb.incpaths }
}
```

Without `grpc = true` the plugin doesn't run, so the machine needn't have
it.

One use of the rule can mix `.proto` files with and without services.
Jolt has to know which files a job writes before the job runs. So with
`grpc = true`, it reads the `service` declarations of each of `protos`
when it evaluates the task. Only the files that declare a service get
`.grpc.pb.cc` and `.grpc.pb.h` in the result (for Go, `_grpc.pb.go`).

This has one consequence. With `grpc = true`, `protos` must be files of
the workspace, which Jolt can read at evaluation. A `.proto` file that a
job produces, the task's own or a dependency's, doesn't exist yet at that
point: it is an evaluation error naming the file and `grpc`.

Without `grpc`, such a generated `.proto` file is compiled like any
other. Its default import path, the `dir` of the file, is then the
directory that holds it in the output of the job that produces it
([paths](../language/types.md#paths)).

## Go

```jolt
# svc/jolt.build
task svc {
  pb = use rule.protobuf.go {
    protos  = ["api/api.proto"]
    package = "api"
  }
  use rule.go.executable { sources = pb.sources }
}
```

This task generates Go code for `svc/api/api.proto` and builds it into
the program together with the module's own Go files. The Go module is the
recipe's directory, `svc/`, which holds `go.mod`.

What the first use does:

- The job runs protoc with `--go_out` through the plugin `protoc-gen-go`,
  with `paths=source_relative`. With `grpc = true` it also runs
  `--go-grpc_out` through `protoc-gen-go-grpc`.
- `package` is the directory of the Go package that the generated files
  belong to. It is written relative to the recipe's directory, and must
  be the module (the directory that holds `go.mod`) or a directory below
  it.
- The result's `sources` holds the generated files by their paths below
  the module: `api/api.pb.go` and, with `grpc = true`,
  `api/api_grpc.pb.go` if `api.proto` declares a service.

What the second use does:

- `sources = pb.sources` passes the generated files to
  `rule.go.executable`. That rule and `rule.go.test` add their `sources`
  to their packages through `go build -overlay`, as if they were files of
  the directory `svc/api`. Nothing is written into your workspace.
- A source with the path of a file of the workspace is an error naming
  both. See [Go programs](go.md).

Two things must be in place outside the recipe:

- The `.proto` files name their Go import path with
  `option go_package = "example.com/svc/api";`, as protoc-gen-go
  requires.
- The Go protobuf runtime, `google.golang.org/protobuf` (and
  `google.golang.org/grpc` with gRPC), comes from the module's `go.mod`
  and `go.sum`, like any module. Without it, the generated code doesn't
  build, and the build fails with go build's error.

### A module that isn't the recipe's directory

The rule's param `module` is the directory that holds `go.mod`, by
default the recipe's directory. You rarely set it on the rule. It is
declared `from go.module`, which means that it takes the value of
`go.module` in the task body. That is the same value that sets the module
of `rule.go.executable` and `rule.go.test`, so one line sets it for all
of them. With the module in `svc/go`:

```jolt
task svc {
  go.module = "go"
  pb = use rule.protobuf.go {
    protos  = ["api/api.proto"]
    package = "go/api"
  }
  use rule.go.executable { sources = pb.sources }
}
```

`package` is still relative to the recipe's directory, so it is now
`go/api`. `pb.sources` holds `api/api.pb.go`, the file's path below the
module `svc/go`, and go build adds it to the package in `svc/go/api`.

A `package` that isn't the module or below it is an evaluation error
naming the task, the package and the module. `module` is a directory of
the workspace, not one a job produces.

## Rust

```jolt
# tool/jolt.build
task tool {
  pb = use rule.protobuf.rust { protos = ["proto/api.proto"] }
  use rule.rust.executable { generated = [pb.dir] }
}
```

```rust
// tool/src/main.rs
mod api {
    include!(concat!(env!("JOLT_GENERATED_DIR"), "/api.rs"));
}
```

The task generates Rust code for `tool/proto/api.proto` into a directory,
and hands that directory to the cargo build. The Rust source then
includes the generated file from the directory, whose path cargo gets in
the environment variable `JOLT_GENERATED_DIR`.

What the first use does:

- The job runs protoc with `--prost_out` through the plugin
  `protoc-gen-prost`. With `grpc = true` it also runs `--tonic_out`
  through `protoc-gen-tonic`. Both write into one directory, `rust/` of
  the job's output.
- prost writes one file per protobuf package, named after the package:
  `package api;` gives `api.rs`, and `package foo.bar;` gives
  `foo.bar.rs`.
- With gRPC, tonic writes the package's services to `api.tonic.rs`.
  `api.rs` includes that file, so the crate includes `api.rs` alone.
- The result's `dir` is that directory.

What the second use does:

- `rule.rust.executable` and `rule.rust.test` take the directory as
  `generated`, a list of at most one directory. Their job sees it
  read-only, and cargo, build scripts and rustc see its path as
  `JOLT_GENERATED_DIR`.
- The directory's files count in the job's fingerprint, so a changed
  `.proto` file rebuilds the crate. See [Rust programs](rust.md).

One thing must be in place outside the recipe. The Rust protobuf runtime,
the crate `prost` (and `tonic` with gRPC), comes from the Cargo
workspace's `Cargo.lock`, like any crate. Without it, the generated code
doesn't build, and the build fails with cargo's error. Its version must
be one the plugins generate code for: prost 0.14 for protoc-gen-prost
0.5.

## Imports between tasks

A `.proto` file often imports another that belongs to a different task.
The importing task's job must then be able to read the imported file, and
protoc must be told where to find it. The `proto` artifact does both.

Each protobuf rule publishes the artifact `proto`, with the `.proto` files
of `protos` and its import paths. A task that requires another task gets
that task's `proto` artifact: its import paths are added to the task's
own, and the task may import its `.proto` files. The job still generates
code only for the task's own `protos`.

```jolt
# proto/jolt.build: proto/common/types.proto, imported as "common/types.proto"
task common {
  pb = use rule.protobuf.cxx {
    protos       = ["common/types.proto"]
    import_paths = ["."]
  }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf]
  export headers { incpaths += pb.incpaths }
}
```

```jolt
# api/jolt.build: api.proto has import "common/types.proto";
task api {
  pb = use rule.protobuf.cxx { protos = ["api.proto"] }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf, common]
  export headers { incpaths += pb.incpaths }
}
```

The task `common` generates and compiles the code of `types.proto`. The
task `api` requires `common`. That gives it two things: `common`'s `proto`
artifact, so that `import "common/types.proto";` resolves when protoc
runs for `api.proto`, and `common`'s library and headers, which hold the
generated code of `types.proto`. `api`'s own job generates code for
`api.proto` only.

### Import paths

`import_paths` are protoc's `-I` directories. By default they are the
directories of `protos`. `common` above sets `import_paths = ["."]`, its
recipe's directory `proto/`, so that the file is imported as
`common/types.proto` and not as `types.proto`.

- A `.proto` file's generated files are named after its path below the
  first import path that holds it: `common/types.pb.h` above.
- A `.proto` file that is below none of the import paths is an error
  naming it.
- Keep a task's import paths in its recipe's directory or below it. A
  task that requires it sees its `.proto` files at their paths below that
  directory (see [Artifacts](../language/artifacts.md)).

### Dependencies of dependencies

The `proto` artifact is transitive, like `headers`: a task sees the
`proto` artifacts of its dependencies' dependencies too, except through a
private dependency. Suppose `a.proto` imports `b.proto` of the task `b`,
which imports `c.proto` of the task `c`. The task `a` requires only `b`,
and its job runs protoc with `-I` for the `.proto` files of both `b` and
`c`.

### What a job can't import

A `.proto` file's imports resolve only against the task's own import
paths and those of the `proto` artifacts it sees. A `.proto` file in
another task's directory that no such artifact publishes isn't readable
by the job, even if the task requires that task. Importing it fails the
job with protoc's error, which names the import as not found.

A wide import path doesn't change that. Of the `.proto` files below its
import paths, the job reads only those in the task's directory. So
`import_paths = [".."]` reaches the files of other directories only
through the `proto` artifacts the task sees.

## protoc and the plugins

The rules run protoc and up to five plugins: `grpc_cpp_plugin`,
`protoc-gen-go`, `protoc-gen-go-grpc`, `protoc-gen-prost` and
`protoc-gen-tonic`. Where do these programs come from?

By default each is a **host program**: a program installed on the machine
that runs the job, found on that machine's `PATH`. Jolt has a builtin
host program of each of these names. So by default protoc and the plugins
you use must be installed, on your machine and on any worker that runs
the job.

Each program is also a [tool param](../rules/tools-and-hosts.md#tool-params)
of the rule, named after the program: `protoc`, `grpc_cpp_plugin` and so
on. A tool param lets a task choose the program. A task can therefore use
a program that its workspace builds, instead of an installed one. Set the
param in the rule's use block, or in the task body as
`protobuf.<param>`:

```jolt
task api {
  pb = use rule.protobuf.cxx {
    protos = ["api.proto"]
    protoc = task protobuf.protoc@exec
  }
  protobuf.grpc_cpp_plugin = task grpc.plugin@exec
}
```

Here protoc is the program of the task `protobuf.protoc`, and the gRPC
plugin that of the task `grpc.plugin`. `@exec` builds each for the
platform the job runs on, which matters when the build cross-compiles
([Tasks, parameters and dependencies](../language/tasks.md)). The
`protobuf.generate` job then waits for the jobs that produce the `bin`
artifact of that task, and runs the program from it.

## Errors and caching

- A `.proto` file that doesn't compile fails the job with protoc's
  messages, which name the file by its workspace path and the line:
  `api/api.proto:3:31: Expected field number.`
- An empty `protos` is an error naming the task.
- A host program that isn't on the machine fails the job, with an error
  naming it.
- The job is found in the cache until something its fingerprint covers
  changes. The fingerprint covers:
    - the task's `.proto` files;
    - those of its dependencies' `proto` artifacts;
    - every `.proto` file below its import paths, which the task's files
      may import;
    - the params;
    - the identities of protoc and of the plugins it runs, so that
      another version of protoc generates the code again.
