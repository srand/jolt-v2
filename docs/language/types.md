# Types and values

Every value in a recipe has a type: a string, a number of bytes, a list of
paths. Jolt checks types when it reads a recipe, before anything is built,
so a wrong value is an error with a file and a line and never a strange
compiler invocation. This page shows the types at work in the example and
then lists them all. It builds on [Files and syntax](files-and-syntax.md).

!!! note "The example"
    This page starts from `examples/tutorial/files-and-syntax/` in the Jolt
    repository and leaves the workspace as `examples/tutorial/types/`. It
    changes one file, `hello/jolt.build`: the program is built optimized
    and without debug information, and its link gets a memory and a time
    limit.

## What the page adds

So far `hello` set two params of its rule, a list and a string. Give it
four more values, of four other types:

**`hello/jolt.build`**

```jolt
# An executable that links the greet library.
task hello {
  use rule.cxx.executable
  requires       = [greet]
  cxx.sources    = ["main.cpp"]
  cxx.warnings   = all
  cxx.optimize   = speed
  cxx.debug_info = false
  resources cxx.link {
    memory  = 512 MiB
    timeout = 2 min
  }
}

# What a bare "jolt build" builds.
task default {
  requires = [hello]
}
```

The new lines:

- `cxx.optimize = speed` asks the compiler to optimize for speed. The
  value has no quotes, because it isn't a string: `cxx.optimize` has an
  **enum type**, a type that lists the names its values can be, here
  `off`, `debug`, `speed` and `size`. `speed` is one of those names.
  `cxx.warnings = all`, which the task already had, is a value of the
  same kind: the names of `cxx.warnings` are `default`, `all`, `error`
  and `strict`.
- `cxx.debug_info = false` leaves out debug information. The value is a
  **bool**, `true` or `false`.
- The `resources cxx.link { ... }` block says what the task's link job
  needs. `memory = 512 MiB` is a **size**, a number with a unit of bytes,
  and `timeout = 2 min` is a **duration**, a number with a unit of time.
  Jolt uses them to decide when a job may start and to stop one that
  hangs; [Resources](../rules/resources.md) has the details. `cxx.link` is
  the kind of job the block applies to, the same word you see in the
  build's output.

Build, and look at the values with `jolt inspect`:

```console
$ jolt build
succeeded index . (0.0 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.6 s
$ jolt inspect hello
...
    cxx.sources = [hello/main.cpp]  from the task "hello" at hello/jolt.build line 5
...
    cxx.optimize = speed  from the task "hello" at hello/jolt.build line 7
    cxx.debug_info = false  from the task "hello" at hello/jolt.build line 8
...
```

`hello`'s compile and link ran again, because their commands changed. The
library wasn't touched: these are values of the task `hello` only.

Notice what `jolt inspect` prints for `cxx.sources`: not `main.cpp`, as
you wrote, but `hello/main.cpp`. The string became a **path**, which is
the subject of [Paths](#paths) below.

## The types

| Type | Written as | In the example |
| --- | --- | --- |
| `string` | `"text"`, in double quotes | not yet; `cxx.std = "c++23"` is one |
| `bool` | `true`, `false` | `cxx.debug_info = false` |
| `int` | `0`, `42` | not yet; a `resources` block takes `cpus = 4` |
| `size` | `512 MiB`, `12 GiB`: a number and one of the units `B`, `KiB`, `MiB`, `GiB`, `TiB`, each 1024 times the previous | `memory = 512 MiB` |
| `duration` | `90 s`, `30 min`, `2 h`: a number and one of the units `s`, `min`, `h` | `timeout = 2 min` |
| `path` | a string, as `"main.cpp"` | the elements of `cxx.sources` |
| `list<T>` | `["a.cpp", "b.cpp"]`, `[]`: elements of one type `T`, in brackets | `cxx.sources = ["main.cpp"]`, a `list<path>` |
| `map<string, T>` | `{ LEVEL = "2" }`, `{ "Accept" = "application/zip" }`, `{}`: values of one type `T` under string keys, in braces | not yet; [Tasks, parameters and dependencies](tasks.md) adds one |
| `enum { a, b }` | `a`, `b`: one of the names the type lists, written without quotes | `cxx.warnings = all`, `cxx.optimize = speed`; see [Enum types](#enum-types) below |

Some notes on the table:

- A string can contain `${...}`, which inserts a value into it. That is
  [interpolation](expressions.md#string-interpolation), on the next page.
- A map's entries are ordered by key, whatever order you write them in.
- `requires = [greet]` looks like a list of names, and is one: a list of
  task references, which you write without quotes because they are names
  of tasks and not strings.
- The units are binary and spelled exactly. A decimal unit is an error
  that suggests the binary one, and so is `m` for minutes. Writing
  `512 MB` and `2 m` in the block above gives:

  ```text
  hello/jolt.build:10:15: 512 MB: use 512 MiB
  hello/jolt.build:11:15: 2 m: use 2 min
  ```

You don't declare the type of a value you assign. The param you assign to
has a declared type, `cxx.debug_info` is a `bool`, and the value must fit
it. The [builtin rules reference](../reference/builtin-rules.md) lists
every param of every rule Jolt ships with its type, and `jolt inspect`
shows the values a task ended up with.

## Type checking

Values are checked when a recipe is **evaluated**, that is, when Jolt reads
it and works out the tasks' values, before any job runs. A value whose
type differs from the type a param or an operation expects is an error
naming the file, line and column, the expected type and the actual type.
With `cxx.debug_info = "no"`:

```text
hello/jolt.build:8:20: expected bool, found string
```

A param of an enum type takes only the names its type lists. With
`cxx.optimize = fast`:

```text
hello/jolt.build:7:20: the task "hello": cxx.optimize can't be fast; it is one of off, debug, speed, size
```

And its values are names, not strings. With `cxx.optimize = "speed"`,
the error says what to write instead:

```text
hello/jolt.build:7:20: expected enum { off, debug, speed, size }, found string: an enum type's value is written as its name, speed, without the quotes
```

A string param can list the values it allows too, as `cxx.std` does
(`"c++17"`, `"c++20"`, `"c++23"`, `"c++26"`: not names, so the param
stays a string), and a value outside the list is an error of the same
kind.

Jolt never converts a value silently: `"false"` is a string and not a
bool, and `"4"` is not an int. Operators are strict in the same way: `+`
joins two lists, and strings are joined by interpolation, not with `+`
(see [Expressions and functions](expressions.md)).

## Paths

You write a path as a string. Where a `path` or a `list<path>` is
expected, as for `cxx.sources`, the string becomes a path, and three
things happen to it:

- It is taken **relative to the directory of the file it is written in**.
  `"main.cpp"` in `hello/jolt.build` is the workspace path
  `hello/main.cpp`, which is what `jolt inspect` showed above. A recipe
  therefore never needs to know where in the workspace it is.
- It is **normalized**: `"src/../main.cpp"` is `hello/main.cpp` too.
- It must stay **inside the workspace**. A path that leaves it once
  normalized is an error naming the path and its location. With
  `cxx.sources = ["../../main.cpp"]`:

  ```text
  hello/jolt.build:5:20: the path "../../main.cpp" points outside the workspace
  ```

Because a value keeps the file it was written in, a path set in one file
and used in another, as happens with a [preset](presets.md) or a
[base task](inheritance.md), stays relative to the directory of the file
that wrote it.

A path has four **members**, which you read with a dot. They are useful
when one path is made from another; the next page uses `name`:

| Member | For `src/net/socket.cpp` |
| --- | --- |
| `stem` | `socket` |
| `ext` | `.cpp` |
| `name` | `socket.cpp` |
| `dir` | `src/net` |

## More about types

The rest of this page is reference material for when you need it. Its
recipes illustrate one point each. They aren't part of the tutorial
workspace, and you don't need to type them in; several use features that
later pages introduce.

### Two types for definitions other than tasks

A rule's param may also have the type `tool`, whose value is a program
for the rule's commands: `host.<name>` or `task <task>[@<config>]`. It is a
type of rule params only, not of task params or list elements; see
[Tool params](../rules/tools-and-hosts.md#tool-params).

A class's param may also have the type `list<task>`, a list of task
references written as a `requires` list: `[zlib, codegen@exec, private
openssl]`. It is a type of class params only, not of rule, task or preset
params, lets or map values, and `task` isn't a type on its own; see
[Dependencies as a param](classes.md#dependencies-as-a-param).

### Optional values

A param or a let that may hold no value has an optional type, written `T?`
after a type that isn't a list or a map: `string?`, `bool?`, `int?`,
`size?`, `duration?` or `path?`. Its value is either a value of `T` or
`none`, the literal that stands for no value:

```
rule gen {
  param header: path? = none
  for each h in header != none ? [header] : [] {
    job {
      inputs  = [h]
      outputs = ["x.txt"]
      run     = ["cp", h, "${out}/x.txt"]
    }
  }
}
```

`none` is accepted wherever a value of an optional type is expected: a
param's default, an assignment in a task, a use block, a preset, a class or
an override, a requires entry's binding, and a branch of a condition
(`cond ? p : none`). Assigning `none` clears a value: `gen.header = none` in
a task removes the `gen.header` a preset it uses set. `none` where a value
of a type that isn't optional is expected is a type error (`expected
string, found none`), and only a param of an optional type can be cleared.

A value that may be `none` is used through these operations only:

| Operation | Result |
| --- | --- |
| `x == none`, `x != none` | a `bool` |
| `x ?? y` | `x` unless it is `none`, else `y`, which is evaluated only then |
| `cond ? x : y` | either branch, so `pch != none ? [pch] : []` is a list |

Anything else on a value that is `none` is an error at that place saying
it is none: inserting it into a string, `/`, members such as `.dir`, `+`,
`+=`, `for each`, an element of a list or a map, and an argument of a
function or a param or job field whose type isn't optional.

`T?` is the type of a task's param, a rule's param and a let only: as the
element or value type of a list or a map (`list<path?>`) it is an error,
and so is a list or a map that is optional itself. `none` is a reserved
word: no param, let, loop variable, task, preset, rule, class, component or
configuration may be named `none` or have a name part `none`. The string
`"none"` is an ordinary string. A configuration's `os` may be written
`os = none`, the same as `os = "none"`.

On the command line, an unquoted `none` binds the literal to an optional
param (`jolt build app:pch=none`, `-d app:pch=none`); for a string param it
is the string `none`, and for any other param an error (exit code 2). A
quoted `'none'` is always the string. A task instance bound to `none` is
named with `none`, as in `app:pch=none`, and is a different task instance
from one bound to `""`. `jolt inspect` prints `none`, and with `--json` the
JSON `null`.

A param that isn't optional either has a default or must be set.

### Enum types

Some params take one of a few named choices: a warning level, a build
mode, the format of a report. You can declare such a param as a string and
list the strings it allows, `string in ["default", "all", "extra"]`. An
**enum type** says the same thing with the type itself: `enum { default,
all, extra }` is a type whose only values are the names it lists. The
values are names, not strings, so they are written without quotes, and a
name the type doesn't list is an error that says which names there are.

The builtin rules declare their params of this kind as enum types:
`cxx.warnings` is an `enum { default, all, error, strict }` and
`cxx.optimize` an `enum { off, debug, speed, size }`, which is why the
example writes `cxx.warnings = all`. The
[builtin rules reference](../reference/builtin-rules.md) shows each
param's type. A param whose values aren't all names stays a string that
lists the strings it allows, as `cxx.std = "c++23"`.

Your own rules and tasks can declare enum types too. A rule that takes a
warning level:

```
rule warn {
  param warnings: enum { default, all, extra } = default

  job {
    outputs = ["flags.txt"]
    run     = ["sh", "-c", "echo -W${warnings} > ${out}/flags.txt"]
  }
}
```

and a task that sets it:

```
task checked {
  use rule.warn
  warn.warnings = extra
}
```

`extra` here isn't a param or a local that Jolt looks up. Jolt knows that
`warn.warnings` is of the type `enum { default, all, extra }`, so where a
value for it is written, a single name that the type lists is that value.
This holds in every place that gives the param a value: its default, an
assignment in a task, a use block, a file block, a preset, a class, a
component, an override or a configuration's block, and a binding in
`requires` (`requires = [lib { level = extra }]`). It also holds inside
what such a place may be built from: the branches of a condition (`strict
? extra : all`), the right side of `??`, parentheses, and the elements of
a list or the values of a map whose type has an enum type in it.

A name of the type wins over anything else of that name. If the task
above also had `let extra = "something"`, `warn.warnings = extra` would
still be the enum value `extra`. Any other name is read as usual, which is
how a task passes one enum value on to another param:

```
task checked {
  param level: enum { default, all, extra } = all
  use rule.warn
  warn.warnings = level
}
```

The two types don't have to be the same one. A value of one enum type is
accepted where another is expected whenever the other lists its name, so
`level` above could be declared `enum { all, extra }`.

**What goes wrong, and what Jolt says.** A name the type doesn't list is
an error at the name:

```text
checked/jolt.build:3:19: the task "checked": warn.warnings can't be pedantic; it is one of default, all, extra
```

A string is a type error, and when its text is one of the names, the
error says what to write:

```text
checked/jolt.build:3:19: expected enum { default, all, extra }, found string: an enum type's value is written as its name, extra, without the quotes
```

**What you can do with an enum value.**

| Operation | Meaning |
| --- | --- |
| `warnings == extra`, `warnings != extra` | compares it with a name of its type, or with another enum value |
| `warnings in [all, extra]` | whether it is one of the names in the list |
| `switch warnings { case all, extra { ... } }` | chooses statements by it; the case values are names of the type, written bare, and a case that isn't one of them is an error, as for any switch whose possible values Jolt knows ([Switch](switch.md)) |
| `"-W${warnings}"` | inserted into a string it is its name: `-Wextra` |

The names of a type have no order: there is no `warnings >= all`. Levels
that build on each other are written with a `switch` or with `in`. An
enum value also isn't a string. Giving it to a param of type `string`, or
to a function such as `starts_with`, is a type error; insert it into a
string where you need its name as text.

**Declaring the type.** Each name is an identifier: a letter or `_`
followed by letters, digits and `_`. A type must list at least one name
and can't list one twice. The reserved words `none`, `true` and `false`
can't be names; `default` can. Values that aren't identifiers, such as
`"c++17"` or `"tar.gz"`, can't be names of an enum type either: a param
with such values stays a string with allowed values. An enum type takes no
`in [...]`, since it lists its values itself. It may be the type of a
task's, a rule's or a class's param and of a let, the element type of a
list (`list<enum { address, undefined, thread }>`), the value type of a
map, and optional (`enum { a, b }?`). `jolt fmt` writes it with one space
inside each brace, like a map.

**On the command line** a request and `-d` give the value by its name,
quoted or not: `jolt build checked:level=extra`. A name the type doesn't
list is an error naming the names. The task instance is printed and named
with the name, as in `checked:level=extra`.

An enum value counts in fingerprints as its name, the same as the string
of that text, so changing a param from `string in ["all", "extra"]` to
`enum { all, extra }` rebuilds nothing. `jolt inspect` prints the value
as its name and the type as it is written; with `--json` the value is a
string and the param's `allowed` lists the names. A job written in Python
gets the value as a `str`.

**In a configuration.** A configuration's own attribute, one that you
made up such as `level` below, declares no type, so nothing tells Jolt
which names its value may be. There, a value written as a single name is
an enum value all the same, and Jolt works the type out from the
workspace: it is the names that the configurations give the attribute.

```
config quiet {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  level     = default
}

config loud {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  level     = extra
}
```

`config.level` is of the type `enum { default, extra }` here, in both
configurations, and a task passes it to a param as it would pass a param
of its own:

```
task checked {
  use rule.warn
  warn.warnings = config.level
}
```

`jolt build checked@loud` runs the rule with `-Wextra`, and
`jolt build checked@quiet` with `-Wdefault`. The param's type decides
what it accepts, as before: a configuration with `level = everything`
would be an error in this task, which says that `warn.warnings` is one of
`default`, `all`, `extra`.

Everything in the table above works on `config.level` too. Because the
type is the names the configurations give it, Jolt can tell a misspelt
name from one that just doesn't apply in this configuration:
`config.level == extra` is false in `quiet`, while `config.level == exta`
and `case exta` in a `switch config.level` are errors that name
`default` and `extra`:

```text
checked/jolt.build:3:35: unknown name "exta": it isn't a name of enum { default, extra }, the type of the value it is compared with
```

A list of names works the same way, for a param whose type is a list of
enum values: with `checks = [address, thread]` in a configuration, a
task writes `san.checks = config.checks`. The names of a list and the
names written alone count together as the attribute's type.

Only these two forms are names: the whole value, and an element of a
list written in the config block. A name anywhere else in a
configuration's value, such as in parentheses or as a value of a map, is
the error that the name is unknown, and so is one as the value of `os`,
`arch`, `toolchain` or `sysroot`, which take strings.

### More about paths

A `*.classes` file is the exception to "relative to the file it is written
in": a path written in a [class](classes.md) is relative to the directory
of the component that applies the class, so one class serves components in
many directories.

Rules use a path's members to name outputs after inputs, as in
`outputs = ["${p.stem}.pb.cc", "${p.stem}.pb.h"]` for a file `p`.

A trailing `/`, as a directory a job produces is named, is ignored by
these members: for `tree/`, `name` and `stem` are `tree` and `ext` is
empty; for `out/pkg.d/`, they are `pkg.d`, `pkg` and `.d`, and `dir` is
`out`. The `dir` of a directory at the top of a job's output, such as
`tree/`, is that job's whole output (below).

Paths can also name files that a job produces, such as the generated
sources a code generator provides to a C++ rule; those stay symbolic until
the job runs. See [Rules and jobs](../rules/writing-rules.md).

`dir` keeps the kind of its path. The `dir` of a file a job produces, a
file of a dependency's artifact or one a job of the same task produces, is
the directory that holds it in that job's output, still produced by that
job; for a file at the top of the output, it is the job's whole output. A
job that reads it waits for that job and reads it as that job's output.
That is how the default `import_paths` of the protobuf rules,
`[for p in protos: p.dir]`, finds a `.proto` file a job generates:

```
task api {
  pg = use rule.gen.proto      # a rule of the workspace whose job writes gen/api.proto
  pb = use rule.protobuf.cxx { protos = pg.protos }
}
```

Here `pb`'s import path is the directory `gen` of `pg`'s job's output, not
a directory `api/gen` of the workspace.

### The path operator

`p / s` is the path below the path `p` that the string `s` names. `s` is
relative and `/`-separated, and may hold several parts:

```
task blake3 {
  use rule.cmake
  requires     = [blake3_src]
  cmake.srcdir = blake3_src.download.dir / "c"
}
```

The result keeps the kind of `p`. Below a directory of a dependency's
artifact, such as `blake3_src.download.dir`, or of a job's output, such as
`r.install` of `r = use rule.cmake`, it is a directory or file inside that
artifact; below a workspace path, it is a workspace path:
`dir / "build/cmake"`.

`/` applies left to right, so `p / "a" / "b"` is `p / "a/b"`, and it binds
tighter than `+`, the comparisons and `&&` and `||`:
`[p / "a"] + [p / "b"]` needs no parentheses. `jolt fmt` writes it with one
space on each side.

Each of these is an evaluation error naming the location of the `/`:

| Written | Why |
| --- | --- |
| `p / "/usr/include"` | The right side is absolute. |
| `p / ""`, `p / "a//b"`, `p / "a/"` | The right side is empty or has an empty part. |
| `p / "../c"` | The right side has a `..` part: `/` names a path below `p`. |
| `p / p`, `p / 1` | The right side isn't a string (`expected string, found path`). |
| `"src" / "a"` | The left side isn't a path. |

Evaluation reads no files, so it doesn't check that `p / s` exists. A job
whose input names a path that doesn't exist fails, with an error naming the
job, the path and, for a path into a dependency's artifact, the dependency
and its artifact:

```
blake3@linux-amd64-gcc cmake.configure: the artifact "download" of the dependency "blake3_src" has no "tree/cc/"
```

Next: [Expressions and functions](expressions.md).
