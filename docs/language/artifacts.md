# Named artifacts and dependencies

The last page followed a value from a task into a rule. This one follows
the results out again: what a task **publishes**, and how the tasks that
require it get hold of it. It explains what `export headers` in `greet`
really does, why `hello` links `libtext.a` without mentioning `text`, and
how one task reads a single file of another. It builds on
[How values reach rules](data-flow.md).

!!! note "The example"
    This page starts from `examples/tutorial/data-flow/` in the Jolt
    repository and leaves the workspace as `examples/tutorial/artifacts/`.
    Packing the release moves out of `hello` into a task of its own,
    `hello.dist`, which reads the program from `hello`. `greet` tells the
    tasks that require it that it has `Shout`, through a define. That
    changes `hello/jolt.build`, `greet/jolt.build` and `hello/main.cpp`.

## What the page adds

**A task for the release.** On the last page, `hello` both built the
program and packed it. Every build of `hello` then also packs, which is
wasteful when you only want to run the program. Now that tasks can read
each other's artifacts, packing gets its own task.

Replace the recipe. `hello` is as it was before the last page, with
`cxx.sources` in its body; `hello.dist` is new:

**`hello/jolt.build`**

```jolt
# An executable that links the greet library.
task hello {
  # The language hello greets in.
  param lang: string in ["en", "sv"] = "en"
  use rule.cxx.executable
  requires       = [greet { lang = lang }]
  cxx.sources    = ["main.cpp"]
  cxx.warnings   = "all"
  cxx.optimize   = "speed"
  cxx.debug_info = false
  resources cxx.link {
    memory  = 512 MiB
    timeout = 2 min
  }
}

# A release of hello: the program and its readme in a tar.gz archive.
task hello.dist {
  requires = [hello]
  layout = use rule.tree {
    files = {
      "bin/hello" = hello.bin.program,
      "README.txt" = "README.txt",
    }
  }
  use rule.archive {
    dir  = layout.dir
    name = "hello"
  }
}

# What a bare "jolt build" builds: the program and the tests.
task default {
  requires = [hello, greet.test]
}
```

**A define for the users of greet.** In `greet/jolt.build`, the one-line
`export headers` block of the task `greet` becomes:

**`greet/jolt.build`** (part)

```jolt
  export headers {
    incpaths = ["include"]
    defines  = ["GREET_HAS_SHOUT"]
  }
```

And `hello/main.cpp` offers `--shout` only when the library says it has
it:

**`hello/main.cpp`** (part)

```cpp
#ifdef GREET_HAS_SHOUT
    if (name == "--shout") {
        std::cout << greet::Shout(argc > 2 ? argv[2] : "world") << "\n";
        return 0;
    }
#endif
```

Build the release:

```console
$ jolt build hello.dist
succeeded index . (0.0 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.3 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
succeeded hello.dist@linux-amd64-gcc tree (0.0 s)
succeeded hello.dist@linux-amd64-gcc archive hello.tar.gz (0.0 s)
build succeeded in 0.5 s
$ tar tzf .jolt/out/linux-amd64-gcc/hello.dist/dist/hello.tar.gz
README.txt
bin/
bin/hello
```

## Named artifacts

A task publishes its results as **named artifacts**. Each is a group of
files with a name, and with **fields** that describe it. Which artifacts a
task has depends on its rules:

| Rule | Named artifacts |
| --- | --- |
| `rule.cxx.library` | `headers`, and `archive` (or `shared`, for a shared library) |
| `rule.cxx.executable` | `bin` |
| `rule.archive` | `dist` |

`jolt inspect` lists a task's artifacts with their fields. For `greet`:

```console
$ jolt inspect greet
...
Artifacts
  archive
...
    files = [libgreet.a (from greet@linux-amd64-gcc/cxx.library#2)]
    libs = []
...
  headers
    defines = [GREET_HAS_SHOUT]
    files = [greet/include/greet/greet.h]
    incpaths = [greet/include]
```

Read the `headers` artifact as "what someone needs in order to compile
against this library": the header files, the include directories, and
macros to define. Read `archive` as "what someone needs in order to link
it": the library file.

The split has a purpose. Each named artifact is produced by the jobs that
make it and is cached on its own, so a job that needs only the headers of
a library never waits for its archive. That is why, in Getting started,
`hello`'s compile ran before `libgreet.a` existed.

The [reference](../reference/builtin-rules.md) lists the artifacts and
fields of every builtin rule.

## Adding to an artifact with export

```jolt
export headers {
  incpaths = ["include"]
  defines  = ["GREET_HAS_SHOUT"]
}
```

`export <name> { ... }` in a task adds to a named artifact that one of its
rules defines. `rule.cxx.library` defines `headers`, with the header files
the task listed in `cxx.headers`; the task's export block fills in two more
fields:

- `incpaths`: directories to put on the include path. The value takes the
  field's type, so `"include"` becomes the path `greet/include`.
- `defines`: macros to define.

Both apply to every compile of every task that requires `greet`. That is
the difference from `cxx.defines` in the task's body, which applies to
`greet`'s own compiles only. `GREET_HAS_SHOUT` is defined when `main.cpp`
is compiled, because `hello` requires `greet`; `GREET_WORD` isn't, because
it is one of `greet`'s own `cxx.defines`.

The rule sees the task's export blocks too: a C/C++ library's own compiles
use the include paths and defines of its `headers` export. That is why
`greet.cpp` can write `#include "greet/greet.h"`.

An export block can also define an artifact that no rule of the task
defines, and it may hold [switch](switch.md) blocks, to export other
values in other configurations.

## How rules read dependencies: deps

`hello` requires `greet`, and gets its include path and its library
without asking for either. The rule does the asking. A rule reads the
artifacts of its task's dependencies as `deps.<artifact>.<field>`,
collected over all of the task's `requires` entries, in dependency order.
`rule.cxx.executable`:

- compiles with `deps.headers.incpaths` and `deps.headers.defines`, which
  is how `main.cpp` gets `-I` for `greet/include` and `-DGREET_HAS_SHOUT`;
- links `deps.archive.files`, which is how the program gets `libgreet.a`.

A job waits only for the dependency artifacts that its rule reads. A
compile reads `deps.headers`, so it waits for the dependencies' headers; a
link reads `deps.archive`, so it waits for their archives.
[Rules and jobs](../rules/writing-rules.md) shows `deps` from the rule's
side.

### Transitive artifacts and private dependencies

`hello` requires `greet`, and `greet` requires `text`. `hello`'s link gets
`libtext.a` as well, because the `headers` and `archive` artifacts are
**transitive**: a task sees those of its dependencies' dependencies too,
in the right order for linking.

A **private** dependency isn't passed on. `requires = [private text]` in
`greet` would mean: `greet` itself sees `text`, but a task that requires
`greet` sees nothing of it, neither its headers nor its archive.

For a static library like `greet` that is too much. Try it: write
`private text` in `greet`'s `requires` and build. `greet` still builds,
but the programs fail to link:

```text
failed hello@linux-amd64-gcc cxx.link hello (0.1 s)
... undefined reference to `text::Upper(...)'
collect2: error: ld returned 1 exit status
hello@linux-amd64-gcc cxx.link hello: the command exited with code 1
```

`libgreet.a` calls `text::Upper`, a static library doesn't contain the
libraries it uses, and the link of `hello` no longer gets `libtext.a`.
Change the line back to `requires = [text]`.

A private dependency fits where the dependency is used up inside the
task: a shared library that links the dependency into itself, a
header-only helper that the task's own sources include but its headers
don't, a tool. [C and C++](../guide/cxx.md) shows a shared library with a
private dependency.

Not every artifact is transitive. `headers`, `archive`, `cmake`, `proto`
(see [Protocol buffers](../guide/protobuf.md)) and `flatbuffers` (see
[FlatBuffers](../guide/flatbuffers.md)) are. Others, such as `bin`, `dist`
and `download`, never are: only tasks that require the producing task
directly see them.

## Reading one dependency in a task: `<task>.<artifact>.<field>`

```jolt
task hello.dist {
  requires = [hello]
  layout = use rule.tree {
    files = {
      "bin/hello" = hello.bin.program,
      "README.txt" = "README.txt",
    }
  }
```

`deps` is for rules, and collects over all dependencies. A task's body
can read one field of one named artifact of one dependency, by writing
the three names with dots: `hello.bin.program` is the field `program` of
the artifact `bin` of the task `hello`. It has the field's own type, here
a file, and isn't collected into a list.

On the last page the same place held `exe.program`, a
[result](data-flow.md#provides-one-rule-feeds-the-next) of a rule of the
same task. The two forms do the same thing at different distances: a
result reads what an earlier rule of this task provides, and
`<task>.<artifact>.<field>` reads what another task publishes.

The dependency must be **direct**: `hello` is in `hello.dist`'s own
`requires`. As with a result, reading the field orders the jobs: the
`tree` job of `hello.dist` waits for `hello`'s link, and for nothing else
of `hello`.

`hello.dist` requires plain `hello`, so it packs the English program. It
has no parameter of its own; `requires = [hello { lang = lang }]` and a
`param lang` would give it one, exactly as `hello` passes its own on to
`greet`.

More rules:

- A dotted task name is resolved by the longest match: with
  `requires = [jolt, jolt.lib]`, `jolt.lib.headers.incpaths` reads the
  headers of `jolt.lib`.
- A `requires` entry added by a [class or component](classes.md) counts as
  direct.
- Rules can't use this form; a rule reads `deps.<artifact>.<field>`.

Each of these is an error naming its location:

- the task exists but isn't in `requires`;
- the dependency has no artifact of that name. The error lists the
  artifacts it has; for `hello.exe.program`:

  ```text
  hello/jolt.build:22:30: the dependency "hello" of "hello.dist" has no artifact "exe"; its artifacts are "bin", "debug" and "lib"
  ```

- the artifact has no such field. The error lists its fields; for
  `hello.bin.progam`:

  ```text
  hello/jolt.build:22:30: the artifact "bin" of "hello" has no field "progam"; its fields are "coverage", "files", "notes", "program", "sanitizers" and "sources"
  ```

- the same task is a direct dependency through two `requires` entries.

Because a dependency's name becomes readable in the task body, a
dependency may not be named like something else the body can read: the
task-scope address of a param of the task's rules (a task `cmake.srcdir`
next to `rule.cmake`), a [result](data-flow.md#provides-one-rule-feeds-the-next)
of the task, `deps`, `exports` or `config`; nor may its first part be one
of those. Such a clash is an error naming the dependency, the other name
and the location of the `requires` entry.

## More about export blocks

The recipes in this section and the one after it illustrate one point
each. They aren't part of the tutorial workspace, and you don't need to
type them in.

An export block reads the task's task-scope values by their address, as a
use block does:

```jolt
task net {
  use rule.cxx.library
  cxx.defines = ["NET_STATIC"]
  export headers { defines += cxx.defines }
}
```

The value is the one the task's own statements give the address (its
body, the presets it applies, its classes, components, base tasks and
overrides), wherever they are written, before or after the export block.
It doesn't include what a rule provides into task scope, what a use block
gives its rule, or a file block's per-file values; read a value a rule
provides through a [result](data-flow.md#provides-one-rule-feeds-the-next)
instead. If the task doesn't set the address, `defines += cxx.defines`
adds nothing, and inside an expression, as in `cxx.defines + ["X"]`, the
address reads as the default of the param that declares it. An address no
rule the task uses declares, and that the task doesn't set, is an error.

## A downloaded source tree

The typical use of `<task>.<artifact>.<field>` in larger builds is
building a source tree that another task downloads:

```jolt
task protobuf_src {
  use rule.http.get
  http.url    = "https://github.com/protocolbuffers/protobuf/releases/download/v21.12/protobuf-cpp-3.21.12.tar.gz"
  http.sha256 = "4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460"
  http.strip  = 1
}

task protobuf {
  use rule.cmake
  requires     = [protobuf_src]
  cmake.srcdir = protobuf_src.download.dir
  cmake.libs   = ["protobuf"]
}
```

`protobuf_src.download.dir` is the path of the unpacked tree in the
`download` artifact of `protobuf_src`. The configure job of `protobuf` waits
for that artifact only, and the fingerprint of the job that produced it is
part of its fingerprint.

Next: [Switch and configuration reads](switch.md).
