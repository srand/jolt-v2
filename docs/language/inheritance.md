# Task inheritance

`task <name> : <base> { ... }` defines a task from another task. Use it for
a variant of a task, such as a debug build of an executable:

```jolt
task jolt.cli {
  use rule.cxx.executable
  requires    = [jolt.lib]
  cxx.sources = glob("src/*.cpp")
  cxx.defines = ["JOLT_CLI"]
}

task jolt.cli.debug : jolt.cli {
  cxx.optimize = "none"
}
```

`jolt.cli.debug` compiles and links the same sources as `jolt.cli`, with
`-O0`.

## What the new task gets

- Everything in the base task's body, as if it were written first in its
  own body, in the base task's order: params, assignments, `requires`
  entries, `use preset` lines, `use` lines with their use blocks (and their
  results, for `r = use rule.<name>`), export blocks, file blocks, switch
  blocks, resources blocks, `env` lines and the `use config` line.
- So it uses the base task's rules, in the base task's order and before
  the rules it names itself, and its own use, export and file blocks may
  read the inherited results.
- In its body, `name = value` replaces an inherited value and
  `name += [...]` appends to it. `requires += [...]` adds dependencies;
  `requires = [...]` replaces them. A `use config` line replaces the
  inherited one.
- An inherited value that none of its rules declares is ignored. Only the
  names assigned in its own body must be declared by one of its rules.
- Inherited values keep the file they were written in, so an inherited
  relative path stays relative to the base task's directory. The base may
  be defined in any `jolt.build`.
- The inherited statements read the base task's [locals](expressions.md#locals)
  as the base does; the new task's own body doesn't see them.

An export block of the new task for an artifact an inherited export block
also adds to applies after the inherited one.

## Amending an inherited use block

A `use rule.<name> { ... }` line for a rule the base task already uses
doesn't use the rule again: it amends the inherited use block. Its
statements apply after the inherited block's, and the rule runs once, where
the inherited use line stands:

```jolt
task jolt.cli.trace : jolt.cli {
  use rule.cxx.executable { defines += ["TRACE"] }
}
```

It is an error to amend a rule the base task uses more than once, to
assign the line (`r = use rule.<name> { ... }`: amend the inherited one
with `use rule.<name> { ... }` instead) and to write it without a block,
which would change nothing.

## Abstract tasks

A new task can't drop an inherited use line or export block. Two tasks
that share settings but not rules derive from an abstract task, which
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

An abstract task is only a base: it is never built, may leave params
unbound and values unset, and isn't listed by `jolt list`. Requesting it,
requiring it, or naming it as a tool is an error saying that it is
abstract. Only a task at the top level of a `jolt.build` can be abstract.

A derived task may declare an inherited param again with the same type,
to give it a default or other allowed values:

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

Declaring it with another type is an error naming both declarations.

The base task may itself inherit from another task; the chain applies from
the first base. A cycle is an error naming the tasks in it, and a base that
doesn't exist is an error naming it.

The new task is separate from the base task: it is requested and required
by its own name, and its params are bound like any task's.

Next: [Overriding included tasks](overrides.md).
