# Classes and components

When many directories follow the same pattern, such as "a library, its
test program and a static analysis task", write the pattern once as a
**class** and stamp it out with a **component**.

## A class

A class is defined in a `*.classes` file in the workspace's rules
directory. It declares `param` entries and contains task blocks whose names
may use `${name}`, the name of the component that applies it:

```jolt
# build/rules/cxx.classes
class cxx_component {
  param sources: list<path>
  param defines: list<string> = []

  task ${name} {
    use rule.cxx.library
    cxx.sources = sources
    cxx.defines = defines
  }

  task ${name}.test {
    use rule.cxx.executable
    requires    = [${name}]
    cxx.sources = sources
  }
}

class clang_tidy {
  param sources: list<path>
  param defines: list<string> = []

  task ${name}.tidy {
    use rule.tidy
    tidy.sources = sources
    tidy.defines = defines
  }
}
```

Here `rule.tidy` stands for a workspace rule that declares `tidy.sources`
and `tidy.defines`. A class's params are its own names (`sources`, not
`cxx.sources`): the class decides which rule params they feed.

A class may use other classes with `use class.<name>`. A cycle between
classes is an error naming them. A class declares its params outside any
switch.

## A component

A component is defined in a `jolt.build`. It applies classes with
`use class.<name>` and holds the values they share:

```jolt
# net/jolt.build
component net {
  use class.cxx_component
  use class.clang_tidy { defines += ["TIDY"] }
  sources = glob("src/*.cpp")
  defines = ["NET_STATIC"]
}
```

This generates the tasks `net`, `net.test` and `net.tidy`, which you build,
require and list like any task.

- A component's values form one shared set: each class receives the
  component's value for each param it declares. `net` and `net.tidy` get
  the same sources.
- `use class.<name> { ... }` sets or adds values for that class, and the
  classes it uses, only. `net.tidy` gets `["NET_STATIC", "TIDY"]`; `net`
  gets `["NET_STATIC"]`. A value in a use block must be declared by that
  class or a class it uses.
- A value no class declares is an error, and so are two classes declaring
  one param with different types.
- The order of the `use class` lines doesn't change the result. A class
  sees only the component's values and its own use block, never another
  class's tasks.
- A generated task name that clashes with another task is an error naming
  the component and the other task.

### Dependencies as a param

A class's param of type `list<task>` passes each component's dependencies
to the tasks the class generates, so that one class serves components
with different dependencies:

```jolt
# build/rules/cxx.classes
class cxx_component {
  param sources: list<path>
  param deps: list<task> = []

  task ${name} {
    use rule.cxx.library
    requires    = deps
    cxx.sources = sources
  }

  task ${name}.test {
    use rule.cxx.executable
    requires    = [${name}] + deps
    cxx.sources = glob("test/*.cpp")
  }
}
```

```jolt
# net/jolt.build
component net {
  use class.cxx_component
  sources = glob("src/*.cpp")
  deps    = [zlib, private openssl, codegen@exec, proto { lite = true }]
}
```

- A value of a `list<task>` param is written as a `requires` list, in the
  component, in a `use class.<name> { ... }` block and as the param's
  default: each entry is a task name, optionally with `@<config>` or
  `@exec`, a binding block and `private`. The declared type makes the
  entries task references, not reads of names. `${name}` may appear in an
  entry's name. `=` and `+=` work as for other params.
- In the class, `requires = <value>`, `requires += <value>` and `+`
  between such values and lists written in place give the generated task
  the entries exactly as if they were written in its `requires`: their
  configuration, bindings and `private`, and they count as its direct
  dependencies for `<task>.<artifact>.<field>`.
- A task that doesn't exist is an error naming it, where the entry is
  written (the component, the use block or the default) and the class's
  `requires` line that used it.
- `list<task>` is a type of class params only. A `list<task>` where
  another type is expected, as `cxx.defines = deps`, or another type where
  `list<task>` is expected, as `deps = ["zlib"]`, is a type error.

An element has the members `name` (the task's name as written), `config`
(the configuration after `@`, `"exec"` for `@exec`, or `none`), `private`
(a `bool`) and `params` (the binding block's values as strings, a
`map<string, string>`). A comprehension reads them anywhere in the class:

```jolt
notes.names = [for d in deps: d.config == none ? d.name : "${d.name}@${d.config}"]
```

An element can't be part of a string: write `${d.name}`, not `${d}`.

A class can also generate tasks per element with `for each`, which holds
task blocks and switches of task blocks:

```jolt
class link_checks {
  param deps: list<task> = []

  for each d in deps {
    task ${name}.links.${d.name} {
      use rule.link_check
      link_check.target = "${d.name}"
    }
  }
}
```

With `deps = [zlib, openssl]`, `component net` generates `net.links.zlib`
and `net.links.openssl`. The list is evaluated when the component is
expanded, before any configuration applies, so a `for each` can't iterate
over a value the component sets in a `switch` case. Two elements that
generate one task name are an error, as any generated name used twice is.

### Paths in a class

A relative path or glob pattern written in a class is relative to the
directory of the component that applies the class, not to the rules
directory that holds the `*.classes` file. That holds everywhere in the
class: param defaults, task blocks, use, export and file blocks, switches,
`requires` entries, and the classes it uses.

```jolt
# build/rules/cxx.classes
class cxx_library {
  param sources: list<path> = glob("src/*.cpp")

  task ${name}.library {
    use rule.cxx.library
    cxx.sources = sources
    export headers { incpaths += ["include"] }
  }
}
```

Applied by `component net` in `net/jolt.build`, the class compiles
`net/src/*.cpp` and exports the include path `net/include`. Errors still
name the class's file and line, and so does `jolt inspect` for the values
the class sets.

### Adjusting a generated task

Inside a component, `task <generated name> { ... }` adds to or sets the
values that the rules of a generated task read:

```jolt
component net {
  use class.cxx_component
  sources = glob("src/*.cpp")
  task net.test {
    env += ["NET_TEST_PORT"]
  }
}
```

It can't remove a generated task, and it can't assign the generated task's
own params, which only requests and `requires` entries bind.

A component may also hold [file blocks](file-blocks.md), which apply to
every generated task with a matching source, and `use preset.<name>`
lines, which apply the [preset](presets.md) to every generated task.

## Tasks that exist only in some configurations

A class can generate a task inside a `switch` case:

```jolt
class cxx_checks {
  switch config.os {
    case "linux" {
      task ${name}.valgrind {
        use rule.valgrind
      }
    }
  }
}
```

`net.valgrind` exists only in configurations with `os = "linux"`.
Requesting or requiring it in another configuration is an error naming the
task and the configuration. `jolt list`, which reads no configuration,
lists every task that any case can generate. Task names must be unique
across all cases, even cases that can never apply together.

Next: [No hidden inputs](hermetic.md).
