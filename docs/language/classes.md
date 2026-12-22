# Classes and components

The example has two libraries, `greet` and `text`, and their recipes say
nearly the same thing: sources in `src/`, headers in `include/`, the
project's preset, an include path for whoever requires the library. One of
them has a test program; the other ought to. A project with twenty
libraries would repeat this twenty times, and each copy would drift a
little.

A **class** is such a pattern written once: a template for one or more
tasks. A **component** applies classes to one directory and gives the
pattern its name there. This page builds on
[Overriding included tasks](overrides.md).

The three ways of sharing between tasks, side by side:

| | Shares | The tasks that share |
| --- | --- | --- |
| [Preset](presets.md) | values | are written out one by one, and each uses the preset |
| [Inheritance](inheritance.md) | one whole task | are written out one by one, each derived from the base |
| Class | a pattern of several tasks | aren't written out at all: the class generates them |

!!! note "The example"
    This page starts from `examples/tutorial/overrides/` in the Jolt
    repository and leaves the workspace as `examples/tutorial/classes/`. A
    class `cxx_library` describes "a C++ library and its tests". `text` and
    `greet` become components that apply it, which gives `text` a test
    program too. The tests move from `src/` to a directory `test/` of
    their own.

## What the page adds

**A rules directory.** Classes aren't written in `jolt.build` files. They
live in files named `*.classes` in the workspace's **rules directory**,
together with [rules of your own](../rules/writing-rules.md), and are
visible in every recipe of the workspace. The `workspace` block names the
directory:

**`jolt.workspace`** (part)

```jolt
workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
  include        = ["third_party/banner"]
}
```

**The class.** Create the directory `rules/` with one file:

**`rules/cxx.classes`**

```jolt
# A C++ library with its tests, in a directory laid out as include/, src/
# and test/. It generates the library, named like the component, and
# <name>.test, a program that exits with 0 when the tests pass.
class cxx_library {
  # The tasks the library requires.
  param deps: list<task> = []

  task ${name} {
    use rule.cxx.library
    use preset.hello.cxx
    requires    = deps
    cxx.sources = glob("src/*.cpp")
    cxx.headers = glob("include/**/*.h")
    export headers { incpaths = ["include"] }
  }

  task ${name}.test {
    use rule.cxx.executable
    use preset.hello.cxx
    requires    = [${name}]
    cxx.sources = glob("test/*.cpp")
  }
}
```

**Two components.** The recipe of `text` shrinks to a component that
applies the class:

**`text/jolt.build`**

```jolt
# Small helpers for strings.
component text {
  use class.cxx_library
}
```

The class expects tests in `test/`, so `text` gets one:

**`text/test/text_test.cpp`**

```cpp
#include <iostream>

#include "text/text.h"

int main() {
    const bool ok = text::Upper("Hello, world!") == "HELLO, WORLD!" && text::Upper("") == "";
    std::cout << (ok ? "text: all tests passed" : "text: tests failed") << "\n";
    return ok ? 0 : 1;
}
```

`greet` becomes a component as well. It keeps what is special about it:
its dependency, its file block, and the parameter, defines and flag of
the library task:

**`greet/jolt.build`**

```jolt
# A static C++ library that makes greetings, and its tests.
component greet {
  use class.cxx_library
  deps = [text]
  file "src/shout.cpp" {
    cxx.defines += ["GREET_SHOUT_MARKS=3"]
    cxx.flags   += ["-O2"]
  }
  task greet {
    # The language of the greetings.
    param lang: string in ["en", "sv"] = "en"
    let version = "1.2.0"
    let words = { en = "Hello", sv = "Hej" }
    cxx.defines = ["GREET_VERSION=\"${version}\"", "GREET_WORD=\"${words[lang]}\""]
    cxx.flags  += ["-fno-rtti"] # the library uses no run-time type information
    export headers { defines = ["GREET_HAS_SHOUT"] }
  }
}
```

Move `greet`'s test to where the class looks for it, from
`greet/src/greet_test.cpp` to `greet/test/greet_test.cpp`. Its content
doesn't change:

**`greet/src/greet_test.cpp`** (removed)

**`greet/test/greet_test.cpp`**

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
    failures += Check(greet::Shout("world"), "HELLO, WORLD!!!");
    std::cout << (failures == 0 ? "greet: all tests passed" : "greet: tests failed") << "\n";
    return failures == 0 ? 0 : 1;
}
```

Finally, the default task builds the new test too:

**`hello/jolt.build`** (part)

```jolt
# What a bare "jolt build" builds: the program and the tests.
task default {
  requires = [hello, greet.test, text.test]
}
```

Build, list the tasks, and run the new test:

```console
$ jolt build
succeeded index . (0.0 s)
succeeded text.test@linux-amd64-gcc cxx.compile test/text_test.cpp.o (0.5 s)
succeeded greet.test@linux-amd64-gcc cxx.compile test/greet_test.cpp.o (0.5 s)
succeeded text.test@linux-amd64-gcc cxx.link text.test (0.1 s)
succeeded greet.test@linux-amd64-gcc cxx.link greet.test (0.1 s)
build succeeded in 0.7 s
$ jolt list
banner
default
greet
greet.test
hej
hello
hello.debug
hello.dist
text
text.test
$ .jolt/out/linux-amd64-gcc/text.test/bin/text.test
text: all tests passed
```

`jolt list` shows `greet`, `greet.test`, `text` and `text.test`, although
no recipe has a `task text` any more. The class generated them. They are
tasks like any other: built, required, requested and inspected by their
names.

Notice what the build did not do: it compiled no library source. The
generated `greet` and `text` run exactly the jobs the hand-written tasks
ran, so their results were already in the cache. Only the test programs,
whose sources moved, were built.

## Reading the class

```jolt
class cxx_library {
  param deps: list<task> = []

  task ${name} { ... }

  task ${name}.test { ... }
}
```

A class holds `param` entries and **task blocks**. In the name of a task
block, `${name}` stands for the name of the component that applies the
class. Applied by `component text`, this class generates the tasks `text`
and `text.test`; applied by `component greet`, `greet` and `greet.test`.

Inside a task block you write what you would write in a task. Three
things are particular to a class:

- **`${name}` in a `requires` entry** names a task the class itself
  generates: `requires = [${name}]` makes the test program require its
  library.
- **Paths are relative to the component's directory**, not to the rules
  directory that holds the class. `glob("src/*.cpp")` means
  `text/src/*.cpp` for `component text` and `greet/src/*.cpp` for
  `component greet`. That is what lets one class serve every directory
  with the same layout. ([Paths in a class](#paths-in-a-class) below.)
- **A class's params are the component's knobs.** `deps` is one: the
  tasks the library requires, a list of tasks, empty unless the component
  says otherwise. The class decides what a param is used for; here it
  becomes the library's `requires`.
  ([Dependencies as a param](#dependencies-as-a-param) below.)

Now the earlier change of this page that looked like a detail makes
sense: the tests moved to `test/` so that the class can tell sources from
tests by their directory. The comprehension that filtered `_test.cpp` out
of `greet`'s sources is gone.

## Reading the components

```jolt
component text {
  use class.cxx_library
}
```

A component is defined in a `jolt.build`. `use class.<name>` applies a
class, and the component's name becomes `${name}`. `text` needs nothing
else: every param of the class has a default.

```jolt
component greet {
  use class.cxx_library
  deps = [text]
  file "src/shout.cpp" { ... }
  task greet { ... }
}
```

`greet` shows the three ways a component adjusts what a class generates:

- **It sets a param of the class**: `deps = [text]`. The value is written
  as a `requires` list.
- **It holds a [file block](file-blocks.md)**, which applies to every
  generated task with a matching source. Here that is the library, the
  only task with `src/shout.cpp` among its sources.
- **It adjusts one generated task** with `task <generated name> { ... }`.
  This doesn't define a task; the class did. Its statements are added to
  the generated task `greet`: the parameter `lang`, the two locals, the
  defines and the flag. Its `export headers` block applies after the
  class's, so the library exports the class's include path and the
  component's define.

A component is checked like a task. Setting a value that no class it uses
declares is an error:

```text
greet/jolt.build:5:3: no class used by the component "greet" declares "libs"
```

`jolt inspect` tells where a generated task's values come from, the class
or the component:

```console
$ jolt inspect greet
...
    cxx.sources = [greet/src/greet.cpp, greet/src/shout.cpp]  from the class "cxx_library" at rules/cxx.classes line 12
...
```

## More about classes

The recipes in the rest of this page illustrate one point each. They
aren't part of the tutorial workspace, and you don't need to type them in.

### Several classes, shared values

A component can apply several classes, and a class's params can carry
any values, not only dependencies. Here two classes both declare
`sources` and `defines`:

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

A component that applies both:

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
