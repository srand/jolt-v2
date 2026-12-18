# Expressions and functions

The right-hand side of an assignment is an expression. Expressions are
small on purpose: there are no user-defined functions and no loops other
than over a list ([Loops are bounded](#loops-are-bounded)), so evaluation
always finishes and always gives the same result (see
[No hidden inputs](hermetic.md)).

## String interpolation

`${expression}` inside a string inserts the expression's value. Strings,
ints, bools and paths can be inserted; lists and maps can't.

```jolt
task firmware {
  use rule.cxx.executable
  cxx.sources = glob("src/*.c")
  cxx.defines = ["BOARD_${config.board}", "VERSION=3"]
}
```

In a rule, `${...}` also writes [placeholders](../rules/writing-rules.md#placeholders)
such as `${out}`, which stay symbolic until the job runs.

A string is written on one line. A backslash starts an escape: `\"` is a
double quote, `\\` a backslash, `\n` a newline, `\t` a tab and `\$` a
dollar sign. Any other escape, such as `\q`, is a syntax error. A `$` that
isn't followed by `{` is an ordinary character, as in `"costs $5"`.
Strings and braces inside `${...}` nest, so `"${join(xs, "}")}"` is one
interpolation.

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
