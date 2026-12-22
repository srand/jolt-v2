# Expressions and functions

The right-hand side of an assignment is an **expression**: something that
has a value. So far the tutorial's expressions were literals, such as
`"all"`, and one function call, `glob("src/*.cpp")`. This page adds the
rest: values with names, strings built from values, lists that are
filtered, and the functions Jolt provides. It builds on
[Types and values](types.md).

Expressions are small on purpose. There are no functions you can define
and no loops other than over a list, so evaluating a recipe always
finishes and always gives the same result on every machine. That is what
lets Jolt cache results safely; [No hidden inputs](hermetic.md) comes back
to it.

!!! note "The example"
    This page starts from `examples/tutorial/types/` in the Jolt repository
    and leaves the workspace as `examples/tutorial/expressions/`. The
    library gets a version number, which the program can print, and a test
    program, `greet.test`. That changes both recipes and the C++ files, and
    adds `greet/src/greet_test.cpp`.

## What the page adds

Two things, each of which needs an expression.

**A version.** The library gets a function `Version()` that returns its
version, and `hello --version` prints it. The version number is written
once, in the recipe, and reaches the C++ code as a preprocessor define.

**A test.** A small program checks that `greet::Hello` returns what it
should. Its source lies next to the library's, in `greet/src/`, so the
library must now leave it out of its own sources.

First the C++. The header declares the new function:

**`greet/include/greet/greet.h`**

```cpp
#pragma once

#include <string>

namespace greet {

// A greeting for name.
std::string Hello(const std::string& name);

// The version of the library, such as "1.2.0".
std::string Version();

}  // namespace greet
```

The source returns `GREET_VERSION`, a macro that the recipe will define:

**`greet/src/greet.cpp`**

```cpp
#include "greet/greet.h"

namespace greet {

std::string Hello(const std::string& name) { return "Hello, " + name + "!"; }

std::string Version() { return GREET_VERSION; }

}  // namespace greet
```

The test is a program that exits with 0 when everything is as expected:

**`greet/src/greet_test.cpp`**

```cpp
#include <iostream>

#include "greet/greet.h"

// Returns 1 and says what differs when got isn't want.
static int Check(const std::string& got, const std::string& want) {
    if (got == want) return 0;
    std::cerr << "got \"" << got << "\", want \"" << want << "\"\n";
    return 1;
}

int main() {
    int failures = 0;
    failures += Check(greet::Hello("world"), "Hello, world!");
    failures += Check(greet::Hello(""), "Hello, !");
    std::cout << (failures == 0 ? "greet: all tests passed" : "greet: tests failed") << "\n";
    return failures == 0 ? 0 : 1;
}
```

The program learns `--version`:

**`hello/main.cpp`**

```cpp
#include <iostream>
#include <string>

#include "greet/greet.h"

int main(int argc, char** argv) {
    std::string name = argc > 1 ? argv[1] : "world";
    if (name == "--version") {
        std::cout << "hello, with greet " << greet::Version() << "\n";
        return 0;
    }
    std::cout << greet::Hello(name) << "\n";
    return 0;
}
```

Now the recipes. The library's recipe gets three new lines in the task
`greet`, and a second task:

**`greet/jolt.build`**

```jolt
# A static C++ library that makes greetings.
#
# Its headers export makes include/ visible to the tasks that require it.
task greet {
  use rule.cxx.library
  let version = "1.2.0"
  cxx.sources  = [for f in glob("src/*.cpp") if !ends_with(f.name, "_test.cpp"): f]
  cxx.headers  = glob("include/**/*.h")
  cxx.warnings = "all"
  cxx.defines  = ["GREET_VERSION=\"${version}\""]
  cxx.flags   += ["-fno-rtti"] # the library uses no run-time type information
  export headers { incpaths = ["include"] }
}

# The tests of greet: a program that exits with 0 when they pass.
task greet.test {
  use rule.cxx.executable
  requires     = [greet]
  cxx.sources  = glob("src/*_test.cpp")
  cxx.warnings = "all"
}
```

And the task `default` builds the tests too. Only its last three lines
change in `hello/jolt.build`:

**`hello/jolt.build`** (part)

```jolt
# What a bare "jolt build" builds: the program and the tests.
task default {
  requires = [hello, greet.test]
}
```

Build, and run both programs:

```console
$ jolt build
succeeded index . (0.0 s)
succeeded greet@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.4 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded greet.test@linux-amd64-gcc cxx.compile src/greet_test.cpp.o (0.5 s)
succeeded greet@linux-amd64-gcc cxx.archive libgreet.a (0.0 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
succeeded greet.test@linux-amd64-gcc cxx.link greet.test (0.1 s)
build succeeded in 0.7 s
$ .jolt/out/linux-amd64-gcc/hello/bin/hello --version
hello, with greet 1.2.0
$ .jolt/out/linux-amd64-gcc/greet.test/bin/greet.test
greet: all tests passed
```

`greet.test` is one task name, with a dot in it; its program is named
after the task. Jolt only builds the test program here. Running tests as
part of a build is the job of a rule, such as the one for
[googletest programs](../guide/googletest.md).

## The new lines, one by one

### A name for a value: let

```jolt
let version = "1.2.0"
```

`let <name> = <expression>` gives a value a name, a **local**, for use
later in the same block. Nothing is built from a local by itself: it isn't
a param of a rule, and no rule sees it. It exists so that a value is
written once and read where needed. `jolt fmt` doesn't align a `let` with
the assignments around it, which is why its `=` stands apart.

### Putting a value into a string: interpolation

```jolt
cxx.defines = ["GREET_VERSION=\"${version}\""]
```

`cxx.defines` is the list of preprocessor macros to define when compiling,
each as `NAME` or `NAME=value`; the rule turns each into a `-D` option.

Inside a string, `${expression}` is replaced by the expression's value.
That is **interpolation**. `${version}` inserts the local, so the string
starts as `GREET_VERSION="...` and continues with `1.2.0`.

The two `\"` are **escapes**. A string ends at the next double quote, so a
double quote that belongs to the text is written `\"`. The macro's value
must be a C++ string literal, quotes included, so the text of the define
is:

```text
GREET_VERSION="1.2.0"
```

`jolt inspect greet` shows the value as the rule receives it:

```console
$ jolt inspect greet
...
    cxx.defines = [GREET_VERSION="1.2.0"]  from the task "greet" at greet/jolt.build line 10
...
```

Jolt passes each define to the compiler as one argument, with no shell in
between, so you never add a second level of quoting for a shell.

### Filtering a list: a comprehension

```jolt
cxx.sources = [for f in glob("src/*.cpp") if !ends_with(f.name, "_test.cpp"): f]
```

Before this page the line was `cxx.sources = glob("src/*.cpp")`: every
`.cpp` file in `src/`. That now includes `greet_test.cpp`, which has a
`main` function and doesn't belong in a library.

A **list comprehension** makes a list from another list. Read it in the
order it is written:

| Part | Meaning |
| --- | --- |
| `for f in glob("src/*.cpp")` | For each element of this list, calling it `f`, |
| `if !ends_with(f.name, "_test.cpp")` | if this condition is `true` for it, |
| `: f` | put this value into the new list. |

The pieces of the condition:

- `f` is a path. `f.name` is its file name, one of the
  [members of a path](types.md#paths): `greet_test.cpp` for
  `src/greet_test.cpp`.
- `ends_with(s, suffix)` is a built-in function that returns `true` when
  the string `s` ends with `suffix`.
- `!` is "not".

So the sources are the `.cpp` files whose name doesn't end with
`_test.cpp`. The value after the `:` can be any expression of `f`, not
only `f` itself, which makes a comprehension also the way to transform
every element of a list.

The test task takes the opposite set with a plain pattern,
`glob("src/*_test.cpp")`. A new test file `src/shout_test.cpp` would be
left out of the library and compiled into the test program without any
change to the recipe.

## String interpolation

The rest of this page is the complete description of expressions: every
operator and function, and the rules for the features used above. Its
recipes illustrate one point each. They aren't part of the tutorial
workspace, and you don't need to type them in; some use features that
later pages introduce.

`${expression}` inside a string inserts the expression's value. Strings,
ints, bools and paths can be inserted; lists and maps can't.

A string is written on one line. A backslash starts an escape:

| Escape | Is |
| --- | --- |
| `\"` | a double quote |
| `\\` | a backslash |
| `\n` | a newline |
| `\t` | a tab |
| `\$` | a dollar sign |

Any other escape, such as `\q`, is a syntax error. A `$` that isn't
followed by `{` is an ordinary character, as in `"costs $5"`. Strings and
braces inside `${...}` nest, so `"${join(xs, "}")}"` is one interpolation.

An interpolation can read more than locals. This task, for a firmware
project, puts an attribute of the configuration it is built in into a
define (see [Switch and configuration reads](switch.md)):

```jolt
task firmware {
  use rule.cxx.executable
  cxx.sources = glob("src/*.c")
  cxx.defines = ["BOARD_${config.board}", "VERSION=3"]
}
```

In a rule, `${...}` also writes [placeholders](../rules/writing-rules.md#placeholders)
such as `${out}`, which stay symbolic until the job runs.

### Evaluation time and job time

Every `${expression}` is evaluated when the recipe is evaluated, on the
machine that runs the client, with the names the place it is written in
can read. Nothing in a string is evaluated later. What can differ from one
machine to the next is a **placeholder**: the value of one of a few names
that exist only in rules, which evaluation inserts into the string as it
is, symbolic, and which the machine that runs the job fills in:

| Name | Exists | Is filled in with |
| --- | --- | --- |
| `out` | in a rule's body | the job's output directory |
| `cpus` | in a rule's body | the CPUs the job was given |
| `host.<name>` | in a rule that uses the host program | its executable |
| a tool's name | in a rule with that tool line or tool param | the tool's program |
| `root` | in an `export env` block | where the exporting task's outputs are staged |

So `"${out}/gen.h"` in a rule is evaluated like any string, and its value
is the placeholder `${out}` followed by `/gen.h`, not a directory. A path
inserted into a string, such as an input's, stays a path in it and becomes
a real path on the machine that runs the job too.

Paths are `/`-separated on every OS. On Windows too, a path inserted into
a string, a path's members, the directories these placeholders stand for
and the paths Jolt writes into a job's command, environment and files use
`/` between their parts, after the drive letter: `${out}/gen.h` becomes
`C:/.../out/gen.h`, never `C:\...\out\gen.h`. So a recipe evaluates to the
same result on every OS, and no fingerprint depends on the separator.

These names don't exist in a task's body: `cxx.defines = ["OUT=${out}"]`
there is an error naming the unknown name `out`. And where evaluation
needs a string's text, a string that holds a placeholder or a path is an
error naming its location: as a path, as an argument of `join`,
`replace`, `starts_with`, `ends_with` or `split`, as the right side of
`/`, as a map key in `m[k]` or a map comprehension, and as a job's
`outputs` or `depfile`, which are relative to `${out}` already. Anywhere
else it is a string like any other: in a job's `run`, as a param's value,
or in a list.

To pass `${` to a command unchanged, for a shell to expand, write `\$`:

```jolt
# rules/show.rules
rule show_home {
  use host.sh
  job {
    outputs = ["home.txt"]
    run     = ["${host.sh}", "-c", "echo \${HOME} > ${out}/home.txt"]
  }
}
```

The shell gets `echo ${HOME} > <output directory>/home.txt` and expands
`${HOME}` in the job's own environment, where it is the job's private home
directory. Jolt never substitutes a `${` written as `\${`.

## Lists and maps

```jolt
task lib {
  use rule.cxx.library
  cxx.sources = ["main.cpp"] + glob("src/*.cpp")
  cxx.defines = ["A", "B=2"]
}
```

`+` joins two lists. A map is written `{ key = value }`, with keys as names
or quoted strings: `{ LEVEL = "2" }`, `{ "Accept" = "application/zip" }`.

### Map keys

A key in a map literal is text, not an expression: `{ debug = "1" }` has
the key `"debug"` even where a param `debug` exists. Write a key as a name
when it is an identifier, letters, digits and `_`, not starting with a
digit, with `-` allowed between two of them; write any other key as a
string:

| Written | Key |
| --- | --- |
| `{ LEVEL = "2" }` | `LEVEL` |
| `{ protoc-gen-cpp = "bin/protoc-gen-cpp" }` | `protoc-gen-cpp` |
| `{ "x.y" = "1" }`, `{ "64" = "1" }`, `{ "Content Type" = "1" }` | `x.y`, `64`, `Content Type` |
| `{ a.b = "1" }` | syntax error: `expected "=" after "a"` |
| `{ "for" = "1" }` | `for`: `{ for` starts a [map comprehension](#comprehensions), so this key is quoted |

Other words of the language, such as `true`, `task` or `in`, can be
keys written as names. A name and the same text in quotes are the same
key, so `{ a = "1", "a" = "2" }` is an error naming the key `a`, as any
repeated key is.

A map's entries are ordered by key, whatever order you write them in:
`{ b = "1", a = "2" }` and `{ a = "2", b = "1" }` are the same map, equal
under `==` and the same in every fingerprint. `jolt fmt` keeps them as you
wrote them.

A quoted key takes the same escapes as any string, so `{ "a\"b" = "1" }`
has the key `a"b`. A key is never interpolated: `${` in a key, as in
`{ "lib${name}" = "1" }`, is a syntax error. To compute keys, use a
[map comprehension](#comprehensions), whose key is an expression.

## Operators

| Operator | Meaning |
| --- | --- |
| `p / s` | The path below the path `p` that the relative string `s` names, as `src.dir / "c"`; binds tighter than `+`. See [the path operator](types.md#the-path-operator). |
| `a + b` | Concatenation of two lists. |
| `x in xs` | `true` if the list `xs` holds `x`. |
| `a == b`, `a != b` | Equality of two values of one type. |
| `a && b`, `a \|\| b`, `!a` | Boolean and, or, not. |
| `cond ? a : b` | `a` if `cond` is `true`, otherwise `b`. |
| `a.b` | Member access: a path's `stem`, `ext`, `dir` or `name`, a configuration attribute `config.os`, a dependency's artifact field `lib.headers.incpaths`. |
| `xs[i]`, `m[k]` | Indexing. |
| `f(a, b)` | A call of a built-in function. |
| `( ... )` | Grouping. |

## Indexing

`xs[i]` is the element of list `xs` at the int `i`, counting from 0. `m[k]`
is the value of map `m` at the string `k`. With
`programs = ["protoc", "protoc-gen-cpp"]` and `counts = { a = 1, b = 2 }`:

| Expression | Value |
| --- | --- |
| `programs[0]` | `"protoc"` |
| `programs[1]` | `"protoc-gen-cpp"` |
| `counts["b"]` | `2` |
| `programs[2]` | error: the index 2 is outside the list, whose length is 2 |
| `counts["c"]` | error: the map has no key `"c"`; its keys are `"a"`, `"b"` |

An index binds tighter than every operator and applies left to right with
member access and calls, as in `deps.cmake.prefix[0]` and
`outputs(".a")[0]`.

## Comprehensions

A **list comprehension** `[for x in xs if cond: expr]` maps and filters a
list. A **map comprehension** `{for x in xs if cond: key = value}` builds a
map; its key is an expression that must give a string, and its entries are
ordered by key. The `if` part may be left out of both.

| Expression | Value |
| --- | --- |
| `[for f in ["a.cpp", "b.h", "c.cpp"] if ends_with(f, ".cpp"): replace(f, ".cpp", ".o")]` | `["a.o", "c.o"]` |
| `{for p in ["protoc", "protoc-gen-cpp", "README"] if p != "README": p = "bin/${p}"}` | `{ protoc = "bin/protoc", "protoc-gen-cpp" = "bin/protoc-gen-cpp" }` |

Two elements that give the same key are an error naming the key. The
builtin CMake rule, for example, maps each program a project installs to
its file with `{for p in programs: p = outputs("install/bin/${p}")}`.

## Locals

`let <name> = <expression>` names a value inside a block, for use several
times there. `let <name>: <type> = <expression>` also converts the value to
the type, as a param's value is converted; a string given as a `path` is
relative to the recipe's directory.

```jolt
task app {
  use rule.cxx.executable
  let version = "1.2.3"
  cxx.sources = ["main.cpp"]
  cxx.defines = ["VERSION=${version}", "SOVERSION=${version}"]
}
```

A local is visible from the line after its `let` to the end of its block,
including the blocks nested there after it (use, export and file blocks,
switch cases, a rule's `for each` bodies and job blocks). It is not a
value rules see: a rule gets it only through a value the task gives it, as
in `use rule.pp.gen { level = level }`, whose left side is the rule's param
and whose right side reads the local. A derived task's inherited statements
read the base task's locals, but its own body doesn't. A `let` in a
[component or class](classes.md) body is visible in its values, use blocks
and task blocks after it; the classes a component uses don't see the
component's locals.

Each of these is an error naming the locations:

- reading a local before its `let`, or outside its block;
- changing a local with `=` or `+=`;
- a second `let` of the same name in a block, or one that hides a local of
  an enclosing block or a loop variable, and a comprehension variable that
  hides a local;
- a local named like a param, a result, a direct dependency, a rule's
  family, `deps`, `exports` or `config`;
- a `let` at the top level of a file, in `jolt.workspace`, or in a
  resources, host, syslib or toolchain block.

A value written through a local gets the same fingerprint as when written
in place. `jolt fmt` writes `let name: type = value` with single spaces
and doesn't align it with assignments.

## Loops are bounded

The language has two kinds of loop, and both run over a list that exists
before they start:

- comprehensions, which are expressions and work anywhere one does;
- [`for each`](../rules/writing-rules.md#for-each), a statement of a
  rule's body that repeats a block of jobs, or of a class's body over a
  `list<task>` param that repeats its task blocks
  ([Dependencies as a param](classes.md#dependencies-as-a-param)). In a
  task's body it is an error; use a comprehension there.

The list is evaluated once, before the first element, and the loop runs
once for each element, in the list's order. Nothing inside the loop can
add to the list, stop it early or run it again. Loops and comprehensions
may nest. There is no `while`, no recursion and no function you can
define, so a recipe can't loop forever.

A loop runs over a list only. `[for k in { a = "1" }: k]` is an error
naming the type `map` and its location.

Definitions that name each other can't loop either: a preset that uses
itself through other presets, a class that uses itself, a task that
inherits from itself, a toolchain based on itself, a configuration whose
root image is built in it, and a task instance that requires itself are
each an error naming the definitions in the cycle.

## Built-in functions

| Function | Returns |
| --- | --- |
| `glob(pattern, ...)` | The files below the workspace that match any of the patterns, as a sorted `list<path>`. |
| `join(list, sep)` | The strings of `list` joined with `sep`. |
| `replace(s, from, to)` | `s` with every occurrence of `from` replaced by `to`. |
| `split(s, sep)` | The parts of `s` between occurrences of `sep`, as a `list<string>`. |
| `starts_with(s, prefix)` | `true` if `s` starts with `prefix`. |
| `ends_with(s, suffix)` | `true` if `s` ends with `suffix`. |
| `filter_ext(list, ext)` | The strings or paths of `list` whose name ends with `ext`. |
| `unique(list)` | `list` without repeated elements, keeping the first of each. |
| `sorted(list)` | A list of strings, paths or ints of one type, sorted. |

In a rule, `outputs(suffix)` also returns the outputs of the rule's jobs
declared so far that end with `suffix`. See
[Rules and jobs](../rules/writing-rules.md#outputs).

### glob

```jolt
task lib {
  use rule.cxx.library
  cxx.sources = glob("src/**/*.cpp", "gen/*.cc")
  cxx.headers = glob("include/**/*.h")
}
```

- Patterns are relative to the directory of the file, like any path, and
  can't leave the workspace. In a [class](classes.md), they are relative
  to the directory of the component that applies it.
- `*` matches any run of characters and `?` one character, within one path
  part. `**` matches any number of directories, including none.
- Only files match, never directories. Symbolic links are never followed.
- The result is sorted, so it is the same on every machine.
- The result is an influence of every job of the task that called `glob`:
  adding a file that matches, such as `src/c.cpp`, changes those jobs'
  fingerprints.

`glob` is the only way a recipe reads the file system.

Next: [Tasks, parameters and dependencies](tasks.md).
