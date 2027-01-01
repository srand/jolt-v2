# Third-party packages (joltpkgs)

Your program needs a library that somebody else wrote: fmt to format text,
zlib to compress, OpenSSL to encrypt. Jolt has rules that build such
projects, but no recipes for any particular one. Those are in
[joltpkgs](https://github.com/srand/joltpkgs), a repository of recipes,
separate from Jolt, that download the sources of third-party packages and
build them. You include it in your workspace, and require its packages as
you require tasks of your own.

This page builds a small program with one of those packages, and then
explains the choices you have. It assumes that you have read
[Getting started](getting-started.md), which explains what a workspace, a
recipe, a task and a rule are.

## When to use a package

There are two ways to get a library that isn't yours:

- **A package from joltpkgs** is built from source, as part of your build.
  Everyone who builds your workspace gets the same version, whatever is
  installed on their machine, and nobody has to install the library. The
  first build takes longer, as it compiles the package.
- **A system library** is one that is already installed on the machine, for
  example by `apt`. Nothing is compiled, but every machine that builds has
  to have it, and the version is whichever that machine has. See
  [System libraries](guide/system-libraries.md).

Use a package when you want to choose the version, or don't want your
build to depend on what is installed. Use a system library when the program
has to use the system's own copy, such as one that the distribution keeps
updated.

## What you need

joltpkgs supports Linux on amd64 with gcc. Some packages may build with
other compilers or on other systems, but nothing is promised there.

For the example on this page you need:

- Jolt [2027.1.0](https://github.com/srand/jolt-v2/releases) or later;
- gcc with g++, which the
  [getting started page](getting-started.md#before-you-start) needs too;
- `cmake` and `ninja` on your `PATH`, as the package of the example is
  built with CMake;
- access to the network, for the first build.

## A program that uses a package

Create an empty directory with the three files below. They can be copied as
they are.

`jolt.workspace` marks the root of the workspace:

```jolt
# jolt.workspace
workspace {
  default_config = linux-amd64-gcc
  include        = [{ url = "https://github.com/srand/joltpkgs/archive/690b1cd59c1064197c7e685ea29c819e4496737e.tar.gz", sha256 = "c185c7c548d3d63d5876112bb6c21c00366762635952a0c9700b7af62602e7d4" }]
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
```

The line `include` is all it takes to use joltpkgs. It names an archive of
the repository, as it was at one commit, and the archive's **SHA-256**, a
hash of its content. Jolt downloads the archive and checks the hash, so the
recipes can't change unless you change this line. The `config` block is
yours, as in any workspace: joltpkgs doesn't bring one.

`jolt.build` has the program's task:

```jolt
# jolt.build
task app {
  use rule.cxx.executable
  requires    = [fmt]
  cxx.sources = ["main.cpp"]
}
```

`fmt` is a task of joltpkgs, which builds the library
[{fmt}](https://fmt.dev). Requiring it is no different from requiring a
library of your own: the compile of `main.cpp` finds the library's headers,
and the link gets the library. You write no compiler or linker flags.

`main.cpp` uses the library:

```cpp
// main.cpp
#include <fmt/format.h>

int main() {
  fmt::print("{} + {} = {}\n", 1, 2, 1 + 2);
}
```

Build the program, and run it:

```console
$ jolt build app
...
succeeded fmt.src@linux-amd64-gcc http 12.2.1.tar.gz (0.6 s)
succeeded fmt@linux-amd64-gcc cmake.configure build/ (0.2 s)
...
succeeded fmt@linux-amd64-gcc cmake.install install/ (0.0 s)
...
succeeded app@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded app@linux-amd64-gcc cxx.link app (0.0 s)
build succeeded in 25 s
$ .jolt/out/linux-amd64-gcc/app/bin/app
1 + 2 = 3
```

The lines that `...` stands for are more jobs, and what CMake prints. The
ones shown tell what happened: the task `fmt.src` downloaded the sources of
{fmt} 12.2.1, the task `fmt` built and installed them with CMake, and then
your program was compiled and linked. The installation is a directory in
Jolt's cache. Nothing is installed on your machine.

Only the packages that your task needs are built, and each only once. Run
`jolt build app` again and nothing is compiled. The package is also taken
from the cache in your other workspaces, and from the
[shared cache](shared-cache.md) if your team has one, as long as everything
that influences it is the same, such as its recipe and the compiler.
[Caching and fingerprints](caching.md) explains how Jolt knows.

The packages are built in your configuration and with your toolchain, as
your own tasks are. If you
[build for another configuration](guide/configurations.md), its packages
are built for that one too.

## Finding a package

`jolt list` prints the tasks of your workspace, and with them those of
joltpkgs. The list in
[joltpkgs' README](https://github.com/srand/joltpkgs#ported) also says which
build system each package uses, and the README names the
[packages known to fail](https://github.com/srand/joltpkgs#known-to-fail) in
some situations.

Names are in lower case, with `_` where a project's name has a `-`: c-ares
is `c_ares`. Some packages have several tasks, such as `google.test` and
`google.test.main`, which has a `main` function too. Tasks whose names end in
`.src` download the sources for the package's own use. Don't require them:
they may be renamed or removed in any revision.

## Including joltpkgs

### As an archive

The example includes joltpkgs as an archive. Start with this form: your
repository holds no copy of joltpkgs, only the line that names it. Jolt
downloads the archive once and keeps it in its cache.
[Remote includes](reference/workspace.md#remote-includes) has the full
rules.

### Moving to another revision

A revision of joltpkgs has one version of each package, and these versions
are tested together. There is no setting for a package's version: to get
newer packages, move to a newer revision.

1. Choose a commit. The
   [list of commits](https://github.com/srand/joltpkgs/commits/master) says
   what each one changed, and this command prints the newest:

    ```sh
    git ls-remote https://github.com/srand/joltpkgs master
    ```

2. Print the SHA-256 of that commit's archive, with the commit in place of
   `<commit>`:

    ```sh
    curl -sL https://github.com/srand/joltpkgs/archive/<commit>.tar.gz | sha256sum
    ```

3. Put the new commit in `url`, and the new hash in `sha256`.

The next build downloads the new archive, and builds again only the packages
that you use and that changed. If you change the commit and forget the hash,
or the other way around, the build stops before it starts, with an error
that says which SHA-256 the archive has and which one was expected.

### As a directory

You can also keep joltpkgs in a directory of your workspace, as a copy or as
a Git submodule, and name the directory instead:

```jolt
workspace {
  default_config = linux-amd64-gcc
  include        = ["third_party/joltpkgs"]
}
```

Choose this form when you want to read or change the recipes in place, or
when you want to use the Nix shell that joltpkgs has (see
[With Nix](#with-nix)). The packages' own sources are still downloaded from
their projects, the first time each is built.
[Including another workspace](reference/workspace.md#including-another-workspace)
has the full rules.

## The programs a package's build runs

A package is built with its project's own build system, and that runs
programs such as `cmake`, `ninja`, `make` or `perl`. joltpkgs doesn't build
these. They are [host programs](rules/tools-and-hosts.md): programs that are
installed on the machine, which Jolt looks for on `PATH`. If one is missing,
the build fails and names it, together with the machine:

```text
the host program "cmake" isn't on the PATH of buildhost
```

Install the program, for example with your distribution's package manager,
and build again. joltpkgs' README lists
[what your machine needs](https://github.com/srand/joltpkgs#what-your-machine-needs):
the programs for each build system, and those that only some packages need. A
package also needs what the packages it requires need.

If you build on a [cluster](remote-builds.md), the jobs run on its workers,
so it is the workers that need the programs.

### With Nix

If you use [Nix](https://nixos.org), you don't have to install the programs
one by one. joltpkgs has a file `shell.nix` that describes an environment
with all of them, and gcc. An included workspace's own Nix shell isn't
used, so name one of yours that imports it. This needs joltpkgs
[as a directory](#as-a-directory):

```jolt
# jolt.workspace
workspace {
  default_config = linux-amd64-gcc
  include        = ["third_party/joltpkgs"]
  nix { shell = "shell.nix" }
}
```

```nix
# shell.nix
import ./third_party/joltpkgs/shell.nix
```

`jolt build` then finds gcc and every host program in that environment,
whether you run it inside `nix-shell` or not. The first build also prepares
the environment, which can take a while.

## Static and shared libraries

A library can be **static**, copied into each program that links it, or
**shared**, a file of its own that the program loads when it starts.
Packages are static unless you ask for the shared form, with the parameter
`shared`:

```jolt
task app {
  use rule.cxx.executable
  requires    = [fmt { shared = true }]
  cxx.sources = ["main.cpp"]
}
```

Jolt puts the shared library beside the program, in
`.jolt/out/linux-amd64-gcc/app/lib/libfmt.so`, where the program finds it.
The choice also reaches the packages that the package itself requires.

A few packages differ: `onetbb` is shared by default, and some come in one
form only and have no parameter `shared`. The comment above such a package's
task in joltpkgs says which form it has.

!!! warning "Use one form of a package in a program"
    Require either the static or the shared form of a package everywhere in
    a program, also in the libraries that the program requires. If both
    reach the same program, there is **no error**: the program can end up
    with two copies of the library, each with its own state, and fail in ways
    that are hard to explain.

## When a task of yours has the name of a package

Your tasks and those of joltpkgs share one set of names. Suppose that you
already have a task `fmt`. What happens depends on how you include joltpkgs:

- **As a directory**, the build fails, and names both tasks:

    ```text
    third_party/joltpkgs/pkgs/fmt/jolt.build:9:1: the task "fmt" is defined twice: at jolt.build line 7 and third_party/joltpkgs/pkgs/fmt/jolt.build line 9
    ```

- **As an archive**, your task takes the package's place, also for the
  packages that require it. Jolt prints a note, and goes on:

    ```text
    note: the task "fmt" at jolt.build line 7 replaces the task "fmt" of a remote include at pkgs/fmt/jolt.build line 9 of https://github.com/srand/joltpkgs/archive/690b1cd59c1064197c7e685ea29c819e4496737e.tar.gz
    ```

    If you didn't mean to replace the package, the next thing you see may
    be a compile error about a missing header, so look for this note.

To have both, give joltpkgs a **namespace**, a prefix for the names of all
its tasks:

```jolt
workspace {
  default_config = linux-amd64-gcc
  include        = [{ url = "https://github.com/srand/joltpkgs/archive/690b1cd59c1064197c7e685ea29c819e4496737e.tar.gz", sha256 = "c185c7c548d3d63d5876112bb6c21c00366762635952a0c9700b7af62602e7d4", namespace = "pkgs" }]
}
```

Now `pkgs.fmt` is the package, and `fmt` is your task:

```jolt
task app {
  use rule.cxx.executable
  requires    = [pkgs.fmt]
  cxx.sources = ["main.cpp"]
}
```

Every package gets the prefix, so change your other `requires` too. The
packages still find each other. For a directory, write
`{ dir = "third_party/joltpkgs", namespace = "pkgs" }`.
[Namespaces and the tasks you see](reference/workspace.md#namespaces-and-the-tasks-you-see)
has the full rules.

## Changing a package

Jolt lets a workspace change an included task without editing its recipe, for
example to build another version of a package or to set another option: see
[Overriding included tasks](language/overrides.md). joltpkgs doesn't promise
that the result works. Its packages are tested with the versions and options
that their recipes have, and its patches are made for those versions. Check
your overrides again when you move to another revision.
