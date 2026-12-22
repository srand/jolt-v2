# Files and syntax

This is the first page of the language tutorial. It explains what a recipe
is made of: blocks, statements, assignments and comments, and the one
format every recipe is written in. It builds on
[Getting started](../getting-started.md), where you created a workspace
with a library `greet` and a program `hello`, and it uses nothing else.

!!! note "The example"
    This page starts from the workspace of Getting started,
    `examples/tutorial/getting-started/` in the Jolt repository, and leaves
    it as `examples/tutorial/files-and-syntax/`. It changes one file,
    `greet/jolt.build`: the task gets a longer comment and one more line.

## What the page adds

Edit the recipe of the library so that it reads like this. Two things are
new: the comment above the task is longer, and there is a line that starts
with `cxx.flags`.

**`greet/jolt.build`**

```jolt
# A static C++ library that makes greetings.
#
# Its headers export makes include/ visible to the tasks that require it.
task greet {
  use rule.cxx.library
  cxx.sources  = glob("src/*.cpp")
  cxx.headers  = glob("include/**/*.h")
  cxx.warnings = "all"
  cxx.flags   += ["-fno-rtti"] # the library uses no run-time type information
  export headers { incpaths = ["include"] }
}
```

Build it:

```console
$ jolt build
succeeded index . (0.0 s)
succeeded greet@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.4 s)
succeeded greet@linux-amd64-gcc cxx.archive libgreet.a (0.0 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.6 s
```

The compile of `greet.cpp` ran again, and after it the archive and the
link. The reason is the new line: it gives the compiler one more option,
`-fno-rtti`, and a job's command is part of what Jolt compares to decide
whether an earlier result can be used (its
[fingerprint](../getting-started.md#caching-in-one-paragraph)). The
compile of `hello`'s `main.cpp` didn't run: nothing it reads changed.
Changing only the comment would have run nothing at all.

The rest of the page takes this recipe apart.

## Blocks and statements

Every Jolt file is written in one syntax, and it has two building parts.

A **block** is a keyword, usually followed by a name, and a body in
braces. `task greet { ... }` is a block: the keyword `task`, the name
`greet`, and a body. Blocks nest: `export headers { ... }` is a block
inside the task's body.

A **statement** is one line of a body that says one thing. The body of
`greet` has six statements:

| Statement | Kind |
| --- | --- |
| `use rule.cxx.library` | A `use` line: the task uses this rule. |
| `cxx.sources = glob("src/*.cpp")` | An assignment: a name gets a value. |
| `cxx.headers = glob("include/**/*.h")` | An assignment. |
| `cxx.warnings = "all"` | An assignment. |
| `cxx.flags += ["-fno-rtti"]` | An assignment that adds to a value. |
| `export headers { incpaths = ["include"] }` | A block, with one assignment in its body. |

Each statement starts on its own line. There are no semicolons, and no
commas between statements. A block whose body is a single statement may be
written on one line, as the `export` block is; written out, it is the same
thing:

```jolt
task greet {
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp")
  export headers {
    incpaths = ["include"]
  }
}
```

(This recipe and the other recipes without a file name above them
illustrate a point. They aren't part of the tutorial workspace, and you
don't need to type them in.)

Putting two statements on one line is a syntax error. If you write
`cxx.warnings = "all" cxx.std = "c++20"` on line 8, the build stops with:

```text
greet/jolt.build:8:24: each statement needs its own line
```

Every error starts like this one: the file, the line and the column, so
that you, or your editor, can jump to the place.

## Assignments: = and +=

`name = expression` sets a value. `name += list` appends to a list.

In `greet`, the names on the left are **params of the rule** the task
uses. `rule.cxx.library` declares a list of things you can set, such as
`sources`, `headers`, `warnings` and `flags`; the task sets them with the
rule's prefix `cxx.` in front. The dotted name `cxx.sources` is one name,
not a member `sources` of something called `cxx`.
[How values reach rules](data-flow.md) explains the naming; for now, read
`cxx.<name>` as "the C/C++ rule's setting `<name>`".

A name that no rule of the task declares is an error, which catches typing
mistakes. `cxx.sorces = glob("src/*.cpp")` gives:

```text
greet/jolt.build:6:3: no rule used by the task "greet" declares "cxx.sorces"
```

The difference between `=` and `+=` matters when a value comes from more
than one place:

- `=` replaces whatever value the name had;
- `+=` keeps it and appends.

`cxx.flags` holds extra options for the compiler. Nothing else in `greet`
sets it, so `+=` appends to the param's default, the empty list, and the
result is `["-fno-rtti"]`; here `=` would have given the same result. The
tutorial writes `+=` because later pages give `cxx.flags` a value from
elsewhere, a [preset](presets.md) shared by all tasks, and `greet` should
add its option to that, not replace it. Values can also come from a
[use block](data-flow.md), a [file block](file-blocks.md) or a
[base task](inheritance.md); in each case `=` replaces what came before
and `+=` adds to it.

## Comments

A comment starts with `#` and runs to the end of the line. It can stand on
a line of its own or after a statement, as the one after `cxx.flags` does.

The comment lines directly above a `task` line are more than a note in the
file: they are the task's **documentation**. `jolt inspect` prints them,
and an editor with [Jolt's language support](../editor.md) shows them when
you hover over the task's name:

```console
$ jolt inspect greet
greet  (greet/jolt.build line 4)
  A static C++ library that makes greetings.

  Its headers export makes include/ visible to the tasks that require it.
...
```

The same holds for the comment above a task's `param` line, which
[Tasks, parameters and dependencies](tasks.md) introduces. Write these
comments for the person who will run `jolt inspect` to find out what a
task is for.

## The canonical format

Every recipe file has exactly one **canonical format**: one right way to
indent it, space it and align it. The build enforces it. A file that isn't
in the format fails the build, like a syntax error does.

That is stricter than most tools, and deliberate: recipes look the same in
every project, a diff never contains formatting noise, and nobody argues
about style. You don't have to produce the format by hand, either:
`jolt fmt` rewrites files into it.

Try it. In `greet/jolt.build`, remove the extra spaces before `+=`, so
that the line reads `cxx.flags += ["-fno-rtti"]`, and build:

```text
greet/jolt.build:9:1: not in canonical format: run "jolt fmt"
```

`jolt fmt --check` lists the files that aren't in the format and exits
with code 1, which is useful in CI or a commit hook:

```text
greet/jolt.build
```

Now run `jolt fmt`. It puts the spaces back, and the file is as it was. (If
you only read along: you are asked to undo this change, and `jolt fmt` just
did.) Formatting never changes what a file means, and formatting a
formatted file changes nothing.

The spaces it restored are an **alignment run**: consecutive assignment
lines are padded so that their `=` signs are in one column. That is why
the recipe reads `cxx.flags   +=` with three spaces. The complete rules of
the format are short, and listed [below](#the-rules-of-the-format).

## Syntax errors

When a file can't be parsed at all, the error names the file, line and
column, and says what was expected there. Replacing `glob("src/*.cpp")`
with a list that lacks its closing bracket, `["src/greet.cpp"`, gives:

```text
greet/jolt.build:6:34: expected "," or "]", found "cxx"
```

Jolt read on to the next line looking for the end of the list, found the
name `cxx.headers` instead, and says so.

The syntax errors of every recipe parsed so far are reported together: the
first error stops the build, but the recipes already being parsed then are
parsed to the end and their errors shown with it. A recipe found only after
the stop isn't parsed; the next build reports its errors.

## The four kinds of files

So far the workspace has two kinds of Jolt files: `jolt.workspace` and
`jolt.build`. There are four in all. The other two hold definitions that
recipes use, and the tutorial gets to them later: you write your first
class in [Classes and components](classes.md), and rules in
[Writing rules](../rules/writing-rules.md).

| File | Where | Holds |
| --- | --- | --- |
| `jolt.workspace` | The workspace root, exactly one | One `workspace` block and any number of `config` blocks. See [jolt.workspace](../reference/workspace.md). |
| `jolt.build` | Any directory, at most one per directory | `task`, `component`, `preset` and `override task` blocks. These files are the **recipes**. |
| `*.rules` | The workspace's rules directory | `rule`, `host`, `syslib` and `toolchain` definitions. See [Writing rules](../rules/writing-rules.md) and [Named toolchains](../guide/configurations.md#named-toolchains). |
| `*.classes` | The workspace's rules directory | `class` definitions. See [Classes and components](classes.md). |

The last two kinds live in the workspace's **rules directory**, which
`rules` in the `workspace` block names:

```jolt
workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
```

`rules` may also list several directories, as
`rules = ["build/rules", "tools/rules"]`; each holds rules of the
workspace (see
[Rules directories](../reference/workspace.md#rules-directories)). Only
the files directly in a rules directory are read, not those of its

A rule defined in `build/rules/pb.rules` is then used as `rule.pb`, a
class in `build/rules/cxx.classes` as `class.<name>`, and a host program (a
program installed on the machine that a rule's jobs may run) as
`host.<name>`. **Builtin** rules, the ones shipped with Jolt, such as
`rule.cxx.library`, are referenced the same way. A workspace definition
with the same name as a builtin one is an error.

A `rule` or `class` block in a `jolt.build` is an error: rules and classes
belong in the rules directory.

### What Jolt discovers

On every build, Jolt walks the workspace from its root and finds every file
named exactly `jolt.build`. It skips:

- the output directory `.jolt`, and every directory whose name starts with
  `.`;
- directories listed in `exclude` in the `workspace` block;
- a subdirectory that has its own `jolt.workspace` (it is another
  workspace), unless `include` in the `workspace` block lists it: then it
  is walked from its root with its own `exclude` list, and its recipes
  see its own rules directory (see
  [Including another workspace](../reference/workspace.md#including-another-workspace));
- symbolic links to directories, and a `jolt.build` that is a symbolic
  link.

A directory Jolt can't read fails the build; it is never silently skipped.


## The rules of the format

This section is reference material: the complete canonical format, for when
you want to know why `jolt fmt` wrote something the way it did.

The rules are few:

- Indent by 2 spaces per level. A closing brace is on its own line, at the
  indentation of the line that opened the block. A one-statement block
  written on one line stays on one line, as `name { statement }`.
- **Alignment runs.** Consecutive assignment lines in one block, with no
  blank line, comment line or other statement between them, form a run.
  In a run, names are padded so that the `=` of every `=` and `+=` is in
  the same column, one space after the longest name and its operator:

  ```jolt
  task lib {
    use rule.cxx.library
    cxx.sources  = glob("src/*.cpp")
    cxx.incpaths = ["include"]
    cxx.defines += ["X"]
  }
  ```

  A blank line, a comment line or any other statement (such as `use ...`)
  ends the run, and the next run is aligned on its own.
- Everything else has single spaces between its parts:
  `use rule.cxx.library`, `param debug: bool = false`,
  `tool protoc = task protoc@exec`, `for each p in protos {`,
  `case "linux", "macos" {`.
- In expressions, binary operators (`+`, `==`, `!=`, `&&`, `||`, `in`) and
  the `?` and `:` of a condition have a space on each side, and `!` has
  none after it. Lists are written `[a, b]`, calls `f(a, b)`, maps and
  bindings `{ k = v }`, attributes `[k = v]`, indexes `xs[0]` and
  quantities `12 GiB` and `30 min`.
- A list or map that you wrote with a line break after its opening bracket
  is kept with one element per line, each followed by a comma:

  ```jolt
  task lib {
    use rule.cxx.library
    cxx.sources = ["a.cpp", "b.cpp"]
    cxx.headers = [
      "a.h",
      "b.h",
    ]
  }
  ```

  Otherwise it is written on one line, without a trailing comma. There is
  no line-length limit.
- Comments are kept. A comment after a statement is separated from it by
  one space. String literals are kept exactly as written.
- At most one blank line between statements, none right after an opening
  brace or before a closing brace, none at the start of the file, no
  trailing white space, and exactly one newline at the end.

Next: [Types and values](types.md).
