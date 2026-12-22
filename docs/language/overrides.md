# Overriding included tasks

Real projects use code they don't own. When that code is itself built with
Jolt, a third-party library with a `jolt.workspace` and recipes of its
own, you don't rewrite its recipes: your workspace **includes** its
workspace and requires its tasks. And when one of those tasks isn't quite
what you need, `override task <task> { ... }` changes it from your side,
without copying or editing the third party's files. This page builds on
[Task inheritance](inheritance.md).

Inheritance and overriding answer different questions. Inheritance makes a
**new** task and leaves the base alone; whoever requires the base still
gets the base. An override changes the task **itself**, for every task
that requires it.

!!! note "The example"
    This page starts from `examples/tutorial/inheritance/` in the Jolt
    repository and leaves the workspace as `examples/tutorial/overrides/`.
    It adds a third-party library, `banner`, as a workspace of its own in
    `third_party/banner/`, includes it, uses it in `hello` for a new
    `--banner` option, and then overrides one of its settings from the
    root `jolt.build`.

## A third-party workspace

Pretend that someone else wrote a small library that draws a frame around
a line of text, and that you received it as a directory, or added it as a
git submodule. Create `third_party/banner/` with four files. It is a
complete Jolt workspace by itself: it has a `jolt.workspace` at its root,
and `jolt build banner` works inside it.

**`third_party/banner/jolt.workspace`**

```jolt
workspace {
}
```

**`third_party/banner/jolt.build`**

```jolt
# Frames a line of text, for terminals.
task banner {
  use rule.cxx.library
  cxx.sources = ["src/banner.cpp"]
  cxx.headers = ["include/banner/banner.h"]
  cxx.defines = ["BANNER_CHAR='*'"]
  export headers { incpaths = ["include"] }
}
```

**`third_party/banner/include/banner/banner.h`**

```cpp
#pragma once

#include <string>

namespace banner {

// line with a frame around it, as three lines of text.
std::string Frame(const std::string& line);

}  // namespace banner
```

**`third_party/banner/src/banner.cpp`**

```cpp
#include "banner/banner.h"

namespace banner {

std::string Frame(const std::string& line) {
    const std::string edge(line.size() + 4, BANNER_CHAR);
    return edge + "\n" + BANNER_CHAR + " " + line + " " + BANNER_CHAR + "\n" + edge;
}

}  // namespace banner
```

The library draws its frame with the character `BANNER_CHAR`, which its
recipe sets to `*`.

## Including it

On the way down from the workspace root, Jolt skips a directory that has
a `jolt.workspace` of its own: it is another workspace. To make its
recipes part of your build, list it in `include` in your `workspace`
block:

**`jolt.workspace`** (part)

```jolt
workspace {
  default_config = linux-amd64-gcc
  include        = ["third_party/banner"]
}
```

`third_party/banner` is now an **included workspace**. Its tasks are
named, required and requested by their own names, as if they were yours,
and they are built in your configurations.
[Including another workspace](../reference/workspace.md#including-another-workspace)
has the full rules.

Use the library. `hello` requires it:

**`hello/jolt.build`** (part)

```jolt
  requires    = [greet { lang = lang }, banner]
```

The program gets an include and an option:

**`hello/main.cpp`** (part)

```cpp
#include "banner/banner.h"
#include "greet/greet.h"
```

**`hello/main.cpp`** (part)

```cpp
    if (name == "--banner") {
        std::cout << banner::Frame(greet::Hello(argc > 2 ? argv[2] : "world")) << "\n";
        return 0;
    }
```

And the readme mentions it:

**`hello/README.txt`**

```text
hello greets you.

  hello [name]          prints a greeting for name (default: world)
  hello --shout [name]  prints it in upper case
  hello --banner [name] prints it in a frame
  hello --version       prints the version of the greet library
```

Build and run:

```console
$ jolt build
succeeded index . (0.0 s)
succeeded banner@linux-amd64-gcc cxx.compile src/banner.cpp.o (0.4 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.5 s)
succeeded banner@linux-amd64-gcc cxx.archive libbanner.a (0.0 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.7 s
$ .jolt/out/linux-amd64-gcc/hello/bin/hello --banner Jolt
****************
* Hello, Jolt! *
****************
```

`banner` was built by its own recipe, in your configuration, and `hello`
links it like any library of yours.

## Overriding a task

Suppose your product frames with `=`, not `*`. The setting is one line in
`third_party/banner/jolt.build`, but that file isn't yours: an edit there
is lost, or becomes a merge conflict, the next time the library is
updated. Override the task from your own workspace instead. Add to the
root `jolt.build`:

**`jolt.build`** (part)

```jolt
# banner is a third-party library with recipes of its own. We frame with
# "=" where it frames with "*".
override task banner {
  cxx.defines = ["BANNER_CHAR='='"]
}
```

```console
$ jolt build
succeeded index . (0.0 s)
succeeded banner@linux-amd64-gcc cxx.compile src/banner.cpp.o (0.4 s)
succeeded banner@linux-amd64-gcc cxx.archive libbanner.a (0.0 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.7 s
$ .jolt/out/linux-amd64-gcc/hello/bin/hello --banner Jolt
================
= Hello, Jolt! =
================
```

`banner` was compiled again with the new define, and `hello` linked
again. No file below `third_party/` changed.

An override applies **as if its body were written at the end of the
task's own body**. So `cxx.defines = [...]` replaces the task's value;
`+=` would have appended to it. Everything the override doesn't mention,
the task's sources, headers and export, stays as the task says.

Every instance of the task is the amended task, whichever task requires
it, and also when it is requested on the command line. That includes tasks
of the included workspace itself: had the banner project a second task
that requires `banner`, it would get the `=` frame too.

### Where a value came from

`jolt inspect` names the override as the origin of a value it gave or last
added to:

```console
$ jolt inspect banner
...
    cxx.defines = [BANNER_CHAR='=']  from the override of the task "banner" at jolt.build line 11
...
```

In `--json` the origin's kind is `override`.

## What an override amends

The recipes in the rest of this page illustrate one point each. They
aren't part of the tutorial workspace, and you don't need to type them in.
Several are about a larger case: a collection of package recipes in
`third_party/joltpkgs` whose task `zlib.src` downloads the sources of zlib
with `rule.http.get` and whose task `zlib` builds them with `rule.cmake`.
There, overriding `zlib.src` with another `http.url` and `http.sha256`
makes every task that requires `zlib` build another version of it.

An override may hold these, each applying as if written at the end of the
task's own body:

- `name = value` replaces the task's value, and `name += [...]` appends to
  it: `override task zlib { cmake.options += ["ZLIB_COMPAT=ON"] }`.
- `requires = [...]` replaces the task's dependencies, and
  `requires += [...]` adds to them.
- `use preset.<name>` applies a preset where the line stands: after the
  task's own values and the override's lines above it.
- `use rule.<name> { ... }`, for a rule the task uses, applies after the
  task's own use block of that rule, as if its statements were written at
  that block's end:

  ```jolt
  override task zlib.src {
    use rule.http.get { strip = 2 }
  }
  ```

- `resources { ... }` and `resources <kind> { ... }` apply after the
  task's own resources blocks, field by field: `resources { cpus = 4 }`
  changes the CPUs and keeps the task's memory and timeout.
- `switch` applies the case that matches the configuration, as in a task's
  body; its cases hold what an override may hold:

  ```jolt
  override task zlib {
    switch config.os {
      case "linux" { cmake.options += ["ZLIB_LINUX=ON"] }
    }
  }
  ```

The task is named as `requires` names it.

An override reads names as a task body in its own file does: the presets of
its own workspace, other tasks' results and artifacts by their names, and
relative paths relative to its own directory. The task keeps the rules its
own workspace sees.

An override isn't a task: it can't be requested, required or listed, and it
adds no task name. A task that [inherits](inheritance.md) from an
overridden task inherits the amended task. An override of an abstract task
reaches every task derived from it; its statements are checked against
each derived task.

## Who may override what

- A workspace overrides tasks of the workspaces it includes, directly or
  through other included workspaces. A task of its own workspace can't be
  overridden: change the task itself.
- A workspace has at most one override of a task, in any of its
  `jolt.build` files.
- When several workspaces override one task, the override of the workspace
  that includes the task's workspace directly applies first, and the
  workspace root's last, so the root has the last word.

## What an override may hold

Values at the task-scope addresses of the params of the task's rules,
`requires`, `use preset` and `use final preset` lines, use blocks of the
rules the task uses, `resources` blocks, [`let` lines](expressions.md#locals),
and `switch` blocks whose cases hold these. An override doesn't see the
locals of the task it amends. Each of
these is an error naming the statement and its location:

- a `use rule.<name>` line without a block: it would change nothing;
- a `use rule.<name>` block of a rule the task doesn't use: an override
  can't add a rule to a task;
- a use block for a rule the task uses more than once in the
  configuration, naming the task's use lines (a use line in a `switch` case
  that doesn't apply doesn't count);
- an assignment at an address no rule of the task declares, as in a task's
  own body;
- a `param`, an `export` or `file` block, `env`, `local`, or `inherit`
  outside a use block.

A task that doesn't exist, a task of the override's own workspace, a task
of a workspace the override's workspace doesn't include, and two overrides
of one task in one workspace are errors too, naming the task and the
override's file and line. `override` must be followed by `task`:
`override zlib.src { ... }` is an error saying that `override task` is what
there is.

## Fingerprints

An override's values reach fingerprints only through the rules that read
them, like a task's own values. The jobs of the overridden task get new
fingerprints where an override changes a value their rules read, and so do
the jobs that depend on their artifacts. An included task that no override
changes keeps the fingerprints it has when its workspace is built on its
own.

Next: [Classes and components](classes.md).
