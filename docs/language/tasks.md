# Tasks, parameters and dependencies

You have written four tasks by now. This page looks at the task itself:
how a task takes **parameters**, so that one definition builds several
variants; how a request on the command line sets them; and what
`requires` can say beyond a task's name. It builds on
[Expressions and functions](expressions.md).

!!! note "The example"
    This page starts from `examples/tutorial/expressions/` in the Jolt
    repository and leaves the workspace as `examples/tutorial/tasks/`. The
    library learns to greet in Swedish, chosen by a parameter, and to
    shout, with the help of a second library, `text`, which this page adds
    in a new directory.

## What the page adds

**A parameter.** `greet` gets a parameter `lang` that chooses the language
of the greeting, English or Swedish, when the library is built. `hello`
gets the same parameter and passes it on, so `jolt build hello:lang=sv`
builds a Swedish program.

**A second library.** `greet` gets a function `Shout`, which returns the
greeting in upper case. Upper-casing is done by a new library, `text`,
that `greet` requires. `hello` then depends on `text` through `greet`.

### The new library: text

Create the directory `text` at the workspace root with three files.

**`text/include/text/text.h`**

```cpp
#pragma once

#include <string>

namespace text {

// s with its ASCII letters in upper case.
std::string Upper(const std::string& s);

}  // namespace text
```

**`text/src/text.cpp`**

```cpp
#include "text/text.h"

namespace text {

std::string Upper(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

}  // namespace text
```

Its recipe has nothing new; it is `greet`'s recipe from Getting started
with another name:

**`text/jolt.build`**

```jolt
# Small helpers for strings.
task text {
  use rule.cxx.library
  cxx.sources  = glob("src/*.cpp")
  cxx.headers  = glob("include/**/*.h")
  cxx.warnings = "all"
  export headers { incpaths = ["include"] }
}
```

You don't register the new directory anywhere. Jolt finds
`text/jolt.build` the next time it runs.

### greet: a parameter and a dependency

The header declares `Shout`:

**`greet/include/greet/greet.h`**

```cpp
#pragma once

#include <string>

namespace greet {

// A greeting for name, in the language the library was built for.
std::string Hello(const std::string& name);

// The greeting for name in upper case.
std::string Shout(const std::string& name);

// The version of the library, such as "1.2.0".
std::string Version();

}  // namespace greet
```

`Hello` takes its first word from a macro, `GREET_WORD`, instead of the
literal `"Hello"`:

**`greet/src/greet.cpp`**

```cpp
#include "greet/greet.h"

namespace greet {

std::string Hello(const std::string& name) { return std::string(GREET_WORD) + ", " + name + "!"; }

std::string Version() { return GREET_VERSION; }

}  // namespace greet
```

`Shout` goes into a source file of its own, which uses `text`:

**`greet/src/shout.cpp`**

```cpp
#include "greet/greet.h"
#include "text/text.h"

namespace greet {

std::string Shout(const std::string& name) { return text::Upper(Hello(name)); }

}  // namespace greet
```

The test checks it. One line is new, the one with `Shout`:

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
    failures += Check(greet::Shout("world"), "HELLO, WORLD!");
    std::cout << (failures == 0 ? "greet: all tests passed" : "greet: tests failed") << "\n";
    return failures == 0 ? 0 : 1;
}
```

And the recipe. The task `greet` gets a `param` line with a comment, a
`requires` line, a second local and a second define; `greet.test` is
unchanged:

**`greet/jolt.build`**

```jolt
# A static C++ library that makes greetings.
#
# Its headers export makes include/ visible to the tasks that require it.
task greet {
  # The language of the greetings.
  param lang: string in ["en", "sv"] = "en"
  use rule.cxx.library
  requires = [text]
  let version = "1.2.0"
  let words = { en = "Hello", sv = "Hej" }
  cxx.sources  = [for f in glob("src/*.cpp") if !ends_with(f.name, "_test.cpp"): f]
  cxx.headers  = glob("include/**/*.h")
  cxx.warnings = "all"
  cxx.defines  = ["GREET_VERSION=\"${version}\"", "GREET_WORD=\"${words[lang]}\""]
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

### hello: passing the parameter on

The program gets a `--shout` option:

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
    if (name == "--shout") {
        std::cout << greet::Shout(argc > 2 ? argv[2] : "world") << "\n";
        return 0;
    }
    std::cout << greet::Hello(name) << "\n";
    return 0;
}
```

Its task gets the same `param` line as `greet`, and its `requires` entry
changes from `greet` to `greet { lang = lang }`:

**`hello/jolt.build`**

```jolt
# An executable that links the greet library.
task hello {
  # The language hello greets in.
  param lang: string in ["en", "sv"] = "en"
  use rule.cxx.executable
  requires       = [greet { lang = lang }]
  cxx.sources    = ["main.cpp"]
  cxx.warnings   = "all"
  cxx.optimize   = "speed"
  cxx.debug_info = false
  resources cxx.link {
    memory  = 512 MiB
    timeout = 2 min
  }
}

# What a bare "jolt build" builds: the program and the tests.
task default {
  requires = [hello, greet.test]
}
```

### Build it, in two languages

```console
$ jolt build
succeeded index . (0.0 s)
succeeded greet@linux-amd64-gcc cxx.compile src/shout.cpp.o (0.4 s)
succeeded text@linux-amd64-gcc cxx.compile src/text.cpp.o (0.4 s)
succeeded greet@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.4 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.5 s)
succeeded greet.test@linux-amd64-gcc cxx.compile src/greet_test.cpp.o (0.5 s)
succeeded greet@linux-amd64-gcc cxx.archive libgreet.a (0.0 s)
succeeded text@linux-amd64-gcc cxx.archive libtext.a (0.0 s)
succeeded greet.test@linux-amd64-gcc cxx.link greet.test (0.1 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.7 s
$ jolt build hello:lang=sv
succeeded index . (0.0 s)
succeeded greet:lang=sv@linux-amd64-gcc cxx.compile src/shout.cpp.o (0.4 s)
succeeded greet:lang=sv@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.4 s)
succeeded hello:lang=sv@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded greet:lang=sv@linux-amd64-gcc cxx.archive libgreet.a (0.0 s)
succeeded hello:lang=sv@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.7 s
$ .jolt/out/linux-amd64-gcc/hello+lang=sv/bin/hello Jolt
Hej, Jolt!
$ .jolt/out/linux-amd64-gcc/hello+lang=sv/bin/hello --shout Jolt
HEJ, JOLT!
```

The first build compiles the new library and everything that changed. The
second builds the Swedish program. Look at what it ran: `greet` was built
again, now for `lang=sv`, and so was `hello`. `text` wasn't: it has no
parameter and doesn't depend on the language, so the library from the
first build serves both programs. [Task instances](#task-instances) below
explains how Jolt tells.

## Tasks

A **task** is a named unit of work, defined in a `jolt.build` with
`task <name> { ... }`. Most tasks use one or more
[rules](data-flow.md), which turn the task's values into the jobs that do
the work. A task that uses no rule, as `default` does, builds the tasks it
requires, and building it delivers their artifacts; that makes it a name
for a group of tasks.

### Task names

A task name is one or more parts joined by `.`, such as `jolt.lib` or
`gopp.protoc_gen_gopp`. Each part starts with an ASCII letter or `_` and
holds only ASCII letters, digits and `_`: `net-utils` and `gfx.2d` are
errors that name the task, the part that breaks the rule and where it is
defined. Preset, rule, class and component names follow the same rule, and
so does each task name a class generates from `${name}`. Configuration
names may also hold `-`, as in `linux-amd64-gcc`.
A dotted name is still one name: you always refer to the task by its full
name, and the parts don't group tasks or change how names are looked up.

Task names are unique across the workspace. Two definitions of one name are
an error naming both files and lines.

`greet.test` is such a dotted name. Nothing ties it to `greet` except
what its recipe says.

The task named `default` is what `jolt build` (and a bare `jolt`) builds
when no task is named. It is an ordinary task in every other way.

## Parameters

```jolt
# The language of the greetings.
param lang: string in ["en", "sv"] = "en"
```

A task declares a **parameter** with `param`. The line has up to four
parts:

| Part | Here | Meaning |
| --- | --- | --- |
| `param <name>` | `param lang` | The parameter's name. |
| `: <type>` | `: string` | Its [type](types.md). |
| `in [...]` | `in ["en", "sv"]` | Optional: the values it allows. An `int` parameter may give a [range](#a-range-for-an-int-parameter) instead, as `in 1..64`. |
| `= <default>` | `= "en"` | Optional: the value it has when nobody gives one. |

The comment above the line is the parameter's documentation, as for a
task. `jolt inspect` shows both, with the value the parameter has:

```console
$ jolt inspect hello:lang=sv
hello  (hello/jolt.build line 2)
  An executable that links the greet library.

Parameters
  lang: string in [en, sv] = en    sv
      The language hello greets in.

Instance
  hello:lang=sv@linux-amd64-gcc
...
Dependencies
  greet:lang=sv@linux-amd64-gcc
...
```

The task's body reads a parameter by its name, like a local: in an
expression, in interpolation, and as the subject of a
[switch](switch.md). `greet` reads `lang` here:

```jolt
let words = { en = "Hello", sv = "Hej" }
cxx.defines = ["GREET_VERSION=\"${version}\"", "GREET_WORD=\"${words[lang]}\""]
```

`words` is a [map](types.md#the-types) from a language to its word.
`words[lang]` **indexes** the map: it is the value stored under the key
that `lang` holds, so `"Hej"` when `lang` is `"sv"`. The define is then
`GREET_WORD="Hej"`. (Indexing is described in full under
[Indexing](expressions.md#indexing).)

A parameter differs from a local in who sets it. A local is set once, by
its `let`. A parameter is the task's input: it is set from outside, on the
command line or by a task that requires this one, and never assigned in
the task's own body.

Two rules protect you from mistakes:

- A parameter without a default must be given a value; building the task
  without one is an error naming the task and the parameter.
- A value outside the allowed values is an error naming the parameter,
  the value and the allowed values:

  ```console
  $ jolt build hello:lang=de
  succeeded index . (0.0 s)
  hello/jolt.build:4:3: the parameter "lang" can't be "de"; its allowed values are "en", "sv"
  build failed: 14 succeeded, 1 failed, 0 cancelled
  ```

### A range for an int parameter

A list works when a parameter has a few values to choose from. An `int`
parameter often has too many to list: a number of repetitions can be any
number from 1 and up, and a compression level any number from 0 to 9.
Such a parameter declares a **range** in the place of the list, as its
lowest and its highest allowed value with `..` between them:

```jolt
task pack {
  # How many times the tests are repeated.
  param repeat: int in 1.. = 1
  # The compression level: 0 is fastest, 9 is smallest.
  param level: int in 0..9 = 6
  # The memory to use, in MiB.
  param memory: int in ..4096 = 512
}
```

A range has one of three forms:

| Written | Allows |
| --- | --- |
| `in 0..9` | every `int` from 0 to 9. Both ends are included: 0 and 9 are allowed. |
| `in 1..` | 1 and every larger `int`: there is no upper limit. |
| `in ..4096` | every `int` up to 4096, 4096 included. |

A value outside the range is an error like a value outside a list. It
names the parameter, the value and the limit:

```text
pack/jolt.build:5:3: the parameter "level" of "pack" can't be 12; it is from 0 to 9
```

The other forms say `it is at least 1` and `it is at most 4096`. As for a
list, the error is shown where the value was given: at the value in a
`requires` entry of another task, at the default if the default itself
is outside the range, and for a `-d` option with the option as you typed
it.

Some rules to know:

- Only an `int` parameter (or `int?`) takes a range. A `string` parameter
  lists its values, and a range after any other type is an error.
- The bounds are written as numbers, not as names or expressions:
  `in 1..max` is a syntax error.
- A parameter has a list or a range, not both. Values with gaps between
  them stay a list: `param width: int in [8, 16, 32, 64]`.
- A range is part of a parameter's declaration only. An expression can't
  test a value against one: `level in 0..9` in an expression is a syntax
  error.
- For an optional parameter, `param retries: int? in 1.. = none`, the
  value `none` is always allowed: the range limits only the numbers.

`jolt inspect` shows a range where it shows a list of allowed values, as
`level: int in 0..9 = 6`.

### Binding parameters on the command line

Giving a parameter a value is called **binding** it. A build request
binds parameters after one `:`, as `<param>=<value>`, with commas between
several, and may end with `@<config>` to choose the configuration:

```sh
jolt build hello                          # lang has its default, en
jolt build hello:lang=sv
jolt build hello:lang=sv@linux-amd64-gcc  # in a named configuration
jolt build hello hello:lang=sv            # both programs, in one build
```

Binding a parameter the task doesn't declare is an error that lists the
ones it does:

```console
$ jolt build hello:language=sv
...
hello/jolt.build:2:1: the task "hello" has no parameter "language" (from the command line); its parameters are: lang
build failed: 14 succeeded, 1 failed, 0 cancelled
```

Some details for values that aren't plain words:

- Quote values that your shell would expand:
  `jolt build tests:filter='Parse*'`.
- An unquoted value ends at the next `,`, `@` or `:`. A value that holds
  one of them is quoted inside the request, with single or double quotes
  that aren't part of the value, so that the shell passes them on:
  `jolt build "tests:filter='A*:B*'"`.
- With several parameters, the form is `task:a=1,b=2`. The form with one
  colon per parameter, `task:a=1:b=2`, is an error whose hint gives the
  form with commas.

(`tests` and `filter` are made-up names; the example has no such task.)

### Binding parameters in requires

A task that requires another can bind its parameters too, in braces after
its name. `hello` does:

```jolt
requires = [greet { lang = lang }]
```

Read `lang = lang` as "`greet`'s parameter `lang` gets the value of my
own `lang`". The left side names the required task's parameter; the right
side is an expression in the requiring task. `greet { lang = "sv" }`
would require the Swedish library whatever `hello`'s parameter says.

A value outside the allowed values is an error here as well, reported at
that value, in the recipe that requires the task.

`greet.test` requires plain `greet`, so it tests the library with its
default, English.

### Task instances

A **task instance** is a task with every parameter bound, in one
configuration. It is the thing Jolt actually builds and caches. The task
`greet` is a definition; `greet` with `lang=en` in `linux-amd64-gcc` is
one instance, and `greet` with `lang=sv` another.

The build's output names instances in the command-line form, leaving out
parameters that have their default. Look again at the second build above:
`greet:lang=sv@linux-amd64-gcc` and `hello:lang=sv@linux-amd64-gcc` are
the Swedish instances.

Two requests for the same task with the same parameter values, in
configurations that agree on every attribute the task reads, are one task
instance, built once, however many paths lead to it. In
`jolt build hello hello:lang=sv` both programs need `text`, and `text` has
no parameter, so there is one instance of it and its jobs run once.

An instance's named artifacts land in
`.jolt/out/<config>/<task>/<artifact>/`. The task part gets
`+<param>=<value>` for each parameter bound to a value other than its
default, which is where `hello+lang=sv` in the commands above came from.

## Dependencies: requires

`requires` lists the tasks a task depends on. What a dependency gives the
task is decided by the task's rules: `rule.cxx.library` and
`rule.cxx.executable` compile against the dependencies' headers and link
their libraries. [Named artifacts and dependencies](artifacts.md) shows
the mechanism.

The example now has a chain: `hello` requires `greet`, and `greet`
requires `text`. `hello` doesn't mention `text`, and doesn't have to: its
link gets `libtext.a` through `greet`, because a library's own
dependencies are passed on to whoever requires the library.

A dependency never makes a job wait for more than its rules actually
read. `shout.cpp` includes `text/text.h`, so its compile waits for
`text`'s header, which is a file of the workspace and ready at once. It
doesn't wait for `libtext.a`.

A `requires` entry can do more than name a task:

| Entry | Meaning |
| --- | --- |
| `text` | The task `text`, with its defaults, in this task's configuration. |
| `greet { lang = "sv" }` | `greet` with parameters bound. |
| `firmware@cortex-m4-gcc` | `firmware`, built in another configuration. |
| `firmware@cortex-m4-gcc { debug = true }` | In another configuration, with parameters bound after it. |
| `codegen@exec` | Built for the execution platform of the jobs that use it, such as a generator that runs during a cross build. |
| `private zlib` | Visible to this task, but not passed on to the tasks that require this one. |
| `syslib.openssl` | A library installed on the machine. See [System libraries](../guide/system-libraries.md). |

The example uses the first two. The others belong to larger builds, and
the sections below describe them; `private` returns in
[Named artifacts and dependencies](artifacts.md).

Requiring a task that doesn't exist is an error naming the task and the
location of the entry.

## More about tasks

The rest of this page is reference material for when you need it. Its
recipes illustrate one point each. They aren't part of the tutorial
workspace, and you don't need to type them in; several are about building
for more than one platform, which the example doesn't do, and use
features that later pages introduce.

### Dependencies in other configurations

```jolt
task net {
  use rule.cxx.library
  requires    = [util { debug = true }, private zlib, syslib.openssl]
  cxx.sources = glob("src/*.cpp")
}

# The board image: firmware for the microcontroller, and the companion
# program for the configuration the image is built in.
task image {
  requires = [firmware@cortex-m4-gcc, companion]
}
```

A dependency is built in the configuration of the task that requires it
unless its entry switches it. `jolt build image@linux-amd64-gcc` builds
`companion@linux-amd64-gcc` and `firmware@cortex-m4-gcc`. `exec` is
reserved for the execution platform and can't name a configuration.

A task can pin its configuration with `use config.<name>` in its body. Its
instances are then always built in that configuration: `jolt build test`
builds it there without `@`, and so does a task of another configuration
that requires it.

```jolt
task test {
  use config.py-env
  use rule.googletest.run
  requires = [app.tests]
}
```

Requesting it with `@` and another configuration, or a `requires` entry
that names another configuration for it, is an error naming the task and
both configurations. A task has at most one `use config` line, and a
component, class or preset can't have one.

### Which configuration a task instance is built in

Jolt decides it by the first of these that applies:

1. the task's own `use config.<name>`;
2. the `@<config>` of the request, `requires` entry or
   [tool](../rules/tools-and-hosts.md#tools) that names the task; `@exec`
   is the execution platform of the configuration of the task whose entry
   or tool it is;
3. for a dependency or a tool, the configuration of the task that requires
   it or whose rule uses it;
4. for a request without `@`, `default_config` in `jolt.workspace`, or the
   builtin configuration `host` without one.

So a configuration passes down through every level of `requires`. With
`jolt build image@linux-amd64-gcc`, where `image` requires
`firmware@cortex-m4-gcc` and `firmware` requires `hal`, `hal` is built in
`cortex-m4-gcc`: it follows `firmware`, not the request.

`@exec` names the configuration `<name>.exec`, the execution platform of
the configuration `<name>`. When the configuration runs its jobs on its own
OS and architecture (it has no `exec` block of another platform) and
neither its config block nor its `exec` block applies
[presets](../guide/configurations.md#build-variants-presets-for-a-configuration),
`<name>.exec` is `<name>` itself: in `linux-amd64-gcc`, `codegen@exec`
and `codegen` are one task instance, built once.

When the execution platform is another OS or architecture, as for
`cortex-m4-gcc` with its `exec` block for `linux`/`amd64`,
`cortex-m4-gcc.exec` is a build for that machine: it has the `exec`
block's `os` and `arch` and its presets, the same `toolchain`, as the
builtin toolchain of each kind (a named toolchain's version, drivers and
task don't carry over), and none of the configuration's other attributes.
`sysroot`, `root` and attributes of your own, such as `board`, describe the
target, so a tool built `@exec` that reads `config.board` fails with an
error naming `board` and `cortex-m4-gcc.exec`.

`@exec` belongs in a `requires` entry or a tool, where there is a
requiring task whose execution platform it names. A request can't name an
execution platform: `jolt build codegen@exec` and
`jolt build codegen@cortex-m4-gcc.exec` are errors that say so.

`host` names the builtin configuration wherever a configuration is named,
as in `default_config = host`, `lib@host` or `use config.host`, and a
`config host` block is an error.

### Tasks that require each other

Tasks may require each other, directly or through other tasks. A `requires`
entry only says whose artifacts a task's jobs may read; no task waits for
another. What a build orders is its jobs: each waits for the artifacts it
reads and for nothing else.

```
task a {
  requires    = [b]
  cxx.sources = ["a.cpp"]
  cxx.headers = ["include/a.h"]
  export headers { incpaths = ["include"] }
  use rule.cxx.library
}

task b {
  requires    = [a]
  cxx.sources = ["b.cpp"]
  cxx.headers = ["include/b.h"]
  export headers { incpaths = ["include"] }
  use rule.cxx.library
}
```

The compiles of `a` read the headers of `b`, and those of `b` the headers
of `a`; neither waits for the other's objects or archive, and `jolt build a`
builds nothing of `b`. A task that requires `a` links both archives, each
once. This holds for every rule, not only the C and C++ ones: what decides
is which artifacts the rules' jobs read.

- A task never sees its own artifacts through such a cycle: `deps` holds
  those of the other tasks, each once, where its `requires` entries, in
  order, first reach it, and its own are `exports`. However many tasks
  require each other, and however densely, each is collected once.
- A cycle of jobs is an error: two shared libraries that require each
  other, since the link of each reads the other's library. The error names
  the jobs and the artifacts between them:
  `a dependency cycle: the job "a@... cxx.link liba.so" -> the artifact
  "shared" of "b@..." -> the job "b@... cxx.link libb.so" -> ...`.
- Artifacts whose export blocks read each other, as
  `export headers { defines += b.headers.defines }` in `a` with the same of
  `a` in `b`, are an error naming the artifacts and where they are read.
- A task that names itself in its own `requires` is an error.
- A tool, a toolchain task and a root task are built before the tasks that
  use them: one that requires such a task back is still a dependency cycle.

## Jobs that run on your machine: local

`local = true` keeps a task's jobs on your machine in a
[remote build](../remote-builds.md), for jobs that need what only it has,
such as a push with your registry credentials:

```jolt
task app.push {
  local    = true
  requires = [app.image]
  use rule.docker.push
}
```

`jolt build --remote app.push` runs every job of `app.push` on your machine
and never sends one to the scheduler; the jobs of `app.image` run on the
cluster as usual. A local job uses your machine's own toolchain, found and
identified as in a local build, not the one the scheduler chose for the
cluster; without it, the job fails as in a local build. A cluster job that
reads a local job's artifact is sent only once that artifact has been
uploaded to the shared cache, and fails, naming the local job, the artifact
and why, if the upload fails, for example with a developer's read-only
token. Without `--remote`, `local` changes nothing. It is `false`
by default and set as `requires` is: in a task body, also in a `switch`
case, by a class's task block or a component's `task <name> { ... }` block
for the tasks they generate, and inherited by a derived task from its base
task, which can set it back with `local = false`. It is not part of any
fingerprint: the jobs hit the same cache entries whether the task is local
or not. A value that isn't a bool, such as `local = "yes"`, is an error
naming `local`, the value and its location.

## Environment variables

A recipe can't read the environment. A task's `env` list names the
variables of the client's environment (the environment of the `jolt`
process you start) that are passed into its jobs; the tutorial adds one
in [No hidden inputs](hermetic.md).

Next: [How values reach rules](data-flow.md).
