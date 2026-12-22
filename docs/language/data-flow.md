# How values reach rules

A task doesn't run anything itself. It collects values, and the **rules**
it uses turn those values into **jobs**, the steps that Jolt runs. Jobs
produce artifacts, which the rules of other tasks read:

```text
task values ──> rule params ──> jobs ──> artifacts ──> dependent tasks' rules
```

This page is about the first arrow: how a value you write in a task ends
up as a rule's param, what a name like `cxx.sources` means, how to give a
value to one rule only, and how one rule hands its output to the next rule
of the same task. It builds on
[Tasks, parameters and dependencies](tasks.md).
[Named artifacts and dependencies](artifacts.md), the next page, covers
the last arrow, and [Rules and jobs](../rules/writing-rules.md) shows how
a rule declares jobs.

!!! note "The example"
    This page starts from `examples/tutorial/tasks/` in the Jolt repository
    and leaves the workspace as `examples/tutorial/data-flow/`. The task
    `hello` now also packs a release: the program and a readme in a
    `tar.gz` archive. That adds `hello/README.txt` and changes
    `hello/jolt.build`.

## What the page adds

Until now every task used one rule. `hello` now uses three, in a chain:

1. `rule.cxx.executable` builds the program, as before.
2. `rule.tree` lays out a directory: the program as `bin/hello`, and a
   readme beside it.
3. `rule.archive` packs that directory into `hello-en.tar.gz`.

`rule.tree` and `rule.archive` ship with Jolt, like the C/C++ rules;
[Staging and packaging](../guide/packaging.md) describes them. The point
here is how the three are connected.

Add the readme:

**`hello/README.txt`**

```text
hello greets you.

  hello [name]          prints a greeting for name (default: world)
  hello --shout [name]  prints it in upper case
  hello --version       prints the version of the greet library
```

And change the task `hello`. `default` stays as it was:

**`hello/jolt.build`**

```jolt
# An executable that links the greet library, and a release of it: the
# program and its readme in a tar.gz archive.
task hello {
  # The language hello greets in.
  param lang: string in ["en", "sv"] = "en"
  requires = [greet { lang = lang }]
  exe = use rule.cxx.executable { sources = ["main.cpp"] }
  layout = use rule.tree {
    files = {
      "bin/hello" = exe.program,
      "README.txt" = "README.txt",
    }
  }
  use rule.archive {
    dir  = layout.dir
    name = "hello-${lang}"
  }
  cxx.warnings   = "all"
  cxx.optimize   = "speed"
  cxx.debug_info = false
  resources cxx.link {
    memory  = 512 MiB
    timeout = 2 min
  }
}

# What a bare "jolt build" builds: the program and the tests.
task default {
  requires = [hello, greet.test]
}
```

Build it and look into the archive:

```console
$ jolt build
succeeded index . (0.0 s)
succeeded hello@linux-amd64-gcc tree (0.0 s)
succeeded hello@linux-amd64-gcc archive hello-en.tar.gz (0.0 s)
build succeeded in 0.1 s
$ tar tzf .jolt/out/linux-amd64-gcc/hello/dist/hello-en.tar.gz
README.txt
bin/
bin/hello
```

Two jobs ran, `tree` and `archive`. The compile and the link didn't: the
program is built exactly as before, only the recipe says it differently.
The task now has an artifact named `dist` next to `bin`.

## Rules declare params, tasks set them

A rule declares its inputs with `param`, by short names. The builtin
`rule.cxx.executable`, for example, declares `sources`, `defines`,
`optimize`, `warnings` and many more; the
[reference](../reference/builtin-rules.md) lists them for every rule.

A rule also has a **family**: the first part of its name after `rule.`.
`rule.cxx.library` and `rule.cxx.executable` are of the family `cxx`,
`rule.tree` of the family `tree`, `rule.archive` of the family `archive`.

In the body of a task, a param is set by its **task-scope address**,
`<family>.<name>`. That is what you have been writing all along:

```jolt
cxx.warnings   = "all"
cxx.optimize   = "speed"
cxx.debug_info = false
```

"Task scope" means the body of the task itself, as opposed to the inside
of a use block, which comes next. A value set there is offered to every
rule of that family the task uses. If `hello` used two rules of the
family `cxx`, both would get `cxx.warnings = "all"`. That is the reason
for the family prefix: it says which group of rules a value is for, and
lets rules that belong together share settings without repeating them.

A few rules follow from this:

- A param with a default may be left out. A param without one must be set:
  leaving it out is an error naming the rule, the param and the task.
- Assigning a name in the task body that isn't the address of a param of
  a rule the task uses is an error naming the name and its location. This
  catches typos, and it catches short names, which belong in a use block.
  Writing `warnings = "all"` in the body of `hello` gives:

  ```text
  hello/jolt.build:18:3: no rule used by the task "hello" declares "warnings"
  ```

- A value is converted to the param's type, as described in
  [Types and values](types.md). A string in a `list<path>` param becomes a
  path relative to the file the string is written in.
- A workspace rule can't use the family of a builtin rule
  (`rule cxx.tidy` is an error); it has a family of its own, such as
  `rule tidy.run`.

## Values for one rule only

```jolt
exe = use rule.cxx.executable { sources = ["main.cpp"] }
```

A `use` line may have a block, a **use block**. It sets the rule's params
for that rule only, by their **short names**: `sources`, not
`cxx.sources`. The other rules of the task don't see them.

Before this page, `hello` had `cxx.sources = ["main.cpp"]` in its body.
Both forms give the rule the same value, and with one rule of a family
there is nothing to choose between them. A use block is the right place
when a value is meant for one rule and no other, and it is the only place
for a value that comes from another rule of the task, as below.

Inside a use block, `=` sets a param and `+=` adds to the value the block
inherits from task scope, or to the param's default if it inherits none.
A name the rule doesn't declare is an error naming it. With `sorces`
instead of `sources`:

```text
hello/jolt.build:7:35: the rule "cxx.executable" used by the task "hello" declares no param "sorces"
```

A param gets its value from the first of these that has one:

1. the use block's own assignments, and the presets applied in it;
2. task scope;
3. the param's default.

`jolt inspect` shows which one it was for each param. For `hello`:

```console
$ jolt inspect hello
...
Rules
  cxx.executable
    cxx.sources = [hello/main.cpp]  from the use block at hello/jolt.build line 7
...
    cxx.optimize = speed  from the task "hello" at hello/jolt.build line 19
    cxx.debug_info = false  from the task "hello" at hello/jolt.build line 20
...
    cxx.warnings = all  from the task "hello" at hello/jolt.build line 18
...
  tree
    tree.files = {README.txt = hello/README.txt, bin/hello = hello (from hello@linux-amd64-gcc/cxx.executable#1)}  from the use block at hello/jolt.build line 9
  archive
    archive.dir = tree/ (from hello@linux-amd64-gcc/tree#2)  from the use block at hello/jolt.build line 15
...
    archive.name = hello-en  from the use block at hello/jolt.build line 16
...
    program = [hello (from hello@linux-amd64-gcc/cxx.executable#1)]
...
```

`jolt inspect` always prints the address, also for a value that was set by
its short name.

## Provides: one rule feeds the next

```jolt
exe = use rule.cxx.executable { sources = ["main.cpp"] }
layout = use rule.tree {
  files = {
    "bin/hello" = exe.program,
    "README.txt" = "README.txt",
  }
}
use rule.archive {
  dir  = layout.dir
  name = "hello-${lang}"
}
```

A rule can hand values to the rules after it. It **provides** them, by
name: `rule.cxx.executable` provides `program`, the program it links;
`rule.tree` provides `dir`, the directory it lays out. The
[table below](#what-the-builtin-rules-provide) lists what each builtin
rule provides.

To use what a rule provides, assign the `use` line to a name. The name is
a **result**, and its fields are what the rule provides:

- `exe = use rule.cxx.executable { ... }` makes `exe` the result of the
  executable rule, so `exe.program` is the linked program.
- `layout = use rule.tree { ... }` makes `layout.dir` the directory.

A later use block reads them:

- `rule.tree`'s param `files` is a map. Each key is a path in the
  directory to lay out, and each value is what to put there. `"bin/hello"
  = exe.program` puts the program at `bin/hello`; `"README.txt" =
  "README.txt"` puts the workspace file `hello/README.txt` at
  `README.txt`. The first value is a file that a job produces, the second
  a file of the workspace, and the rule takes both.
- `rule.archive`'s param `dir` is the directory to pack: `layout.dir`. Its
  param `name` is the archive's name without the extension, here built
  from the task's parameter, so `hello:lang=sv` gives `hello-sv.tar.gz`.

Passing a result's field also orders the jobs. `exe.program` isn't a file
on disk while the recipe is read; it stands for "the file the link job
will write". The `tree` job, which takes it as an input, therefore waits
for the link, and the `archive` job for the `tree`. You never state an
order; it follows from who reads what.

Some rules for results:

- A result is read only in the use lines after its own, and in the task's
  export blocks and [file blocks](file-blocks.md).
- A result can't have the name of a family of a rule the task uses: a
  result named `tree` next to `rule.tree` is an error asking you to rename
  it, because `tree.files` would be ambiguous.
- The rules run in the order of the `use` lines, which is what makes
  "later" meaningful.

Notice one more thing in the build output above: the task still has its
`bin` artifact, with the program. Assigning a use line to a result changes
nothing about what the rule builds.

## A task body is declarative

All the assignments of a task are collected before any rule runs. Where an
assignment appears relative to the `use` lines doesn't matter: in `hello`,
the `cxx.` lines stand after the three `use` lines and still reach the
executable rule. These two tasks are the same:

```jolt
task a {
  use rule.cxx.library
  cxx.sources = ["a.cpp"]
}

task b {
  cxx.sources = ["a.cpp"]
  use rule.cxx.library
}
```

(These recipes and the ones in the rest of the page illustrate one point
each. They aren't part of the tutorial workspace, and you don't need to
type them in; several use rules the example doesn't have.)

Only the order of the `use` lines themselves matters, because one rule
[provides](#provides-one-rule-feeds-the-next) values to the next.

The rules of one family share their task-scope values on purpose: a task's
`cxx.defines` reaches both `rule.cxx.library` and `rule.cxx.executable`.
Rules of different families never share one. Two rules used by one task
that declare params with the same address and different types are an
error naming both.

## More about use blocks

### Two rules of one family

With two rules of a family in one task, use blocks say which value goes
where:

```jolt
task lib {
  use rule.cxx.library {
    sources  = ["a.cpp"]
    defines += ["LIB"]
  }
  use rule.cxx.executable { sources = ["main.cpp"] }
  cxx.defines = ["API"]
}
```

`rule.cxx.library` receives the sources `["lib/a.cpp"]` and the defines
`["API", "LIB"]`; `rule.cxx.executable` receives `["API"]`. `+=` appends
to the value the block inherits from task scope, or to the param's
default if it inherits none. A name the rule doesn't declare is an error
naming it.

### Reading other values

The right side of an assignment in a use block reads the task body like
any value in the task: the task's params, [results](#provides-one-rule-feeds-the-next)
and task-scope values of any family, by their address. This is how a rule
of one family receives another family's values. A static analysis rule
`rule tidy.run` that declares `sources` and `defines` gets the C/C++
values of the task like this:

```jolt
task net {
  use rule.cxx.library
  use rule.tidy.run {
    sources = cxx.sources
    defines = cxx.defines
  }
  cxx.sources = glob("src/*.cpp")
  cxx.defines = ["NET_STATIC"]
}
```

A task param is forwarded the same way: `use rule.googletest.run { filter
= filter }`. An address read in a use block counts as declared, so the
task may set it even when no rule of its family is used. When the
receiving param is `per_file`, each source's [per-file value](file-blocks.md)
of the address flows into it.

An address that a rule of the task declares but the task never sets has
no value: read on its own (`defines = cxx.defines`), the param keeps the
value it inherits or its default; inside an expression
(`cxx.defines + ["X"]`), the address reads as the receiving param's
default. A param without a default then gets the error that the rule needs
a value. Reading an address that no rule of the task declares, such as
`cxx.defins`, is an error naming it.

A rule can also declare where in task scope a param comes from, with
`from` (see [Rules and jobs](../rules/writing-rules.md#param)): with
`param defines: list<string> from cxx.defines per_file` in `rule tidy.run`,
`use rule.tidy.run` receives the task's `cxx.defines` without a block.

### inherit

By default a use block inherits every task-scope value of its rule's
family. `inherit none` in the block makes it inherit none of them, and
`inherit [std, warnings]` only those params', by short name:

```jolt
task boot {
  use rule.cxx.library {
    inherit [std, warnings]
    sources = ["start.s"]
    defines = ["BOOT"]
  }
  use rule.cxx.executable
  cxx.sources  = ["main.cpp"]
  cxx.defines  = ["APP"]
  cxx.std      = "c++26"
  cxx.warnings = "error"
}
```

The library gets the task's `cxx.std` and `cxx.warnings`, but not its
sources or defines. With `inherit none`, `defines += ["BOOT"]` appends to
the param's default. A block has at most one `inherit` statement, and
naming a param the rule doesn't declare is an error. `inherit` is a
statement, not an assignment, so a param named `inherit` is still set with
`inherit = ...`.

### Presets in a use block

`use preset.<name>` in a use block applies a [preset](presets.md) to that
rule only: the preset's values at the addresses of the rule's params set
those params, before the block's own assignments. Its other values are
ignored, and task scope doesn't change.

## More about provides

A rule hands values to the rules after it with `provide`. The classic use
is a code generator that hands its output to a C++ rule. The rule
`proto.cxx` from the Jolt repository's protobuf example runs `protoc` on
each `.proto` file:

```jolt
rule proto.cxx {
  param protos: list<path>
  tool protoc = task protobuf

  for each p in protos {
    job {
      inputs  = [p]
      outputs = ["gen/", "gen/${p.stem}.pb.cc", "gen/${p.stem}.pb.h"]
      run     = ["${protoc}", "--cpp_out=${out}/gen", "-I", p.dir, p]
    }
  }
  provide sources += outputs(".pb.cc")
  provide headers += outputs(".pb.h")
  provide incpaths += outputs("gen/")
}
```

A rule provides values by short names, into its own family only: a rule
of the family `proto` can't write `cxx.sources`. A task assigns the use to
a result, whose fields are what the rule provides, and passes them to the
C++ rule in its use block, field by field (`sources = pb.sources`) or all
the fields the C++ rule declares at once with `use pb`:

```jolt
task greeting {
  requires = [protobuf]
  pb = use rule.proto.cxx { protos = ["proto/greeting.proto"] }
  use rule.cxx.library { use pb }
  cxx.sources = ["src/greeting.cpp"]
  cxx.headers = ["include/greeting/greeting.h"]
  cxx.libs    = ["pthread"]
  export headers { incpaths = ["include"] }
}
```

`rule.cxx.library` compiles `src/greeting.cpp` and the generated
`greeting.pb.cc`, with the generated directory on its include path. The
compile of `greeting.pb.cc` waits for the `protoc` job that writes it, and
nothing else. The generated files are matched by
[file blocks](file-blocks.md) like any source. A result is read only in the
use lines after its own, and in the task's export blocks
(`export headers { incpaths += pb.incpaths }`) and file blocks.

Without a result, `use rule.proto.cxx` provides into the task-scope values
of its own family, `proto.sources` and so on, which only the later rules of
the family `proto` receive.

### What the builtin rules provide

The builtin rules compose the same way: each provides the files and
directories its jobs produce, named like the fields of the artifacts it
exports.

| Rule | Provides |
| --- | --- |
| `rule.http.get`, `rule.http.post` | `dir`, and with `extract = false` also `file` |
| `rule.git`, `rule.patch` | `dir` |
| `rule.cmake`, `rule.meson`, `rule.autotools` | `install` |
| `rule.oci.pull` | `archive`, `name`, `digest`, `platform` |
| `rule.oci.build` | `archive` (or `rootfs` with `extract = true`), `digest` |
| `rule.cxx.library` | `library`: the files of its `archive` artifact, or with `shared = true` of its `shared` artifact |
| `rule.cxx.executable` | `program` |
| `rule.go.executable`, `rule.rust.executable` | `program`, `cache` (the module cache, or the crates) |
| `rule.go.test`, `rule.rust.test` | `report` (the merged JUnit report), `cache` |
| `rule.googletest.run` | `report`: its JUnit reports, one per program |
| `rule.protobuf.cxx` | `sources`, `headers`, `incpaths` |
| `rule.protobuf.go` | `sources` |
| `rule.protobuf.rust` | `dir` |
| `rule.flatbuffers.cxx` | `sources`, `headers`, `incpaths` |
| `rule.flatbuffers.go` | `sources` |
| `rule.flatbuffers.rust` | `dir` |

A later use line passes such a field to a path param, and its jobs wait for
the job that produces it. The params that name the root of a project,
rather than a file or directory to read, take workspace paths only:
`module` of `rule.go.executable`, `rule.go.test` and `rule.protobuf.go`,
`workspace` of `rule.rust.executable` and `rule.rust.test`, and `context`
and `source` of `rule.oci.build`. Giving one of them a path that a job
produces is an error naming the rule, the param and the line.

```jolt
task zlib {
  src = use rule.http.get {
    url    = "https://zlib.net/zlib-1.3.1.tar.gz"
    sha256 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
    strip  = 1
  }
  p = use rule.patch {
    dir     = src.dir
    patches = ["patches/0001-fix.patch"]
  }
  r = use rule.cmake { srcdir = p.dir }
  use rule.cxx.library {
    sources  = ["extra.c"]
    incpaths = [r.install / "include"]
  }
}
```

Without a result, a builtin rule's fields go into its family's task scope
like any provided value, and a later rule of the family whose param has
the same name receives them: after an unassigned `use rule.oci.pull`, a
`rule.oci.build` gets `oci.platform`, the pulled image's platform. A
provided value that isn't of the type of the param it would reach is an
error naming the param and the use line that provided it. The one
exception is `rule.oci.pull` itself: its `name`, `digest` and `platform`
identify the image it pulls and come only from its own use block, never
from task scope, so a second unassigned `rule.oci.pull` pulls the image
its own block names. Assign the use to a result to keep its fields out of
task scope:

```jolt
task app.image {
  base = use rule.oci.pull {
    image  = "docker.io/library/busybox"
    digest = "sha256:7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c"
    name   = "busybox:1.36"
  }
  use rule.oci.build {
    tags = ["registry.example/app:1.0"]
  }
}
```

There, a `FROM busybox:1.36` of the Dockerfile names the pulled image, and
the build's job waits for the pull's.

## What comes out

Each rule declares jobs from its params, and defines named artifacts, such
as `bin`, `headers`, `archive` and `dist`, from its jobs' outputs. Other
tasks read those artifacts, which is the subject of the next page.

Next: [Named artifacts and dependencies](artifacts.md).
