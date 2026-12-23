# Task inheritance

Sometimes you want a second task that is almost an existing one: the same
program with another default, or built another way. Copying the task
would work until the two copies drift apart. `task <name> : <base> { ... }`
defines a task **from** another task: it gets everything the base task
has, and states only the difference. This page builds on
[Presets](presets.md).

A preset shares values between tasks that are otherwise unrelated.
Inheritance shares a whole task: its rules, dependencies, parameters and
values.

!!! note "The example"
    This page starts from `examples/tutorial/presets/` in the Jolt
    repository and leaves the workspace as `examples/tutorial/inheritance/`.
    Two tasks derived from `hello` are added to `hello/jolt.build`: `hej`,
    the program with Swedish as its default language, and `hello.debug`,
    the program built for a debugger in every configuration.
    `hello/main.cpp` gets three lines for the latter.

## What the page adds

In `hello/jolt.build`, add two tasks after the task `hello`:

**`hello/jolt.build`** (part)

```jolt
# hello in Swedish: the same program, with another default language.
task hej : hello {
  param lang: string in ["en", "sv"] = "sv"
}

# hello without optimization in every configuration, for a debugger.
task hello.debug : hello {
  cxx.optimize   = "none"
  cxx.debug_info = true
  cxx.defines   += ["HELLO_DEBUG"]
}
```

And let the program say what it was given when it is a debug build:

**`hello/main.cpp`** (part)

```cpp
    std::string name = argc > 1 ? argv[1] : "world";
#ifdef HELLO_DEBUG
    std::cerr << "hello: " << argc - 1 << " argument(s)\n";
#endif
```

Build the two new tasks, the second in the release configuration, and run
them:

```console
$ jolt build hej hello.debug@linux-amd64-gcc-release
succeeded index . (0.0 s)
succeeded greet:lang=sv@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.4 s)
succeeded greet:lang=sv@linux-amd64-gcc cxx.compile src/shout.cpp.o (0.5 s)
succeeded greet:lang=sv@linux-amd64-gcc cxx.archive libgreet.a (0.0 s)
succeeded hej@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded hello.debug@linux-amd64-gcc-release cxx.compile main.cpp.o (0.4 s)
succeeded hello.debug@linux-amd64-gcc-release cxx.link hello.debug (0.1 s)
succeeded hej@linux-amd64-gcc cxx.link hej (0.1 s)
build succeeded in 0.8 s
$ .jolt/out/linux-amd64-gcc/hej/bin/hej Jolt
Hej, Jolt!
$ .jolt/out/linux-amd64-gcc-release/hello.debug/bin/hello.debug Jolt
hello: 1 argument(s)
Hello, Jolt!
```

Neither new task names a rule, a source file or a dependency, and both
built a program from `main.cpp` linked with `greet`. They have it from
`hello`. The programs are named after their tasks, `hej` and
`hello.debug`.

## What the new task gets

The task after the colon is the **base task**; the new one is **derived**
from it. The derived task gets everything in the base task's body, as if
it were written first in its own body, in the base task's order:

- params, assignments and `requires` entries;
- `use preset` lines, and `use` lines with their use blocks (and their
  results, for `r = use rule.<name>`);
- export blocks, file blocks, switch blocks and resources blocks;
- `env` lines and the `use config` line.

Then come its own statements, which change what was inherited by the usual
meaning of `=` and `+=`:

- `name = value` replaces an inherited value.
- `name += [...]` appends to it.
- `requires += [...]` adds dependencies; `requires = [...]` replaces them.
- A `use config` line replaces the inherited one.

Read `hello.debug` that way. It inherits `hello`'s `switch`, which in the
release configuration sets `cxx.optimize = "speed"` and
`cxx.debug_info = false`. Its own two assignments come after and replace
both, so it is unoptimized and has debug information in every
configuration. `cxx.defines += ["HELLO_DEBUG"]` keeps the inherited
`HELLO_VARIANT` define and adds one.

`jolt inspect` names the base task as the origin of an inherited value:

```console
$ jolt inspect hello.debug
...
    cxx.sources = [hello/main.cpp]  from the base task "hello" at hello/jolt.build line 8
...
    cxx.defines = [HELLO_VARIANT="debug", HELLO_DEBUG]  from the task "hello.debug" at hello/jolt.build line 32, and other contributions
...
    cxx.optimize = none  from the task "hello.debug" at hello/jolt.build line 30
...
```

More about what is inherited:

- The derived task uses the base task's rules, in the base task's order
  and before the rules it names itself, and its own use, export and file
  blocks may read the inherited results.
- An inherited value that none of its rules declares is ignored. Only the
  names assigned in its own body must be declared by one of its rules.
- Inherited values keep the file they were written in, so an inherited
  relative path stays relative to the base task's directory. The base may
  be defined in any `jolt.build`.
- The inherited statements read the base task's
  [locals](expressions.md#locals) as the base does; the new task's own
  body doesn't see them.
- An export block of the new task for an artifact that an inherited
  export block also adds to applies after the inherited one.

The new task is separate from the base task. It is requested and required
by its own name, it is listed by `jolt list`, and its params are bound
like any task's. Building `hej` doesn't build `hello`.

## Another default for a parameter

```jolt
task hej : hello {
  param lang: string in ["en", "sv"] = "sv"
}
```

A derived task may declare an inherited param again, with the same type,
to give it another default, other allowed values or another
[range](tasks.md#a-range-for-an-int-parameter). `hej` is `hello` with
`sv` as the default language. Everything that reads `lang` is inherited
and now sees `"sv"`, including the `requires` entry
`greet { lang = lang }`:

```console
$ jolt inspect hej
hej  (hello/jolt.build line 24)
  hello in Swedish: the same program, with another default language.

Parameters
  lang: string in [en, sv] = sv    sv (default)

Instance
  hej@linux-amd64-gcc
...
Dependencies
  greet:lang=sv@linux-amd64-gcc
...
```

The parameter is still a parameter: `jolt build hej:lang=en` is allowed.
Declaring it again with another type is an error naming both
declarations.

## Amending an inherited use block

The recipes in the rest of this page illustrate one point each. They
aren't part of the tutorial workspace, and you don't need to type them in.

A `use rule.<name> { ... }` line for a rule the base task already uses
doesn't use the rule again: it amends the inherited use block. Its
statements apply after the inherited block's, and the rule runs once, where
the inherited use line stands:

```jolt
task hello.trace : hello {
  use rule.cxx.executable { defines += ["HELLO_TRACE"] }
}
```

It is an error to amend a rule the base task uses more than once, to
assign the line (`r = use rule.<name> { ... }`: amend the inherited one
with `use rule.<name> { ... }` instead) and to write it without a block,
which would change nothing.

## Abstract tasks

A new task can't drop an inherited use line or export block. Two tasks
that share settings but not rules derive from an **abstract task**, which
holds only what they share:

```jolt
abstract task jolt.cli.common {
  requires    = [jolt.lib]
  cxx.sources = glob("src/*.cpp")
  cxx.defines = ["JOLT_CLI"]
}

task jolt.cli : jolt.cli.common {
  use rule.cxx.executable
}

task jolt.cli.objs : jolt.cli.common {
  use rule.cxx.library
}
```

Here `jolt.cli` is a program and `jolt.cli.objs` a library, from the same
sources, dependencies and defines.

An abstract task is only a base: it is never built, may leave params
unbound and values unset, and isn't listed by `jolt list`. Requesting it,
requiring it, or naming it as a tool is an error saying that it is
abstract. Only a task at the top level of a `jolt.build` can be abstract.

An abstract task may leave a param without a default, for each derived
task to give it one:

```jolt
abstract task fw.base {
  param board: string
  use rule.cxx.executable
  cxx.defines = ["BOARD=${board}"]
}

task fw.nrf : fw.base {
  param board: string = "nrf52"
  cxx.sources = ["main.cpp"]
}
```

The base task may itself inherit from another task; the chain applies from
the first base. A cycle is an error naming the tasks in it, and a base that
doesn't exist is an error naming it.

Next: [Overriding included tasks](overrides.md).
