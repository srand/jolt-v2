# Presets

A **preset** is a named group of values, defined once in any `jolt.build`
and applied to several tasks with `use preset.<name>`. Use one for settings
that many tasks share, such as the C++ standard and warning level of a
project:

```jolt
# The C++ settings of our own code.
preset jolt.cxx {
  cxx.std      = "c++26"
  cxx.optimize = "speed"
  cxx.warnings = "error"
  cxx.cxxflags = ["-freflection"]
}

task jolt.lib {
  use rule.cxx.library
  use preset.jolt.cxx
  cxx.sources = glob("src/*/*.cpp")
}

task jolt.cli {
  use rule.cxx.executable
  use preset.jolt.cxx
  requires      = [jolt.lib]
  cxx.sources   = glob("cmd/jolt/*.cpp")
  cxx.cxxflags += ["-pedantic"]
}
```

`jolt.cli` compiles its C++ sources with the flags
`["-freflection", "-pedantic"]`.

Example: `examples/configs` in the Jolt repository applies one preset to two tasks.

## How preset values combine

- A preset's values apply as if written first in the task's body, before
  the task's own assignments. In the task, `=` replaces a preset's value
  and `+=` appends to it.
- Several `use preset` lines apply in order: a later preset's `=` replaces
  an earlier one's value, and its `+=` appends.
- A preset can use other presets; their values come first, in the order of
  its `use` lines, then its own:

  ```jolt
  preset jolt.program {
    use preset.jolt.cxx
    cxx.ldflags = ["-static-libstdc++", "-static-libgcc"]
  }
  ```

- A preset value that no rule of the task declares is ignored for that
  task, unless a use block of the task reads its address, which then gets
  the preset's value. One preset can therefore hold settings for both
  libraries and executables, or for several rule families.
- A relative path in a preset stays relative to the preset's own recipe
  directory, wherever the preset is used. `cxx.incpaths = ["include"]` in a
  preset in the workspace root's `jolt.build` means `include` at the root,
  even for a task in `third_party/`.

## What a preset may hold

A preset holds only assignments (`=` and `+=`), `use preset.<name>` and
`use final preset.<name>` lines and [`let` lines](expressions.md#locals). A `use rule` line, `requires`, an `export` or `file` block, a
`param` or `env` in a preset is an error naming the statement.

A preset isn't a task: it can't be built, required or listed, and has no
jobs or artifacts. Preset names follow the rules of task names (dotted
names allowed) and are unique across the workspace; a preset may share its
name with a task.

`use preset.<name>` in a use block, as in
`use rule.cxx.library { use preset.jolt.cxx }`, applies the preset to that
rule only: its values at the addresses of the rule's params set those
params, as if written first in the block, and its other values are
ignored. Task scope doesn't change, so the task's other rules don't see
them. See [Values for one rule only](data-flow.md#values-for-one-rule-only).

`use preset.<name>` in a [component](classes.md) applies the preset to
every task the component generates, before the values of the component and
its classes. In a task block of a class, it applies to the tasks that block
generates.

## Final presets

`use final preset.<name>` applies a preset that nothing after it may
undo, as for an ABI setting every task of a product must keep:

```jolt
preset abi {
  cxx.std      = "c++23"
  cxx.defines += ["ABI=2"]
}

task jolt.lib {
  use rule.cxx.library
  use final preset.abi
  cxx.sources = ["a.cpp"]
  cxx.defines = ["LIB"]
}
```

- Its `=` values apply where the line stands, replacing what came before.
  Setting the same address with `=` afterwards, in the task, a later
  preset, a file block, a derived task or an override, is an error naming
  both assignments and the `use final` line.
- Its `+=` values are appended after everything else the task gives the
  address, so no `=` drops them: `jolt.lib` above compiles with
  `-DLIB -DABI=2`. Several final presets append in the order of their use
  lines.
- A use block that sets a param a final preset sets with `=`, or an
  `inherit` statement that keeps its value from the rule, is an error.
- A preset applied as final isn't applied again by a later
  `use preset.<name>` of the same preset.

`use final` may stand wherever `use preset` may, a configuration's
`config` block included; anything but a preset after `final` is an error.

## Presets of a configuration

A configuration in `jolt.workspace` can apply presets to every task built
in it, with `use preset.<name>` lines in its `config` block, as for debug
and release builds. Those values come before everything else a task gets,
also before the presets of its own `use preset` lines. See
[Build variants](../guide/configurations.md#build-variants-presets-for-a-configuration).

## Builtin presets

Jolt ships presets of its own, such as `preset.release`,
`preset.debug`, `preset.cxx.strict` and `preset.cxx.asan`, which apply
like a workspace's presets without being defined in it; the
[builtin presets](../reference/builtin-presets.md) page lists them and
their values. Their names are reserved: a workspace preset named like one
of them, or whose name starts with the family of a builtin rule, such as
`preset cxx.mine`, is an error.

## Fingerprints

A preset's values reach rules like the task's own values, and change
fingerprints only through them. Changing `cxx.optimize` in `jolt.cxx`
rebuilds the compiles of every task that uses the preset, and nothing
else.

Next: [Task inheritance](inheritance.md).
