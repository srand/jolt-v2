# Language reference

This page lists every element of Jolt's recipe language in tables: the
tokens, the statements and where each may stand, the names a recipe can
read, the types, the operators and the builtin functions. Use it to look
up a form or a rule you already know of. It doesn't teach the language:
the [language tutorial](../language/files-and-syntax.md) explains each
part with examples and says why it exists, and
[Rules and jobs](../rules/writing-rules.md) does the same for the
statements that only rules use.

The language is used in four kinds of files, which
[Files and syntax](../language/files-and-syntax.md) describes:
`jolt.workspace` at the workspace root, the recipes named `jolt.build`
that define tasks, and the `*.rules` and `*.classes` files of the
workspace's [rules directories](workspace.md#rules-directories).

A few terms recur in the tables:

- A **task** is a named unit of work defined in a recipe. A task with all
  of its parameters bound is a **task instance**
  ([Tasks, parameters and dependencies](../language/tasks.md)).
- A **rule** is reusable logic that a task applies with `use rule.<name>`.
  A rule declares **params** and **jobs**: a job is one unit that Jolt
  schedules and runs, such as one compile.
- A rule's **family** is the first part of its name, `cxx` for
  `rule.cxx.library`. A task sets a rule's param in its body at the
  **task-scope address** `<family>.<name>`, such as `cxx.sources`, or by
  the param's short name in a **use block**, `use rule.<name> { ... }`
  ([How values reach rules](../language/data-flow.md)).
- An **artifact** is the cached output of a job. A task publishes **named
  artifacts**, such as `headers`, whose fields the tasks that require it
  read ([Named artifacts and dependencies](../language/artifacts.md)).
- A **fingerprint** is the hash of everything that influences a job's
  result, and the key its artifact is cached under
  ([Caching and fingerprints](../caching.md)).

## Lexical elements

The tokens that recipes are written with. See
[Files and syntax](../language/files-and-syntax.md) and
[Types and values](../language/types.md).

| Element | Form |
| --- | --- |
| Comment | `#` to the end of the line. |
| Identifier | Letters, digits and `_`, not starting with a digit; a `-` between two such characters is part of the identifier (`linux-amd64-gcc`). |
| Dotted name | Identifiers joined by `.`: `jolt.lib`, `cxx.sources`, `rule.cxx.library`. |
| Definition name | The name of a task, preset, rule, class or component, and each task name a class generates from `${name}`: parts joined by `.`, each starting with an ASCII letter or `_` and holding only ASCII letters, digits and `_` (`gopp.protoc_gen_gopp`). No `-` and no empty part. A configuration's name may also hold `-` (`linux-amd64-gcc`). A name that breaks the rule is an error naming it, the part that breaks it and where it is defined. |
| String | `"..."` on one line, with `${expression}` interpolation, evaluated with the recipe. Escapes: `\"`, `\\`, `\n`, `\t`, `\$` (so `\${` is literal text); any other is a syntax error. A `$` not followed by `{` is literal. |
| Int | Decimal digits: `0`, `42`. |
| Bool | `true`, `false`. |
| None | `none`, the value of an optional type `T?` that stands for no value. A reserved word: nothing is named `none`. |
| Size | An int, a space and `B`, `KiB`, `MiB`, `GiB` or `TiB`: `512 MiB`. |
| Duration | An int, a space and `s`, `min` or `h`: `90 s`. |
| List | `[a, b]`, optionally one element per line with trailing commas. |
| Map | `{ key = value }`. A key is text, not an expression: a name (an identifier, `-` allowed between its characters: `protoc-gen-cpp`) or a string for any other key (`"x.y"`, `"64"`, and `"for"` as the first key). A quoted key takes the string escapes; `${` in a key is a syntax error. A name and the same string are one key; a repeated key is an error. Entries are ordered by key. See [Map keys](../language/expressions.md#map-keys). |

## Statements by file

Each kind of file takes its own top-level blocks. A `rule` or `class`
block in a `jolt.build`, for example, is an error: rules and classes
belong in a rules directory.

| File | Top-level blocks |
| --- | --- |
| `jolt.workspace` | `workspace { ... }` (exactly one), `config <name> { ... }` |
| `jolt.build` | `task`, `component`, `preset`, `override task` |
| `*.rules` | `rule`, `host`, `syslib`, `toolchain` |
| `*.classes` | `class` |

## Statement forms

Every statement, with the blocks it may stand in. In the forms, `<...>`
stands for a name or value you write, `[...]` encloses an optional part,
and `...` an elided body. The tutorial pages cover the statements of
recipes; [Rules and jobs](../rules/writing-rules.md) covers `rule`,
`param`, `job`, `tool`, `provide` and `for each`;
[Tools and host programs](../rules/tools-and-hosts.md) covers `host`,
`syslib` and `tool`; and
[Classes and components](../language/classes.md) covers `class` and
`component`.

| Form | Where | Meaning |
| --- | --- | --- |
| `task <name> { ... }` | `jolt.build`, class, component | Defines a task. In a class the name may use `${name}`; in a component it names a generated task to adjust. |
| `task <name> : <base> { ... }` | `jolt.build` | Defines a task that inherits from `<base>`. |
| `preset <name> { ... }` | `jolt.build` | Defines a preset. |
| `override task <task> { ... }` | `jolt.build` | Amends a task of an included workspace, after its own body: values, `requires`, `use preset` lines, use blocks of the task's rules, `resources` and `switch` blocks ([Overriding included tasks](../language/overrides.md)). |
| `component <name> { ... }` | `jolt.build` | Defines a component. |
| `rule <name> { ... }` | `*.rules` | Defines a rule, used as `rule.<name>`. |
| `class <name> { ... }` | `*.classes` | Defines a class, used as `class.<name>`. |
| `host <name>`, `host <name> { dirs = [...] }` | `*.rules` | Defines a host program, used as `host.<name>`. |
| `syslib <name> { libs = [...] }`, `syslib <name> { pkgconfig = "<module>" }` | `*.rules` | Defines a system library, required as `syslib.<name>`: linked by its `libs`, or with the flags and libraries of a pkg-config module. |
| `toolchain <name> : <base> { version = "..."  cc = "..."  cxx = "..."  cl = "..."  task = <task> }` | `*.rules` | Defines a toolchain based on a builtin one (`gcc`, `clang`, `msvc`, `go`) or another definition, named in a configuration's `toolchain`. See [Named toolchains](../guide/configurations.md#named-toolchains). |
| `<name> = <expr>`, `<name> += <list>` | most blocks | Sets or appends to a value. |
| `param <name>: <type> [from <address>] [in [...]] [= <default>] [per_file]`, `param <name>: int in <min>..<max>` | task, rule, class | Declares a parameter. `in [...]` lists the values it allows; an `int` param may give a range instead, `in 1..64`, `in 1..` or `in ..64`, both ends included. In a rule, `<name>` is a single identifier, read in task scope at `<family>.<name>` or at the `from` address; `from` and `per_file` only in rules; the type `list<task>` only in classes. |
| `use rule.<name> [{ ... }]` | task, switch case, override (with a block) | Applies a rule, optionally with values for it only, set by the rule's short param names. |
| `<result> = use rule.<name> [{ ... }]` | task, switch case | Applies a rule and assigns it to a result: what the rule provides becomes the fields `<result>.<name>`, not task-scope values. |
| `inherit none`, `inherit [<param>, ...]` | use block of `use rule.<name>` | Limits which task-scope values of the rule's family the block inherits; at most one per block. |
| `use <result>` | use block of `use rule.<name>` | Appends each field of the result to the rule's param of the same name. |
| `use preset.<name>` | task, preset, component, class task block, override, use block of `use rule.<name>` | Applies a preset; in a use block, to that rule only. |
| `use class.<name> [{ ... }]` | component, class | Applies a class. |
| `use config.<name>` | task (at most one, not in a switch) | Pins the task's configuration: its instances are always built in `<name>`. |
| `use host.<name>` | rule, use block of `use rule.<name>` | Makes a host program available to the rule's jobs ([host programs](../rules/tools-and-hosts.md#host-programs)). |
| `use caps.<name>` | rule, use block of `use rule.<name>` | Grants the rule's jobs a [capability](../rules/writing-rules.md#capabilities): `caps.network`, `caps.kvm`, `caps.device.<name>`, `caps.secret.<name>`, `caps.sandbox` or `caps.emulation`. |
| `requires = [...]`, `requires += [...]` | task (not a preset) | Declares dependencies. Entries: `t`, `t { p = v }`, `t@c`, `t@c { p = v }`, `t@exec`, `private t`, `syslib.<name>`. |
| `local = true` | task, class task block, component task block | With `--remote`, the task's jobs run on the client, never on the cluster. A bool, `false` by default; inherited from a base task; not part of any fingerprint. |
| `env = [...]` | task | Variables of the client's environment passed into the task's jobs, with the client's values on a worker too; not a variable the sandbox sets, such as `PATH` or `HOME`. |
| `export <artifact> { ... }` | task, rule | Defines or adds to a named artifact. In a rule, fields may be typed: `files: list<path> = ...`, outside any `switch`. It may hold `switch` blocks. |
| `export <artifact> session { ... }` | task, rule | Defines or adds to a session artifact: a named artifact that the client places in `.jolt/out/<config>/<task>/<artifact>/` from the jobs that ran in this build, whether they succeeded or failed, such as a failed test run's report or a log. It is never cached, never in a fingerprint, and no job reads it: `deps.<artifact>` and `exports.<artifact>` of one are errors. An artifact is a session artifact wherever it is exported, or nowhere: export blocks of one artifact that disagree are an error. A job that is a cache hit or was cancelled places none of it. |
| `file "<pattern>" { ... }` | task, component | Per-file values. |
| `switch <expr> { case <v>[, <v>...] { ... } ... [default { ... }] }` | anywhere statements are allowed | Chooses statements. |
| `for each <x> in <list> { ... }` | rule, class | Repeats its body for each element. In a class, over a `list<task>`, holding task blocks and switches of them. |
| `for each <x> in outputs("<dir>/<pattern>") { ... }` | rule | Declares the jobs of its body once per file that an earlier job of the rule, with the output directory `<dir>/`, wrote there and `<pattern>` (`*`, `**`) matches, once that job has run or hit; the body holds job blocks, `let`, `switch` and `for each` over a list ([one job per file a job writes](../rules/writing-rules.md#one-job-per-file-a-job-writes)). |
| `job [<kind>] { ... }` | rule | Declares a job: plain (`inputs`, `outputs`, `run`, and optionally `candidates` and `depfile`) or a primitive kind such as `cxx.compile`. Every job block may also set `keep_going` and `after_failure` ([below](#keep_going-and-after_failure)). |
| `run = python [<script>, <arg>, ...]`, `run = python { <code> }` | plain job | The job's command as a Python script or inline Python code, with the rule's values as globals and module `jolt` ([Python jobs](../rules/python.md)). The inline code ends at the `}` that closes it outside Python's strings and comments. |
| `resources [<kind>] { ... }` | job, task, override | `cpus`, `memory`, `timeout`. In a task, optionally for one job kind. |
| `tool <name> = task <task>[@<config>]` | rule | Makes a task's program available as `${<name>}`. |
| `provide <name> += <list>` | rule | Provides a value by short name: the field `<result>.<name>` of an assigned use, or else added to the task-scope value `<family>.<name>` of the rule's own family for the use lines that follow. The earlier spelling `provides` still parses; `jolt fmt` rewrites it to `provide`, and a file that holds it isn't in canonical format. |
| `exec { os = ..., arch = ... }` | config | The execution platform. |

## keep_going and after_failure

By default, a build stops scheduling jobs when one fails: the jobs that
are running finish and the rest are cancelled. For tests that is often not
what you want. When a test suite is split over several jobs, you want
every job to run, so that one build shows every failing test, and you want
the job that merges their reports to run even though some of them failed.
These two fields let a rule ask for that.

Every job block may set them, whether it is a plain job (one that runs a
command of the rule's) or of a primitive kind (a job kind built into Jolt,
such as `cxx.compile`). Both are `bool` and `false` by default. They
change when the job runs and not what it makes, so neither is part of its
fingerprint.

`keep_going = true` lets the other test jobs of the task go on when this
one fails:

- When this job fails, the build still fails.
- The build's failure policy (stop scheduling, unless `jolt build -k`)
  then applies to every job except the jobs of the same task instance that
  set `keep_going` or `after_failure`. Those still run.
- A failure of a job without `keep_going` stops them too.
- A rule gets fail-fast behaviour, where the first failure stops the
  others, with `keep_going = !fail_fast` on its test jobs.

`after_failure = true` lets a job run after the jobs it reads from have
failed:

- The job waits for the jobs whose outputs it reads to end, and runs once
  each has succeeded, failed or been cancelled.
- A failure of a job of its own task instance doesn't cancel it. A failure
  of another task instance's job, and an interrupt, do.
- When every job it reads from succeeded, it is an ordinary job, looked up
  in the cache.
- After a failure, it runs without a cache lookup. Of a failed job it gets
  only the outputs that its task exports into a session artifact
  (`export <name> session`, see the table above), and of a cancelled job
  nothing, so an input may be absent from its sandbox.
- After a failure, its outputs go only into its task's session artifacts,
  never into the cache, and its line in the build's output says it ran
  after a failure.
- A job with `after_failure = true` that reads no other job's outputs is
  an error.

In this rule, three jobs each run one part (a shard) of a test program,
and a fourth merges their reports. With `fail_fast = false`, a failing
shard doesn't stop the other two, and the merge job runs on the reports
that exist. The session artifact `junit` puts the reports in `.jolt/out`
even when the build failed:

```jolt
rule shard.test {
  param fail_fast: bool = false

  for each i in [0, 1, 2] {
    job {
      keep_going = !fail_fast
      outputs    = ["shard${i}.xml"]
      run        = ["${host.tests}", "--shard", "${i}", "--junit", "${out}/shard${i}.xml"]
    }
  }
  job {
    after_failure = true
    inputs        = outputs(".xml")
    outputs       = ["merged.xml"]
    run           = python { ... }   # merges the inputs that exist
  }
  export junit session {
    files: list<path> = outputs(".xml")
  }
}
```

`jolt inspect` shows them among a job's fields when they are true, and
`jolt inspect --json` gives them as the job's booleans `keep_going` and
`after_failure`, absent when false. In a remote build (`jolt build
--remote`), the scheduler applies them as the client does, and an
`after_failure` job may run on a worker after a failure
([Remote builds](../remote-builds.md)). The
builtin test rules use them (see [Builtin rules](builtin-rules.md));
`examples/catch2` in the Jolt repository runs Catch2 one suite per job with them.

## Names a task body can read

The right side of an assignment in a task may name these. A direct
dependency is a task listed in the task's own `requires`.

| Name | Is |
| --- | --- |
| a parameter of the task | its bound value |
| `config.<attribute>` | a configuration attribute (recorded as a read) |
| `<task>.<artifact>.<field>` | a field of a direct dependency's named artifact |
| `<family>.<name>` | in a use block's right side and in an export block: the task-scope value at that address; in an export block, the task's own value, without what rules provide |
| `<result>.<name>` | in later use blocks, export blocks and file blocks: a field of a result |

## Names a rule body can read

A rule reads its own params, the configuration, and the artifacts of its
task and of the task's dependencies. See
[Rules and jobs](../rules/writing-rules.md).

| Name | Is |
| --- | --- |
| a param of the rule | the value the task gave it, or its default |
| `config.<attribute>` | a configuration attribute |
| `deps.<artifact>.<field>` | a field collected over the task's dependencies; never of a session artifact |
| `exports.<artifact>.<field>` | a field of the task's own named artifact; never of a session artifact |
| `outputs(<suffix>)` | outputs of this rule's jobs so far that end with the suffix, those its `for each` over `outputs("<dir>/<pattern>")` blocks create included |
| `outputs("<dir>/<pattern>")` | only as the list of a `for each`, or as the source of a `/` placement in an export block (see [Placing files in an artifact](#placing-files-in-an-artifact)): the files an earlier job of the rule writes below its output directory `<dir>/` that the pattern matches |

## Placeholders in commands

A recipe is evaluated before any job runs, and some values aren't known
then: where a job's output directory will be, or how many CPUs the job
gets. A placeholder stands for such a value in a job's command, and is
replaced when the job runs.

| Placeholder | Is |
| --- | --- |
| `${out}` | The job's output directory. |
| `${cpus}` | The CPUs the job was given. |
| `${host.<name>}` | A host program's executable. |
| `${<tool>}`, `${<tool>.<program>}` | A tool's program, or one of its named programs. |
| `${root}` | In `export env`: the staged outputs of the exporting task's jobs. |

`out`, `cpus`, `host.<name>`, a tool's name and `root` are names whose
values are placeholders. They exist only where listed: in a task's body,
`${out}` is an unknown name.

Because a placeholder has no text yet when the recipe is evaluated, a
string that holds one can only be passed on, not examined. The same holds
for a string that holds a path, whose text differs from machine to
machine. Such a string is an error wherever evaluation needs its text:

- as a path;
- as an argument of `join`, `replace`, `starts_with`, `ends_with` or
  `split`;
- as the right side of `/`;
- as a key in `m[k]` or a map comprehension;
- in a job's `outputs` or `depfile`.

See [Evaluation time and job time](../language/expressions.md#evaluation-time-and-job-time).

## Types

[Types and values](../language/types.md) explains the types and how
values are converted. The types are:

- `string`, `bool`, `int`, `size`, `duration` and `path`;
- `list<T>` and `map<string, T>`;
- `enum { a, b, ... }`, whose values are the names it lists, written
  without quotes where a value of the type is expected. `jolt fmt` writes
  it with one space inside each brace. A configuration's own attribute
  declares no type: there, a single name alone or as an element of a
  list, as `optimize = off`, is an enum value whose type is the names
  the workspace's configurations give that attribute. See
  [Enum types](../language/types.md#enum-types);
- for a param or a `let`, the optional type `T?` of a type `T` that isn't
  a list or a map. Its values are those of `T` and `none`. `jolt fmt`
  writes the `?` directly after the type. See
  [Optional values](../language/types.md#optional-values);
- for a rule's param, also `tool` (a program that a task builds or the
  machine has, see [Tool params](../rules/tools-and-hosts.md#tool-params))
  and `layout` (see [Layout params](#layout-params)).

A path has the members `stem`, `ext`, `name` and `dir`, which ignore a
trailing `/` (`tree/`.name is `tree`). An element of a layout also has
`place`.

## Operators

The operators in order of precedence, from the one that binds tightest: indexing `xs[i]` and `m[k]`, member access `a.b` and calls
`f(...)` (left to right); `!`; the path operator `/` (left to right);
`as`; `+`; `in`; `==`, `!=`; `&&`; `||`; `x ?? y` (right to left); `cond ? a : b`.
Parentheses group. `x ?? y` is `x` unless it is `none`, else `y`; `x ==
none` and `x != none` test for `none`.

`p / s` is the path below the path `p` that the string `s` names: `s` is
relative and `/`-separated, and may hold several parts, so
`p / "a" / "b"` is `p / "a/b"`. A path into a dependency's artifact or a
job's output stays one; a workspace path stays a workspace path. `s` that
is absolute, empty, or has an empty or `..` part, a right side that isn't
a string, and a left side that isn't a path are evaluation errors at the
`/`. The path needn't exist when the recipe is evaluated: a job whose input
doesn't exist fails. `jolt fmt` writes one space on each side. See
[Types and values](../language/types.md#the-path-operator).

### Placing files in an artifact

An export block defines a named artifact of a task, and each of its
fields names files. By default a file is at the same path in the artifact
as in the output of the job that wrote it, so a rule's internal directory
names show in what dependents see. A placement says instead where the
files go in the artifact. A job's output path that isn't placed keeps its
path in the job's output. These forms place it:

- `"<dir>" / <source>`, with a string on the left and a job's output path,
  or a list of them, on the right: each file below `<dir>`. A directory
  places its contents (`"." / outputs("html/")[0]` places `html/` at the
  artifact's root with `html/` kept; see `strip`).
- `outputs(<suffix>, strip = N)` on the right of `/`: the first N parts of
  each file's path in the job's output are dropped, `strip = "all"` keeps
  only its name. `"." / outputs("html/", strip = 1)[0]` places the
  contents of `html/` at the root. `strip` anywhere else is an evaluation
  error.
- `outputs("<dir>/<pattern>")` with `*` or `**` on the right of `/`, in
  a rule's export block: the files of the job's output directory `<dir>/`
  that match the pattern, which the `artifact.layout` job finds once the
  job has run: `"lib/greeter" / outputs("lib/*.dll", strip = "all")`. A
  pattern that matches nothing places nothing; dependents read the
  files below the placement's directory.
- `<source> as "<dest>"`: exactly one file or directory, placed at
  `<dest>` (a directory's contents below it); a pattern on its left is an
  evaluation error. `as` binds looser than `/` and tighter than `+`, so
  `x as "a" + y as "b"` is two placements.

`<dir>` and `<dest>` are relative, `/`-separated, with no `..` part; `"."`
is the artifact's root, for `<dir>` only.

The artifact is laid out by its `artifact.layout` job, which Jolt runs
itself: it lays out the artifact from the jobs' outputs, links kept as
links. Dependent tasks read the fields as
paths into the laid-out artifact.

Two files at one place in an artifact are an error. When the recipe alone
shows the collision, it is an evaluation error at the export block. When
only the files that the jobs wrote show it, the `artifact.layout` job
fails.

`jolt fmt` writes `"lib" / x`, `x as "name"` and `strip = 1` with one
space on each side.

### Layout params

Some rules assemble a directory from files of several origins, as
`rule.tree` does for a package. A rule's param of type `layout`
(`param files: layout = []`) lets a task describe such a directory with
the same placements, outside an export block. Its value is a list of
paths, each with its place in the layout.

`"<dir>" / <source>` and `<source> as "<dest>"` take any path the task can
read:

- workspace files and directories (strings are paths relative to the
  recipe, `glob(...)`);
- files and directories of dependencies' artifacts (`tool.lib.files`);
- the results of earlier use lines.

Where a source goes below `<dir>` depends on what it is:

- A source of the task's own jobs (`outputs(...)` in a rule, with `strip`
  and patterns) is placed as in an export block, at its path in its job's
  output.
- Any other source is placed at its name: a file as its name, a directory
  with its files below its name. So `"lib" / tool.lib.files` puts
  `lib/libcore.so`, and `"www" / site.html.files` puts
  `www/html/index.html`.
- A path without a placement is placed at its name at the root.

This layout puts the tool's shared libraries in `lib/`, its program at
`bin/tool`, and `README.md` at the root:

```
use rule.tree {
  files = "lib" / tool.lib.files + tool.bin.program as "bin/tool" + ["README.md"]
}
```

A workspace rule (one you write in a `*.rules` file) reads each element
`p` of a layout param as a path, and its place as `p.place`, a string
(`"."` for the root; for a directory placed with `strip`, the directory
its files go into). It may pass the layout to a layout param of a later
use line, or to a field of its export block, where each element keeps its
place in the laid-out artifact. rule.tree's `files` is the only param that
also takes a `map<string, path>`.

These are evaluation errors at the param's value:

- a placement anywhere else, as `cxx.sources = "gen" / glob("src/*.c")`;
- a layout given to a `list<path>` param;
- an `as` with other than one file or directory on its left;
- a bad `<dir>` or `<dest>`;
- two elements placed at one path.

`jolt fmt` writes a layout value as it writes a layout expression.

<!-- TODO(docs): DSL-003 fixes that indexing binds tightest and DSL-002 that
`/` binds tighter than `+`, the comparisons and the logical operators.
The order of the others is the parser's (src/dsl/parser.cpp), not a
requirement's. -->

## Built-in functions

[Expressions and functions](../language/expressions.md) has examples of
each.

| Function | Arguments | Returns |
| --- | --- | --- |
| `glob` | one or more patterns | sorted `list<path>` of matching files (`*`, `?`, `**`) |
| `join` | `list<string>`, separator | `string` |
| `replace` | string, from, to | `string` with every `from` replaced |
| `split` | string, separator | `list<string>` |
| `starts_with` | string, prefix | `bool` |
| `ends_with` | string, suffix | `bool` |
| `filter_ext` | list of strings or paths, extension | the elements whose name ends with it |
| `unique` | list | the list without repeats, first kept |
| `sorted` | list of strings, paths or ints | the sorted list |
| `outputs` | suffix (rules only); `strip = N` or `"all"` on the right of a placement in an export block or a layout param | outputs of the rule's jobs so far |

A comprehension builds a list or a map from a list, with an optional
condition: `[for x in xs if cond: expr]` and
`{for x in xs if cond: key = value}`.

### Check functions

A check function asks the toolchain of the task's configuration a
question, and a cached check job (kind `cxx.check`) answers it;
[Checks](../guide/checks.md) explains them with examples. Each is called
as `cc.<name>(...)`, which compiles its check as C, or `cxx.<name>(...)`,
as C++. A check compiles and at most links; it never runs a program.

| Function | Arguments | Returns |
| --- | --- | --- |
| `has_header` | header name | `bool`: the preprocessor finds the header |
| `check_header` | header name | `bool`: a source that includes the header compiles |
| `has_header_symbol` | header name, symbol | `bool`: the header declares the symbol (a macro, function, variable or enumerator) |
| `has_function` | function name | `bool`: a program that takes the function's address links |
| `has_type` | type | `bool`: `sizeof(<type>)` compiles |
| `has_member` | type, member | `bool`: `sizeof(((<type> *)0)-><member>)` compiles |
| `sizeof` | type | `int`: the type's size in bytes for the target; -1 if the type doesn't compile |
| `alignment` | type | `int`: the type's alignment for the target; -1 if the type doesn't compile |
| `endian` | none | `string`: `"little"` or `"big"` |
| `compiles` | source: a string (its text) or a path (a workspace file) | `bool`: the source compiles to an object |
| `links` | source, as for `compiles` | `bool`: the source also links into a program |
| `has_argument` | flag | `bool`: the compiler accepts the flag, with unknown options as errors |
| `has_link_argument` | flag | `bool`: the linker accepts the flag, with its warnings as errors |
| `has_library` | library name, as `-l` takes it | `bool`: the linker finds the library |

Every check function also takes these optional named arguments:

| Named argument | Type | Default | Meaning |
| --- | --- | --- | --- |
| `includes` | `list<string>` | `[]` | a line `#include <name>` for each, at the start of the check's source |
| `prefix` | `string` | `""` | text after those lines and before the check's own |
| `defines` | `list<string>` | `[]` | given to the compiler as `cxx.defines` are |
| `flags` | `list<string>` | `[]` | given to the compiler as `cxx.flags` are |
| `std` | a value of `cxx.c_std` (`cc`) or `cxx.std` (`cxx`) | that param's default | the language standard |
| `requires` | list of `syslib.<name>` | `[]` | system libraries the check compiles and links with |
| `ldflags` | `list<string>` | `[]` | given to the linker; only `has_function`, `links`, `has_link_argument` and `has_library` take it |

A check function can be called where an expression is evaluated for one
task: in a task's body and its blocks, in the task bodies of a class or
component, in a preset that a task or its configuration applies, and in a
rule's body and its params' defaults. Elsewhere (`jolt.workspace`, a
`config` block, the definition of a toolchain, host program or system
library) a call is an error. Its arguments can't hold placeholders. In a
task or rule that calls `cc.<name>(...)`, nothing else can be named `cc`.

## Fixed value lists

The values Jolt accepts for the three attributes every configuration sets
([config blocks](workspace.md#config-blocks)).

| Subject | Values |
| --- | --- |
| `config.os` | `linux`, `macos`, `windows`, `none` |
| `config.arch` | `amd64`, `arm64`, `armv6m`, `armv7m`, `armv7em`, `armv8m.main`, `riscv32`, `riscv64`, `xtensa` |
| `config.toolchain` | `gcc`, `clang`, `msvc`: the kind of the configuration's C/C++ toolchain, also when it names a defined toolchain |
