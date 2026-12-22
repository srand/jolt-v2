# FlatBuffers

Jolt generates code from FlatBuffers schemas with the builtin rules
`rule.flatbuffers.cxx`, `rule.flatbuffers.go` and
`rule.flatbuffers.rust`. They run flatc, the FlatBuffers compiler, for a
task's `.fbs` schemas, with gRPC services if you ask for them. Read this
page when your C++, Go or Rust code uses types defined in `.fbs` files.
Nothing generated is checked in: the code is generated during the build,
and cached.

The rules work like the [protobuf rules](protobuf.md). They only generate
code and compile nothing. A task that uses one needs a second rule, of
the language, that compiles what the first generated: `rule.cxx.library`,
`rule.go.executable`, `rule.rust.executable` and so on. The page
therefore builds on [C and C++](cxx.md), [Go programs](go.md) and
[Rust programs](rust.md).

The generated files get from the first rule to the second through a
**result**. A task can assign a use line to a name, as in
`fb = use rule.flatbuffers.cxx { ... }`. The name `fb` is then the rule's
result, and its fields (`fb.headers`, `fb.incpaths` ...) are the values
the rule provides. Later use lines of the same task read them.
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

Example: `examples/flatbuffers` in the Jolt repository generates C++ and Go from one schema.

## C++

```jolt
# msg/jolt.build
task msg {
  fb = use rule.flatbuffers.cxx { schemas = ["monster.fbs"] }
  use rule.cxx.library { use fb }
  requires = [syslib.flatbuffers]
  export headers { incpaths += fb.incpaths }
}
```

This task generates a C++ header from `msg/monster.fbs`, for itself and
for the tasks that require it. Line by line:

- **`fb = use rule.flatbuffers.cxx { schemas = ["monster.fbs"] }`**
  generates the code. One `flatbuffers.generate` job runs `flatc --cpp`
  for all of `schemas`, and writes `monster_generated.h` into the
  directory `cpp/` of its output. The result `fb` has three fields:
  `sources` (the generated `.cc` files, of which there are none without
  gRPC), `headers` (the `_generated.h` files) and `incpaths` (their
  directory).
- **`use rule.cxx.library { use fb }`** hands the generated code to the
  C++ rule. `use fb` in the library's use block passes every field of
  `fb` that the library declares as a param.
- **`requires = [syslib.flatbuffers]`** makes the FlatBuffers headers,
  which the generated header includes, a dependency. Jolt doesn't provide
  them: the task declares them itself, as a
  [system library](system-libraries.md). A system library is declared in
  a `*.rules` file of the workspace's rules directory, for example by a
  pkg-config module: `syslib flatbuffers { pkgconfig = "flatbuffers" }`.
  Their version must be flatc's: the generated header checks it.
- **`export headers { incpaths += fb.incpaths }`** adds the generated
  header's directory to the task's `headers` artifact. The tasks that
  require `msg` can then include `monster_generated.h`.

flatc runs without `--gen-object-api` and its other code options. The
param `flags` passes them: `flags = ["--gen-object-api"]`.

### gRPC

With `grpc = true`, flatc runs with `--grpc`. For a schema that declares
an `rpc_service`, it writes `monster.grpc.fb.cc` and `monster.grpc.fb.h`
beside the header, and they are in the same result fields. For a schema
that declares none, it writes no such files.

The task then also requires gRPC's library
(`syslib grpc { pkgconfig = "grpc++" }`) and protobuf
(`syslib protobuf { pkgconfig = "protobuf" }`), which the generated gRPC
code uses:

```jolt
task msg {
  fb = use rule.flatbuffers.cxx {
    schemas = ["monster.fbs"]
    grpc    = true
  }
  use rule.cxx.library { use fb }
  requires = [syslib.flatbuffers, syslib.grpc, syslib.protobuf]
  export headers { incpaths += fb.incpaths }
}
```

Jolt has to know which files a job writes before the job runs. So with
`grpc = true`, it reads the `rpc_service` declarations of the schemas
when it evaluates the task.

This has one consequence. With `grpc = true`, the schemas must be files
of the workspace, which Jolt can read at evaluation. A schema that a job
produces doesn't exist yet at that point. It is an evaluation error
naming the schema and the param `grpc`, whether the job is the task's
own (an output of a rule of yours that generates schemas, such as a
`rule.gen.fbs`) or a dependency's (a file of its artifact). The same
holds for `rule.flatbuffers.go`.

## Go

```jolt
# svc/jolt.build
task svc {
  fb = use rule.flatbuffers.go {
    schemas = ["msg/monster.fbs"]
    package = "msg"
  }
  use rule.go.executable { sources = fb.sources }
}
```

This task generates Go code for `svc/msg/monster.fbs` and builds it into
the program together with the module's own Go files. The Go module is the
recipe's directory, `svc/`, which holds `go.mod`.

What the first use does:

- The job runs `flatc --go --gen-onefile --go-namespace msg`. That gives
  one file per schema, `monster_generated.go`, in the Go package named
  after the last element of `package`, whatever the schema's namespace
  is. `flags` can name another package:
  `flags = ["--go-namespace", "main"]`.
- `package` is the directory of the Go package that the generated files
  belong to. It is written relative to the recipe's directory, and must
  be the module (the directory that holds `go.mod`) or a directory below
  it.
- The result's `sources` holds `msg/monster_generated.go`, by its path
  below the module.

What the second use does:

- `sources = fb.sources` passes the generated files to
  `rule.go.executable`. That rule and `rule.go.test` add their `sources`
  to their packages through `go build -overlay`, as if they were files of
  the directory `svc/msg`. Nothing is written into your workspace. See
  [Go programs](go.md).

One thing must be in place outside the recipe. The Go FlatBuffers
runtime, `github.com/google/flatbuffers` (and `google.golang.org/grpc`
with gRPC), comes from the module's `go.mod` and `go.sum`, like any
module: `require github.com/google/flatbuffers v25.12.19+incompatible`.
Without it, the generated code doesn't build, and the build fails with go
build's error.

### A module that isn't the recipe's directory

The rule's param `module` is the directory that holds `go.mod`, by
default the recipe's directory, as for
[rule.protobuf.go](protobuf.md#go). It is declared `from go.module`,
which means that it takes the value of `go.module` in the task body. That
is the same value that sets the module of `rule.go.executable` and
`rule.go.test`, so one line sets it for all of them.

With the module in `svc/go`, the task sets `go.module = "go"` and
`package = "go/msg"`. `fb.sources` then holds `msg/monster_generated.go`,
the file's path below the module `svc/go`.

A `package` that isn't the module or below it is an evaluation error
naming the task, the package and the module.

### gRPC in Go

With `grpc = true`, flatc also writes `<service>_grpc.go` for each
`rpc_service`, such as `msg/Greeter_grpc.go`.

flatc names that file's Go package after the last element of the schema's
namespace, not after `--go-namespace`. The two must agree, or the package
would hold files of two package names. So with `grpc = true`, each schema
that declares an `rpc_service` must have a namespace whose last element
is the Go package's name. That name is the one `--go-namespace` in
`flags` gives, or else the last element of `package`. For the package
`msg`, `namespace game.msg;` and `namespace msg;` are both right.

- A schema whose namespace ends otherwise, such as `game.data`, is an
  evaluation error naming the schema, the namespace and the package.
- A schema that declares no namespace is an evaluation error naming the
  schema.
- Schemas without an `rpc_service` have no gRPC code, and their namespace
  isn't checked.

## Rust

```jolt
# tool/jolt.build
task tool {
  fb = use rule.flatbuffers.rust { schemas = ["msg/monster.fbs"] }
  use rule.rust.executable { generated = [fb.dir] }
}
```

```rust
// tool/src/main.rs
include!(concat!(env!("JOLT_GENERATED_DIR"), "/monster_generated.rs"));
```

The task generates Rust code for `tool/msg/monster.fbs` into a directory,
and hands that directory to the cargo build. The Rust source then
includes the generated file from the directory, whose path cargo gets in
the environment variable `JOLT_GENERATED_DIR`.

- The job runs `flatc --rust` into one directory, `rust/` of its output,
  which holds `monster_generated.rs`.
- flatc writes no gRPC code for Rust: with `grpc = true` it only warns.
- The result's `dir` is that directory. `rule.rust.executable` and
  `rule.rust.test` take it as `generated`. Their job sees it read-only,
  and cargo, build scripts and rustc see its path as
  `JOLT_GENERATED_DIR`. See [Rust programs](rust.md).
- The Rust FlatBuffers runtime, the crate `flatbuffers`, comes from the
  Cargo workspace's `Cargo.lock`, like any crate. Its version must be
  flatc's.

## Includes between tasks

A schema often includes another that belongs to a different task. The
including task's job must then be able to read the included schema, and
flatc must be told where to find it. The `flatbuffers` artifact does
both.

Each FlatBuffers rule publishes the artifact `flatbuffers`, with the
schemas and their include paths. A task that requires another task gets
that task's `flatbuffers` artifact: its include paths are added to the
task's own, and the task may include its schemas. The job still generates
code only for the task's own `schemas`.

```jolt
# fbs/jolt.build: fbs/common/vec.fbs, included as "common/vec.fbs"
task common {
  fb = use rule.flatbuffers.cxx {
    schemas       = ["common/vec.fbs"]
    include_paths = ["."]
  }
  use rule.cxx.library { use fb }
  requires = [syslib.flatbuffers]
  export headers { incpaths += fb.incpaths }
}
```

```jolt
# msg/jolt.build: monster.fbs has include "common/vec.fbs";
task msg {
  fb = use rule.flatbuffers.cxx { schemas = ["monster.fbs"] }
  use rule.cxx.library { use fb }
  requires = [syslib.flatbuffers, common]
  export headers { incpaths += fb.incpaths }
}
```

The task `common` generates the code of `vec.fbs`. The task `msg`
requires `common`. That gives it two things: `common`'s `flatbuffers`
artifact, so that `include "common/vec.fbs";` resolves when flatc runs
for `monster.fbs`, and `common`'s `headers` artifact, which has the
generated header of `vec.fbs`.

`include_paths` are flatc's `-I` directories. By default they are the
directories of `schemas`. `common` above sets `include_paths = ["."]`,
its recipe's directory `fbs/`, so that the schema is included as
`common/vec.fbs`.

flatc names a schema's generated files after its file name alone, without
its directory. `monster_generated.h` therefore includes
`vec_generated.h`, and the compiler finds that header through the
`incpaths` that `common` exports.

### Dependencies of dependencies

The `flatbuffers` artifact is transitive, like `headers`: a task sees the
`flatbuffers` artifacts of its dependencies' dependencies too, except
through a private dependency. Suppose `a.fbs` includes `b.fbs` of the
task `b`, which includes `c.fbs` of the task `c`. The task `a` requires
only `b`, and its job runs flatc with `-I` for the schemas of both `b`
and `c`.

### What a job can't include

Of the `.fbs` files below its include paths, the job reads only those in
the task's directory. An include path outside it, such as `".."`, reaches
only the schemas of the `flatbuffers` artifacts the task sees. Another
task's schemas that no such artifact publishes aren't readable, and
including one fails the job with flatc's error.

## flatc

Where does flatc come from? By default it is the builtin **host program**
`flatc`: a program installed on the machine that runs the job, found on
that machine's `PATH`. So by default flatc must be installed, on your
machine and on any worker that runs the job.

flatc is also a [tool param](../rules/tools-and-hosts.md#tool-params) of
the rules, named `flatc`. A tool param lets a task choose the program. A
task can therefore use a flatc that its workspace builds, instead of an
installed one. Set the param in the rule's use block, or in the task body
as `flatbuffers.flatc`:

```jolt
task msg {
  fb = use rule.flatbuffers.cxx { schemas = ["monster.fbs"] }
  flatbuffers.flatc = task flatbuffers.flatc@exec
}
```

Here flatc is the program of the task `flatbuffers.flatc`. `@exec` builds
it for the platform the job runs on, which matters when the build
cross-compiles
([Tasks, parameters and dependencies](../language/tasks.md)).

## Errors and caching

- A schema that doesn't compile fails the job with flatc's messages,
  which name the file by its workspace path and the line:
  `msg/monster.fbs:3: 31: error: expecting: ; instead got: hp`.
- An empty `schemas` is an error naming the task.
- With `grpc = true`, a generated schema is an evaluation error. So is,
  for Go, a schema with an `rpc_service` whose namespace doesn't end in
  the package's name, or that has no namespace (see above).
- A host program that isn't on the machine fails the job, with an error
  naming it.
- The job is found in the cache until something its fingerprint covers
  changes. The fingerprint covers:
    - the task's schemas;
    - those of its dependencies' `flatbuffers` artifacts;
    - every `.fbs` file of the task's directory below its include paths,
      which the task's schemas may include;
    - the params;
    - the identity of flatc, so that another version of flatc generates
      the code again.
