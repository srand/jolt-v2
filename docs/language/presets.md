# Presets

The example has four tasks that compile C++, and each says
`cxx.warnings = "all"` for itself. A project would want more in common:
the C++ standard, the warning level, some flags. A **preset** is a named
group of values, defined once and applied to as many tasks as you like, so
that such settings live in one place. This page builds on
[Per-file values](file-blocks.md).

!!! note "The example"
    This page starts from `examples/tutorial/file-blocks/` in the Jolt
    repository and leaves the workspace as `examples/tutorial/presets/`. A
    preset `hello.cxx`, in a new `jolt.build` at the workspace root, holds
    the C++ settings of all tasks; `greet`, `greet.test`, `text` and
    `hello` use it instead of setting their warnings themselves.

## What the page adds

A preset is defined in a `jolt.build`, any of them. Settings for the whole
workspace fit best in a recipe at its root, which the example doesn't have
yet. Create it:

**`jolt.build`**

```jolt
# The C++ settings of every task of this workspace.
preset hello.cxx {
  cxx.std      = "c++20"
  cxx.warnings = "all"
  cxx.flags    = ["-fno-exceptions"]
}
```

`preset <name> { ... }` holds assignments, written exactly as in a task:
by task-scope address. This one sets the C++ standard, the warning level,
and a compiler option that turns exceptions off, since no code of the
example throws.

A task applies the preset with `use preset.<name>`. In each of the three
recipes, add that line after the `use rule...` line and remove
`cxx.warnings = "all"`, which the preset now provides. `jolt fmt` then
closes up the alignment. The library's recipe becomes:

**`text/jolt.build`**

```jolt
# Small helpers for strings.
task text {
  use rule.cxx.library
  use preset.hello.cxx
  cxx.sources = glob("src/*.cpp")
  cxx.headers = glob("include/**/*.h")
  export headers { incpaths = ["include"] }
}
```

`greet`'s recipe, with the line in both of its tasks:

**`greet/jolt.build`**

```jolt
# A static C++ library that makes greetings.
#
# Its headers export makes include/ visible to the tasks that require it.
task greet {
  # The language of the greetings.
  param lang: string in ["en", "sv"] = "en"
  use rule.cxx.library
  use preset.hello.cxx
  requires = [text]
  let version = "1.2.0"
  let words = { en = "Hello", sv = "Hej" }
  cxx.sources = [for f in glob("src/*.cpp") if !ends_with(f.name, "_test.cpp"): f]
  cxx.headers = glob("include/**/*.h")
  cxx.defines = ["GREET_VERSION=\"${version}\"", "GREET_WORD=\"${words[lang]}\""]
  cxx.flags  += ["-fno-rtti"] # the library uses no run-time type information
  file "src/shout.cpp" {
    cxx.defines += ["GREET_SHOUT_MARKS=3"]
    cxx.flags   += ["-O2"]
  }
  export headers {
    incpaths = ["include"]
    defines  = ["GREET_HAS_SHOUT"]
  }
}

# The tests of greet: a program that exits with 0 when they pass.
task greet.test {
  use rule.cxx.executable
  use preset.hello.cxx
  requires    = [greet]
  cxx.sources = glob("src/*_test.cpp")
}
```

And the start of the task `hello`:

**`hello/jolt.build`** (part)

```jolt
  use rule.cxx.executable
  use preset.hello.cxx
  requires    = [greet { lang = lang }]
  cxx.sources = ["main.cpp"]
  cxx.defines = ["HELLO_VARIANT=\"${config.variant}\""]
```

Build:

```console
$ jolt build
succeeded index . (0.0 s)
succeeded text@linux-amd64-gcc cxx.compile src/text.cpp.o (0.4 s)
succeeded greet@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.4 s)
succeeded greet@linux-amd64-gcc cxx.compile src/shout.cpp.o (0.5 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.5 s)
succeeded greet.test@linux-amd64-gcc cxx.compile src/greet_test.cpp.o (0.5 s)
succeeded text@linux-amd64-gcc cxx.archive libtext.a (0.0 s)
succeeded greet@linux-amd64-gcc cxx.archive libgreet.a (0.0 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
succeeded greet.test@linux-amd64-gcc cxx.link greet.test (0.1 s)
build succeeded in 0.7 s
```

Everything was compiled again, because every compile got a new option,
`-fno-exceptions`. From now on, a change to the project's C++ settings is
a change to one file.

## How preset values combine

A preset's values apply **as if they were written first in the task's
body**, before the task's own assignments. Everything else follows from
that one rule, and from what `=` and `+=` mean:

- In the task, `=` replaces a preset's value and `+=` appends to it.
- Several `use preset` lines apply in order: a later preset's `=` replaces
  an earlier one's value, and its `+=` appends.

`greet` shows it. The preset sets `cxx.flags = ["-fno-exceptions"]`, the
task adds `-fno-rtti` with `+=`, and the file block adds `-O2` for one
file. This is the line from [Files and syntax](files-and-syntax.md) that
used `+=` where `=` would have done: now there is a value to add to.
`jolt inspect` shows the result, and where each value came from:

```console
$ jolt inspect greet
...
    cxx.flags = [-fno-exceptions, -fno-rtti]  from the task "greet" at greet/jolt.build line 15, and other contributions
...
    cxx.std = c++20  from the preset "hello.cxx" at jolt.build line 3
...
    cxx.warnings = all  from the preset "hello.cxx" at jolt.build line 4
...
```

Had `greet` written `cxx.flags = ["-fno-rtti"]`, it would have replaced
the preset's value and compiled with exceptions on.

Three more rules:

- A preset can use other presets. Their values come first, in the order of
  its `use` lines, then its own:

  ```jolt
  preset hello.program {
    use preset.hello.cxx
    cxx.ldflags = ["-static-libstdc++", "-static-libgcc"]
  }
  ```

  (This recipe, and the others on this page without a file name above
  them, illustrate a point. They aren't part of the tutorial workspace,
  and you don't need to type them in.)
- A preset value that no rule of the task declares is ignored for that
  task, unless a use block of the task reads its address, which then gets
  the preset's value. One preset can therefore hold settings for both
  libraries and executables, or for several rule families.
- A relative path in a preset stays relative to the preset's own recipe
  directory, wherever the preset is used. `cxx.incpaths = ["include"]` in
  `hello.cxx`, which is defined in the root's `jolt.build`, would mean
  `include` at the workspace root, also for the task in `text/`.

Using a preset that doesn't exist is an error naming it:

```text
text/jolt.build:4:3: there is no preset named "preset.hello.cx"
```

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
in it, with `use preset.<name>` lines in its `config` block. Those values
come before everything else a task gets, also before the presets of its
own `use preset` lines.

This is an alternative to what the example does. `hello` chooses its
optimization with a `switch` on the attribute `variant`
([Switch and configuration reads](switch.md)), which affects `hello`
alone. A preset in the release configuration's block would set the
optimization of every task built in it. See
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
fingerprints only through them. Changing `cxx.std` in `hello.cxx` rebuilds
the compiles of every task that uses the preset, and nothing else.

Next: [Task inheritance](inheritance.md).
