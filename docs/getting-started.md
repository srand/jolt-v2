# Getting started

This page builds a small C++ library and a program that uses it, and then
tours the `jolt` commands you will use every day. It assumes that you have
built C or C++ before, with make, CMake or by hand, and nothing about Jolt.

It is also the first page of the **tutorial**. The tutorial has one example
workspace, which this page creates and each page of the
[language tutorial](language/files-and-syntax.md) extends by a few lines to
introduce the features it is about. You can type along: every file is
shown, and every command is shown with what it prints.

!!! note "The example in the Jolt repository"
    The workspace as this page leaves it is in `examples/tutorial/getting-started/`
    in the Jolt repository. Every tutorial page has such a directory, named
    after the page, so you can start at any page from the directory of the
    page before it.

## Install Jolt

Jolt is one program, `jolt`, with no libraries or services beside it. An
install script downloads the newest release, checks it and puts the program
in a directory of your own. Run the command for your system in a terminal.

**Linux** (x86-64) and **macOS** (Apple silicon, macOS 15 or later):

```sh
curl -fsSL https://srand.github.io/jolt-v2/install.sh | sh
```

**Windows** (x86-64), in PowerShell:

```powershell
irm https://srand.github.io/jolt-v2/install.ps1 | iex
```

Then open a new terminal and check that it finds `jolt`:

```sh
jolt --help
```

If the terminal says that there is no such command, the directory that the
script installed into isn't on your `PATH`, the list of directories in which
a shell looks for programs:

| System | Directory | On your `PATH`? |
| --- | --- | --- |
| Linux, macOS | `~/.local/bin` | Often on Linux, not on macOS. If it isn't, the script prints the line to add to your shell's startup file. It doesn't edit the file itself. |
| Linux, macOS, as root | `/usr/local/bin` | Yes, on most systems. |
| Windows | `%LOCALAPPDATA%\Programs\jolt` | The script adds it for you. |

The script also warns you when another program named `jolt`, such as legacy
Jolt's, comes first on your `PATH`, and names it. That one is then what
`jolt` runs, until you remove it or change the order.

### Why the script uses sudo on Linux

Installing the program takes no special rights. But Jolt runs every compile
and link in a **sandbox**, an isolated environment in which a command sees
only the files it was given, and some distributions need a change that only
root can make before it works. The script looks for what is missing, says
what it is going to do, and does it with `sudo`, which may ask for your
password:

- **An AppArmor profile**, on Ubuntu 23.10 and newer. Jolt's sandbox is made
  of user namespaces, a feature of the kernel that Ubuntu allows only to
  programs that have such a profile. Without it every build fails. See
  [What the machine needs](rules/sandbox.md#what-the-machine-needs).
- **The programs `newuidmap` and `newgidmap`**, if the machine doesn't have
  them. Only [`rule.oci.build`](guide/containers.md) needs them, to run the
  `RUN` steps of a Dockerfile. Debian and Ubuntu have them in the package
  `uidmap`, Fedora and Red Hat in `shadow-utils`, Arch Linux and openSUSE in
  `shadow`, and Alpine in `shadow-uidmap`.

If nothing is missing, the script doesn't run `sudo`. If you can't use
`sudo`, Jolt is installed all the same, and the script prints the commands
for someone who can.

### Another version or directory

Two environment variables change what the script does. `JOLT_VERSION` names
the [release](https://github.com/srand/jolt-v2/releases) to install, and
`JOLT_INSTALL_DIR` the directory to install into. On Linux and macOS they go
before `sh`, which runs the script:

```sh
curl -fsSL https://srand.github.io/jolt-v2/install.sh | JOLT_VERSION=2027.1.1 JOLT_INSTALL_DIR=~/tools sh
```

In PowerShell, set them first. They last until you close the window:

```powershell
$env:JOLT_VERSION = "2027.1.1"
$env:JOLT_INSTALL_DIR = "C:\tools\jolt"
irm https://srand.github.io/jolt-v2/install.ps1 | iex
```

Name the version in CI, so that a new release of Jolt doesn't change your
builds until you choose it.

### Upgrade or remove Jolt

**To upgrade**, run the install command again. It replaces the program, and
leaves the old one as it was if anything goes wrong. On Windows, first close
what is running Jolt, such as an editor with Jolt's extension.

**To remove Jolt**, delete the program from its directory, and the cache in
which it keeps the results of builds. On a Mac the cache is
`~/Library/Caches/jolt` in place of `~/.cache/jolt`:

```sh
rm ~/.local/bin/jolt
rm -rf ~/.cache/jolt
sudo rm -f /etc/apparmor.d/jolt    # Ubuntu: the AppArmor profile
```

On Windows, delete the directories `%LOCALAPPDATA%\Programs\jolt` and
`%LOCALAPPDATA%\jolt`, the cache, and remove the first from your `PATH`
(Settings, "Edit environment variables for your account").

### Install by hand

You don't have to run a script from the internet. You can read it first
([install.sh](https://srand.github.io/jolt-v2/install.sh),
[install.ps1](https://srand.github.io/jolt-v2/install.ps1)), or do what it
does yourself:

1. Download the archive for your system and the file `SHA256SUMS` from the
   [newest release](https://github.com/srand/jolt-v2/releases/latest).
2. Compare the archive's SHA-256, a checksum of its content, with its line
   in `SHA256SUMS`. They differ if the download is damaged.
   `sha256sum <archive>` prints it on Linux, `shasum -a 256 <archive>` on
   macOS and `Get-FileHash <archive>` in PowerShell.
3. Unpack the archive. It holds the one file `jolt`, or `jolt.exe`. Move it
   to a directory on your `PATH`.
4. On Ubuntu 23.10 and newer, install the AppArmor profile as
   [What the machine needs](rules/sandbox.md#what-the-machine-needs) shows.
   On macOS, if you downloaded the archive with a browser, run
   `xattr -d com.apple.quarantine jolt`. macOS otherwise refuses to start
   the program, because it isn't signed by a registered developer.

## Before you start

You need two things on the machine:

- `jolt`, [installed](#install-jolt) as above;
- a C/C++ compiler, gcc or clang. Jolt calls a compiler together with its
  linker and other programs a **toolchain**, and finds it on your `PATH`.

The tutorial's example is written for Linux. On a Mac with Apple silicon,
use `os = "macos"`, `arch = "arm64"` and `toolchain = "clang"` in the
`config` block of `jolt.workspace` below.

## The idea in one minute

Four words carry most of Jolt, and the rest of this page shows each at
work:

- A **workspace** is the directory tree of your project. A file named
  `jolt.workspace` marks its root.
- A **recipe** is a file named `jolt.build`. It describes what to build in
  its directory. Any directory of the workspace may have one.
- A **task** is one thing a recipe describes, with a name: a library, a
  program, a test run, a package. You ask Jolt to build tasks.
- A **rule** knows how to build one kind of thing, such as "a C++
  library". A task says which rule it uses and gives it values, such as
  the source files. Jolt ships rules for common cases, and you can write
  your own.

## The workspace

Create a directory `hello-ws` with this layout. The next sections give the
contents of each file.

```text
hello-ws/
├── jolt.workspace          # marks the workspace root
├── greet/
│   ├── jolt.build          # the task greet: a library
│   ├── include/greet/greet.h
│   └── src/greet.cpp
└── hello/
    ├── jolt.build          # the task hello: a program that uses greet
    └── main.cpp
```

Jolt finds the workspace by walking up from the current directory to the
nearest `jolt.workspace`, so you can run `jolt` from any subdirectory. It
finds the recipes by walking down from the root: every file named exactly
`jolt.build` is one. There is no list of recipes to maintain.

### jolt.workspace

**`jolt.workspace`**

```jolt
workspace {
  default_config = linux-amd64-gcc
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
```

The file has two blocks.

The `config` block defines a **configuration**: a name for what you build
for. This one is named `linux-amd64-gcc` and says that the result is for
the operating system Linux, on the processor architecture amd64 (also
known as x86-64), built with the gcc toolchain. A workspace can have
several configurations, for example one per platform, and build the same
tasks in each. Use `toolchain = "clang"` if clang is your compiler.

The `workspace` block holds settings for the whole workspace. Here it has
one: `default_config` names the configuration to build in when you don't
choose one on the command line.

[Configurations and toolchains](guide/configurations.md) covers the
subject in depth; the tutorial returns to it in
[Switch and configuration reads](language/switch.md).

### The library: greet

The library has one header and one source file, ordinary C++:

**`greet/include/greet/greet.h`**

```cpp
#pragma once

#include <string>

namespace greet {

// A greeting for name.
std::string Hello(const std::string& name);

}  // namespace greet
```

**`greet/src/greet.cpp`**

```cpp
#include "greet/greet.h"

namespace greet {

std::string Hello(const std::string& name) { return "Hello, " + name + "!"; }

}  // namespace greet
```

Its recipe describes how to build it:

**`greet/jolt.build`**

```jolt
# A static C++ library. Its headers export makes include/ visible to the
# tasks that require it.
task greet {
  use rule.cxx.library
  cxx.sources  = glob("src/*.cpp")
  cxx.headers  = glob("include/**/*.h")
  cxx.warnings = all
  export headers { incpaths = ["include"] }
}
```

Line by line:

- The lines that start with `#` are comments. The comment directly above a
  task is its documentation, which `jolt inspect` shows (below).
- `task greet { ... }` defines a task named `greet`. Everything between
  the braces describes it.
- `use rule.cxx.library` says how the task is built: with the rule
  `rule.cxx.library`, which Jolt ships. It compiles C and C++ source files
  and puts the object files into a static library, here `libgreet.a`.
- The three lines that start with `cxx.` give the rule its values. The
  rule calls them its **params**:
    - `cxx.sources` is the list of files to compile. `glob("src/*.cpp")`
      returns every file that matches the pattern, sorted, so a new source
      file is picked up without editing the recipe.
    - `cxx.headers` is the list of the library's header files. `**`
      matches any number of directories.
    - `cxx.warnings = all` turns on the compiler's usual warnings.
- Paths and patterns are relative to the recipe's own directory: `src/*.cpp`
  means `greet/src/*.cpp`.
- `export headers { incpaths = ["include"] }` says what other tasks get
  from this one. It puts the directory `greet/include` on the include path
  of every task that uses `greet`, and of `greet` itself, so that
  `#include "greet/greet.h"` works in both.

### The program: hello

**`hello/main.cpp`**

```cpp
#include <iostream>

#include "greet/greet.h"

int main(int argc, char** argv) {
    std::cout << greet::Hello(argc > 1 ? argv[1] : "world") << "\n";
    return 0;
}
```

**`hello/jolt.build`**

```jolt
# An executable that links the greet library.
task hello {
  use rule.cxx.executable
  requires     = [greet]
  cxx.sources  = ["main.cpp"]
  cxx.warnings = all
}

# What plain "jolt" builds.
task default {
  requires = [hello]
}
```

This recipe defines two tasks.

`hello` uses another rule that Jolt ships, `rule.cxx.executable`, which
compiles sources and links them into a program. The new line is
`requires = [greet]`: it makes `greet` a **dependency** of `hello`. Because
of it, `hello`'s sources are compiled with `greet`'s include path, which
`greet` exported, and the program is linked with `libgreet.a`. You never
write `-I` or `-l` yourself.

`default` uses no rule at all. A task that only requires other tasks is a
way to name a group of them. The name `default` is special in one way: it
is what `jolt`, with nothing after it, builds.

## Build it

In `hello-ws`, or any directory below it, run:

```console
$ jolt
succeeded index . (0.0 s)
succeeded toolchain.discover linux-amd64-gcc (0.4 s)
succeeded greet@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.2 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.3 s)
succeeded greet@linux-amd64-gcc cxx.archive libgreet.a (0.0 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.9 s
$ .jolt/out/linux-amd64-gcc/hello/bin/hello Jolt
Hello, Jolt!
```

The times will differ on your machine, and lines of work that ran side by
side may come in another order.

Each line reports one **job**. A job is one step of the build that Jolt
runs and whose result it stores: one compile, one link. A rule turns a
task into jobs: `rule.cxx.library` gave `greet` one compile job per source
file and one job that makes the library. Read a line like this:

| Part | In `succeeded greet@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.2 s)` |
| --- | --- |
| `succeeded` | How the job ended. |
| `greet@linux-amd64-gcc` | The task the job belongs to, and after `@` the configuration it was built in. |
| `cxx.compile` | The kind of job. `cxx.archive` makes a static library, `cxx.link` a program. |
| `src/greet.cpp.o` | The job's first output file. |
| `(0.2 s)` | How long it ran. |

The first two lines are work Jolt does before the jobs: `index` reads the
workspace's files, and `toolchain.discover` finds your compiler and
identifies it. Both are printed only when they had something to do.

Look at the order: `hello`'s compile ran before `greet`'s library was
made. A job waits only for what it reads. Compiling `main.cpp` needs
`greet`'s header, not its library, so the two compiles run side by side.

### Build it again

```console
$ jolt
succeeded index . (0.0 s)
```

No compile, archive or link is printed, because none ran; at most the
`index` line appears, when Jolt looked at the files again. Jolt keeps the result of every
job, and uses it again as long as nothing that the job reads has changed.
[Caching in one paragraph](#caching-in-one-paragraph) below says how.

Now change the greeting in `greet/src/greet.cpp`, for example `"Hello, "`
to `"Hi, "`, and build again. Only three jobs run: the compile of
`greet.cpp`, the library, and the link of `hello`. `main.cpp` isn't
compiled again, since neither it nor the header it includes changed. Change
the file back before you go on.

### Asking for something else

Plain `jolt` builds the task `default`. To build something else, use
`jolt build`, which takes **build requests**: the tasks to build, each
optionally with a configuration. These all work in the workspace as it is
now:

```sh
jolt build hello                       # one task, and what it requires
jolt build greet hello                 # several tasks
jolt build hello@linux-amd64-gcc       # a task in a named configuration
jolt build hello:main.cpp.o            # only the job that writes main.cpp.o
```

Tasks can also have parameters of their own, which a request sets, as in
`jolt build hello:lang=sv`. The tutorial adds one in
[Tasks, parameters and dependencies](language/tasks.md).

## Where results go

Jolt writes below `.jolt/` at the workspace root, the **output
directory**:

- `.jolt/out/<config>/<task>/<artifact>/` holds the results of the tasks
  you asked for. A task's results are grouped into **named artifacts**:
  the rule for programs puts the program into an artifact named `bin`, so
  `hello` is at `.jolt/out/linux-amd64-gcc/hello/bin/hello`. A library has
  the artifacts `headers` and `archive`.
- `.jolt/log/<id>/` holds the log of each of the last 10 builds:
  `jolt.log`, with everything at the most detailed level, and one log per
  job that ran. `.jolt/log/latest` names the newest. Look here when a job
  fails and you want all of its output.

`.jolt/out` is emptied at the start of every build and then holds exactly
what that build asked for: after `jolt build greet` it holds `greet`'s
artifacts and no `hello`. Nothing is lost by that, since the results stay
in the cache. Add `.jolt/` to your `.gitignore`.

## Caching in one paragraph

Every job has a **fingerprint**: a hash of everything that can influence
its result, such as its command, the contents of its input files, the
identity of the toolchain and the fingerprints of the jobs whose results it
reads. When a job has run, its result, an **artifact**, is stored in the
**local cache** on your machine under that fingerprint. The next time a
job with the same fingerprint is needed, Jolt takes the artifact from the
cache instead of running the job. That is why the second build ran
nothing, and why changing `greet.cpp` ran exactly the jobs that depend on
it. The local cache is shared by all your workspaces and checkouts, so a
second checkout of the same sources builds without compiling. See
[Caching and fingerprints](caching.md).

## A tour of the commands

| Command | What it does |
| --- | --- |
| `jolt` | Builds the task `default`. Prints the help when the workspace has no such task. |
| `jolt build <request>...` | Builds the requested tasks. |
| `jolt list` | Prints the name of every task in the workspace, one per line. |
| `jolt inspect <request>` | Shows a task's documentation, parameters, dependencies, rules and artifacts. `-v` adds its jobs; `-vv` adds each job's command, fingerprint and influences. |
| `jolt generate compdb [request...]` | Writes `compile_commands.json` for clangd and other editors' C++ support: the C and C++ compiles of the requested tasks and the tasks they require, without running them. |
| `jolt fmt [file...]` | Rewrites recipe files in the canonical format. `--check` only lists files that aren't in it. |
| `jolt clean [request...]` | Removes build results: of the requested tasks, or everything, including your local cache (it asks first). |
| `jolt lsp` | Runs the language server that the VS Code extension uses. |

Two of them are worth trying now. `jolt list` shows what there is to
build:

```console
$ jolt list
default
greet
hello
```

`jolt inspect` explains one task. It is the first thing to reach for when
a task doesn't build the way you expect:

```console
$ jolt inspect hello
hello  (hello/jolt.build line 2)
  An executable that links the greet library.

Parameters
  none

Instance
  hello@linux-amd64-gcc

Configuration
  linux-amd64-gcc
  reads os = linux

Dependencies
  greet@linux-amd64-gcc

Rules
  cxx.executable
    cxx.sources = [hello/main.cpp]  from the task "hello" at hello/jolt.build line 5
...
    cxx.warnings = all  from the task "hello" at hello/jolt.build line 6
...

Artifacts
  bin
...
```

The output is long; `...` stands for lines left out here. From the top:

- the task, where it is defined, and its documentation, taken from the
  comment above it;
- its parameters, of which `hello` has none yet;
- the configuration it is built in, and what it reads of it;
- its dependencies;
- under **Rules**, every param of each rule the task uses, with its value
  and where the value came from. Most lines say `from the param's
  default`: a rule has many params, and you set only the ones you care
  about. The two you set are attributed to their lines in the recipe;
- under **Artifacts**, the named artifacts the task produces.

Recipes must be in one **canonical format**: a recipe that isn't fails the
build, with an error naming the first line that differs. Run `jolt fmt`
before you commit, or let your editor format on save
([Editor support](editor.md)). The next page shows the format.

The [command-line reference](reference/cli.md) lists every command and
option.

## Next steps

- [Files and syntax](language/files-and-syntax.md) is the next page of the
  tutorial. It starts from this workspace.
- [C and C++](guide/cxx.md) covers the builtin C/C++ rules in depth.
- `examples/` in the Jolt repository holds a runnable workspace for each
  area, from C++ libraries and googletest to Go, Rust, protobuf and
  container images; its `README.md` lists them.
