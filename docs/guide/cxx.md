# C and C++

This page shows how to build C and C++ code with Jolt's builtin rules:
static libraries, shared libraries and programs, and what each of their
settings does to the compiler's and linker's command lines. Read it when
you write a recipe for C or C++ code, or want to know why a compile or a
link got the arguments it got. It builds on
[Getting started](../getting-started.md), which builds one library and one
program with these rules.

A few words that the page uses throughout:

- A **task** is a named unit of work in a recipe (a `jolt.build` file),
  such as "the library `net`". See
  [Tasks, parameters and dependencies](../language/tasks.md).
- A **rule** is reusable build logic that a task applies with
  `use rule.<name>`. A task runs nothing itself: its rules turn the values
  the task sets into jobs.
- A **job** is one unit that Jolt schedules and runs, such as one compile
  or one link. Each job's result is kept in the cache under the job's
  **fingerprint**, a hash of everything that can influence the result, and
  a job whose fingerprint is already in the cache doesn't run again. See
  [Caching and fingerprints](../caching.md).
- A task publishes its results as **named artifacts**, such as `headers`,
  `archive` and `bin`. The tasks that depend on it read those. See
  [Named artifacts and dependencies](../language/artifacts.md).

The C/C++ rules are `rule.cxx.library`, for static and shared libraries,
and `rule.cxx.executable`, for programs. They compile each source with a
job of its own (a `cxx.compile` job), so compiles run in parallel, also
across tasks, and each object file is cached on its own: editing one
source compiles that one source again.

A rule's inputs are its **params**. A task sets the params of the C/C++
rules by names that start with `cxx.`, such as `cxx.sources`; `cxx` is the
rules' **family**, the first part of their names, and both rules read the
same `cxx.` values of a task
([How values reach rules](../language/data-flow.md) explains this). The
[reference](../reference/builtin-rules.md#rulecxxlibrary) lists every
param with its type and default.

Example: `examples/cxx` in the Jolt repository builds a shared library with a private dependency, its tests and a program.

## A static library

```jolt
task net {
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp")
  cxx.headers = glob("include/**/*.h")
  export headers {
    incpaths = ["include"]
    defines  = ["NET_API=1"]
  }
}
```

Line by line:

- `use rule.cxx.library` makes `net` a library. Unless `cxx.shared` is
  set, it is a static one.
- `cxx.sources` lists the files to compile. `glob` returns the files that
  match its patterns, sorted. Paths and patterns are relative to the
  directory of the `jolt.build` file they are written in.
- `cxx.headers` lists the library's header files.
- `export headers { ... }` adds include directories and preprocessor
  defines for the tasks that use the library.

`jolt build net` compiles each source in a `cxx.compile` job and then
builds `libnet.a` (`net.lib` with msvc) in one `cxx.archive` job. The
library is the task's `archive` artifact; its headers, include directories
and defines are its `headers` artifact. The files are named after the
task. `cxx.name` names them differently: `cxx.name = "jolt"` in a task
`jolt.lib` builds `libjolt.a`.

The three places where headers, include paths and defines are set do
different things:

- **Headers.** `cxx.headers` lists the library's headers. They become the
  `files` of its `headers` artifact. They are also the candidate headers
  of its compiles: the headers a compile may read, which decide which
  compiles rerun when a header changes (see
  [Caching](../caching.md#headers)). A compile can't read a workspace
  header that it isn't given, so list every header your sources or your
  dependents include.
- **Include paths and defines for dependents.** `export headers` adds
  include directories and defines to the `headers` artifact. Every task
  that requires `net`, directly or through other tasks, compiles with them.
  `net`'s own compiles get the exported include directories but not the
  exported defines: a define the library itself needs goes in
  `cxx.defines` too.
- **Include paths and defines for this task only.** `cxx.incpaths` and
  `cxx.defines` apply to the task's own compiles and aren't passed on.

Each compile gets its include paths in this order:

1. the task's `cxx.incpaths`;
2. the include paths of the task's own `headers` export;
3. those of its dependencies' `headers` artifacts, in dependency order
   (a task before the tasks it requires).

It gets the task's `cxx.defines` first, followed by the defines of its
dependencies' `headers` artifacts.

## An executable

```jolt
task app {
  use rule.cxx.executable
  requires    = [net]
  cxx.sources = ["main.cpp"]
  cxx.libs    = ["m"]
}
```

- `use rule.cxx.executable` makes `app` a program.
- `requires = [net]` makes `net` a dependency of `app`: `app`'s compiles
  get the include directories and defines of `net`'s `headers` artifact,
  and its link gets `libnet.a` from `net`'s `archive` artifact. You write
  no `-I` or `-L` for a dependency.
- `cxx.libs` names further libraries to link, as the linker's `-l` takes
  them: `"m"` becomes `-lm`.

`jolt build app` compiles `main.cpp` and links `app` (`app.exe` on
Windows) with one `cxx.link` job. The executable is the task's `bin`
artifact. That artifact's `program` field names the executable, which is
what lets a rule run the task's program in its own jobs, as a
[tool](../rules/tools-and-hosts.md#tools). After `jolt build app`, run it
from `.jolt/out/<config>/app/bin/app`, where `<config>` is the name of the
[configuration](configurations.md) the build used.

The link uses, in this order:

1. the task's objects;
2. the archives of its dependencies, in dependency order, which is the
   order that resolves static libraries: a library before the libraries it
   requires;
3. the shared libraries of its dependencies;
4. the `cxx.libs` of the task and of its dependencies, each named once,
   in first-seen order;
5. the task's `cxx.ldflags`.

For `app` requiring `util`, which requires `base` and sets
`cxx.libs = ["pthread"]`, the link is `main.cpp.o libutil.a libbase.a
-lpthread`. `app` doesn't name `base` or `pthread`: archives and libs
reach it through `util`.

`rule.cxx.executable` has the params of `rule.cxx.library` except
`cxx.shared` and `cxx.visibility`.

## A shared library

```jolt
task util {
  use rule.cxx.library
  requires       = [base]
  cxx.sources    = glob("src/*.cpp")
  cxx.headers    = glob("include/**/*.h")
  cxx.shared     = true
  cxx.visibility = hidden
  export headers { incpaths = ["include"] }
}
```

`cxx.shared = true` is what makes the library shared. Instead of the
`cxx.archive` job, one `cxx.link` job links the objects into the task's
`shared` artifact: `libutil.so` on Linux, `libutil.dylib` on macOS,
`util.dll` and its import library `util.lib` on Windows. Every compile is
position-independent.

- **Exports.** `cxx.visibility` chooses which symbols the library exports.
  With `default`, every global symbol is exported, on Windows too. With
  `hidden`, only the symbols your code marks for export are.
- **Names.** The soname is `libutil.so` on Linux; the install name is
  `@rpath/libutil.dylib` on macOS.
- **Linking.** A shared library is linked with the archives and shared
  libraries of its dependencies, its `cxx.libs` and its `cxx.ldflags`. The
  archives it absorbs are not passed on: a task that requires `util` sees
  its `shared` artifact, not the archive of `base`, which is already
  inside `libutil.so`.
- **Runtime.** Its `shared` artifact's `runtime` field lists the shared
  libraries it needs at run time, those of its own shared dependencies.

### Shared libraries in the lib artifact

A program linked with shared libraries must find them when it runs. Jolt
arranges that without `LD_LIBRARY_PATH` or any other setting.

An executable's `bin` artifact holds the executable. Its `lib` artifact
holds every shared library it needs, directly or through other shared
libraries, flat by their file names (`lib/libcore.so`). The program finds
them through its rpath, the search path the linker records in it:

- On Linux the executable is linked with the rpath `$ORIGIN/../lib`, and
  on macOS with `@loader_path/../lib`: the `lib` directory beside the
  executable's own `bin` directory.
- A shared library is linked with `$ORIGIN` (`@loader_path`), so that it
  finds the libraries it needs beside itself.

So all of these run as they are:

- `.jolt/out/<config>/app/bin/app`;
- a copy of it with the contents of `lib` in a sibling directory, such as
  `/usr/bin` and `/usr/lib`;
- a job that runs the program as a tool or in `rule.googletest.run`
  ([googletest programs](googletest.md)), which gets both artifacts side
  by side.

On Windows the DLLs stay beside the `.exe` in `bin`, where Windows finds
them anyway, and `lib` is empty. A program that needs no shared library
has an empty `lib` artifact too. The artifact therefore always exists, and
a recipe may read `<task>.lib.files` in every configuration.

## Sources and languages

Jolt tells a source's language from its extension:

- `.c` is C;
- `.cc`, `.cpp`, `.cxx` and `.c++` are C++;
- `.S` and `.s` are assembly;
- a header (`.h`, `.hh`, `.hpp`, `.hxx`, `.h++`, `.inl`, `.ipp`, `.tpp`)
  is a header source, which isn't compiled (see
  [Private files a compile reads](#private-files-a-compile-reads)).

Any other extension is an error naming the file, unless the task sets
`cxx.language` for it. A value for some files only is set in a file
block, `file "<pattern>" { ... }` (see
[Per-file values](../language/file-blocks.md)). Setting `cxx.language`
for a header also makes it a source that is compiled:

```jolt
task lib {
  use rule.cxx.library
  cxx.sources = glob("src/*.c") + ["src/table.inc"]
  cxx.c_std   = "c11"
  file "src/table.inc" { cxx.language = "c++" }
}
```

Here the `.c` files are compiled as C11, and `src/table.inc`, whose
extension says nothing, as C++.

The language standard follows the language: C sources get `cxx.c_std`,
C++ sources `cxx.std`, and assembly no standard.

Raw flags, which the rules pass to the compiler as they are, come in two
kinds:

- `cxx.flags` reach the sources of every language.
- Each language has a list of its own, which comes after `cxx.flags`:
  `cxx.cflags` for C, `cxx.cxxflags` for C++ and `cxx.asflags` for
  assembly.

A C++-only option such as `-freflection` belongs in `cxx.cxxflags`, so
that the task's C and assembly sources don't get it:

```jolt
task lib {
  use rule.cxx.library
  cxx.sources  = glob("src/*.cpp", "src/*.c", "src/*.S")
  cxx.flags    = ["-fno-omit-frame-pointer"]
  cxx.cxxflags = ["-freflection"]
  cxx.asflags  = ["-Wa,--noexecstack"]
}
```

Every compile of this task gets `-fno-omit-frame-pointer`; only the C++
compiles get `-freflection`, and only the assembly compiles
`-Wa,--noexecstack`.

- A source whose `cxx.language` is set gets the list of that language,
  whatever its extension.
- `cxx.asflags` are arguments of the gcc or clang driver that compiles the
  assembly, so an option of the assembler itself is written
  `-Wa,<option>`.
- Every compile, of any language, gets the task's `cxx.optimize`,
  `cxx.debug_info` and `cxx.warnings`.
- Assembly with msvc is an error.

See [Per-file values](../language/file-blocks.md) for setting defines,
include paths and flags for some files only.

## Private files a compile reads

Each compile runs in a [sandbox](../rules/sandbox.md): it can read only
the files Jolt gives it, so that nothing it reads is missing from its
fingerprint. A compile's sandbox holds its source, the task's
`cxx.headers` and the headers of the dependencies it sees. Any other file
of the workspace isn't there.

A header the task keeps to itself, or data that `#embed` reads, goes in
`cxx.candidates`:

```jolt
task lib {
  use rule.cxx.library
  cxx.sources    = glob("src/*.cpp")
  cxx.headers    = glob("include/**/*.h")
  cxx.candidates = glob("src/*.h") + ["data/logo.bin"]
  export headers { incpaths = ["include"] }
}
```

The task's own compiles may read the headers in `src/` and
`data/logo.bin`. Candidates are never exported, so the compiles of tasks
that require `lib` don't see them.

How a candidate counts in a compile's fingerprint decides what a change
to it rebuilds:

- Like headers, candidates count by path, and by content only once the
  compiler reports reading them: changing `data/logo.bin` recompiles only
  the sources that embed it.
- gcc and clang report only what the preprocessor reads (`#include`,
  `#embed`), so a file that a flag names, such as profile data, counts by
  path only.
- An assembly source's candidates, which its `.incbin` may read without
  the compiler reporting it, and every candidate with msvc, count by
  content.

Set candidates per file with a file block
(`file "a.cpp" { cxx.candidates += [...] }`) so that only that file's
compile depends on them.

Headers listed among the sources are candidates too. A task's private
headers can therefore stay in `cxx.sources`, where a glob of its source
directory lists them anyway:

```jolt
task parser {
  use rule.cxx.library
  cxx.sources = glob("src/*")   # parse.cpp, lex.cpp and token.hpp
}
```

Such a header source (here `token.hpp`):

- gets no compile and no object, nor a `cxx.tidy` job of `rule.cxx.tidy`,
  the rule that runs clang-tidy;
- is a candidate of every compile of the task;
- is never exported: a header of the task's interface goes in
  `cxx.headers`;
- gets an entry from
  [`jolt generate compdb`](../reference/cli.md#jolt-generate-compdb),
  which writes `compile_commands.json`, so that your editor indexes it
  with the task's settings.

With `cxx.language` set for it in a file block, it is compiled as a source
of that language instead, and is still a candidate of the task's other
compiles and `cxx.tidy` jobs.

## Embedding files

`rule.cxx.embed` puts data files (images, shaders, certificates) into a
library or program through a generated header, from C and C++ alike:

```jolt
task app {
  use rule.cxx.embed { files = ["assets/logo.png", "certs/ca.pem"]  prefix = "res_" }
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
```

```cpp
#include <span>
#include "embed.h"

std::span<const unsigned char> logo(res_assets_logo_png, res_assets_logo_png_size);
```

The braces after `use rule.cxx.embed` are a **use block**: it sets params
for that one rule, by their short names (`files`, `prefix`). The rule's
two jobs write `embed.h`, which declares one array and its size for each
file, and `embed.c`, which defines them. The rule hands both to the rules
used after it in the task, which is why `use rule.cxx.executable` comes
last: it compiles `embed.c` with the task's settings, together with
`main.cpp`.

With gcc 15 or later and clang 19 or later, `embed.c` reads the files
with `#embed`; otherwise, and with msvc, it holds them as byte arrays.
Editing an embedded file compiles only `embed.c` again (and links): the
header depends only on the files' names, so `main.cpp`'s compile comes
from the cache. See
[rule.cxx.embed](../reference/builtin-rules.md#rulecxxembed) for the
identifiers, `header` and the errors.

## A configuration header

Many C and C++ projects keep what differs between platforms and builds in
one header, by convention `config.h`: whether `<unistd.h>` exists, how
large a `long` is, the project's version. The sources include it and
test its macros (`#ifdef HAVE_UNISTD_H`). The header isn't written by
hand: the build writes it, for the platform it builds for.
`rule.cxx.config` is the rule that writes it. The values come from the
recipe, and one job, which Jolt performs itself without running any
program, turns them into the header:

```jolt
task calc {
  cfg = use rule.cxx.config {
    defines   = { HAVE_UNISTD_H = true, HAVE_WINDOWS_H = false }
    defines01 = { HAVE_THREADS = true }
    values    = { SIZEOF_LONG = "8" }
    strings   = { CALC_VERSION = "1.2.3" }
  }
  use rule.cxx.library {
    sources = ["calc.c"]
    use cfg
  }
}
```

```c
// calc.c
#include "config.h"

#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif

const char* calc_version(void) { return CALC_VERSION; }
```

Two things happen in the task.

**The first use line writes the header.** Its use block has four maps,
one for each way a macro is defined, because C code tests macros in
different ways and the header must fit the code that reads it:

| Param | An entry | Gives | For code that writes |
| --- | --- | --- | --- |
| `defines` | `HAVE_UNISTD_H = true` | `#define HAVE_UNISTD_H` | `#ifdef HAVE_UNISTD_H` |
| | `HAVE_WINDOWS_H = false` | `#undef HAVE_WINDOWS_H` | |
| `defines01` | `HAVE_THREADS = true` | `#define HAVE_THREADS 1` | `#if HAVE_THREADS` |
| | `HAVE_THREADS = false` | `#define HAVE_THREADS 0` | |
| `values` | `SIZEOF_LONG = "8"` | `#define SIZEOF_LONG 8` | `#if SIZEOF_LONG == 8` |
| `strings` | `CALC_VERSION = "1.2.3"` | `#define CALC_VERSION "1.2.3"` | `puts(CALC_VERSION)` |

A value of `values` is written as it is, so it can be a number, an
expression or an attribute; a value of `strings` is written as a C
string literal, with its quotes, and with `\` before a backslash or a
double quote in it. The header the task writes holds one line for each
entry, sorted by name:

```c
/* Generated by Jolt (rule.cxx.config). Do not edit. */

#pragma once

#define CALC_VERSION "1.2.3"
#define HAVE_THREADS 1
#define HAVE_UNISTD_H
#undef HAVE_WINDOWS_H
#define SIZEOF_LONG 8
```

**The second use line compiles with it.** The first use line is assigned
to the result `cfg`, which holds what the rule provides: the header and
the directory it is in. `use cfg` in the library's use block hands both
to the library: the directory becomes an include directory of its
compiles, so that `#include "config.h"` finds the header, and the header
becomes one of the task's headers, so that the compiles wait for the job
that writes it. That is why `rule.cxx.config` comes first.

The build shows the job like any other:

```console
$ jolt build calc
succeeded index . (0.0 s)
succeeded calc@linux-amd64-gcc cxx.config config.h (0.0 s)
succeeded toolchain.discover linux-amd64-gcc (0.5 s)
succeeded calc@linux-amd64-gcc cxx.compile calc.c.o (0.4 s)
succeeded calc@linux-amd64-gcc cxx.archive libcalc.a (0.0 s)
build succeeded in 1.0 s
```

The header's job doesn't wait for the compiler to be found
(`toolchain.discover`): it needs none.

The header is cached by its values alone. Build the task for another
configuration with the same values, and the header comes from the cache;
change `CALC_VERSION`, and the job runs again, and with it the compiles
that include the header.

### Values that the toolchain decides

The example wrote its answers down: `HAVE_UNISTD_H = true`,
`SIZEOF_LONG = "8"`. They are true for Linux on x86-64 and wrong
elsewhere. A recipe can ask the toolchain instead, with the
[check functions](checks.md): `cc.has_header("unistd.h")` is `true` when
the configuration's C compiler finds the header, and `cc.sizeof("long")`
is the size of a `long` for the target. Each is a small cached job that
compiles a few lines, as a `configure` script or Meson does, and its
result is a value like any other:

```jolt
task calc {
  cfg = use rule.cxx.config {
    defines   = { HAVE_UNISTD_H = cc.has_header("unistd.h"), HAVE_WINDOWS_H = cc.has_header("windows.h") }
    defines01 = { HAVE_THREADS = true }
    values    = { SIZEOF_LONG = "${cc.sizeof("long")}" }
    strings   = { CALC_VERSION = "1.2.3" }
  }
  use rule.cxx.library {
    sources = ["calc.c"]
    use cfg
  }
}
```

`cc.sizeof` gives a number, and `values` holds strings, so the number is
written into one with `${...}`. The first build asks the three questions
before it writes the header:

```console
$ jolt build calc
...
succeeded calc@linux-amd64-gcc cxx.check cc.has_header("unistd.h") = true (0.0 s)
succeeded calc@linux-amd64-gcc cxx.check cc.has_header("windows.h") = false (0.0 s)
succeeded calc@linux-amd64-gcc cxx.check cc.sizeof("long") = 8 (0.1 s)
succeeded calc@linux-amd64-gcc cxx.config config.h (0.0 s)
...
```

On Linux the header is the one above. Built for Windows, the same recipe
gives `#undef HAVE_UNISTD_H`, `#define HAVE_WINDOWS_H` and
`#define SIZEOF_LONG 4`, with no `switch` in the recipe. The answers are
cached for the toolchain, so later builds ask nothing. See
[Checks](checks.md) for every check function and for what to do when an
answer surprises you.

Things to know:

- The four maps, and the rule's other params, are set **only in the use
  block**. Elsewhere in a task, `cxx.defines` is the list of `-D` defines
  of the compiles; it has nothing to do with this rule's `defines`.
- A name is a C identifier and belongs to one map. `"CALC-VERSION"`, or
  `CALC_VERSION` in both `values` and `strings`, is an error that names
  the entry.
- `output = "calc/config.h"` names the header otherwise, here for
  `#include "calc/config.h"`.
- A task that requires `calc` and includes the header, or includes a
  public header of `calc` that does, needs the header's directory too.
  The task exports it with
  `export headers { incpaths += cfg.incpaths }`.

### Filling the project's own config.h.in

A project that is built with Meson or with autoconf already has a
template of its configuration header, usually `config.h.in`, with a
comment for each macro and its own layout. To compile such a project's
sources with the rules of this page, without running its build system,
give the template to the rule, and it fills it in place of writing a
header of its own.

A template written for **Meson**'s `configure_file` marks each macro with
a `#mesondefine` line, and may use a value as `@NAME@`:

```c
/* calc's configuration */
#mesondefine HAVE_UNISTD_H
#mesondefine HAVE_WINDOWS_H
#mesondefine HAVE_THREADS
#mesondefine HAVE_OTHER
#define SIZEOF_LONG @SIZEOF_LONG@
#mesondefine CALC_VERSION
```

```jolt
  cfg = use rule.cxx.config {
    defines   = { HAVE_UNISTD_H = true, HAVE_WINDOWS_H = false }
    defines01 = { HAVE_THREADS = true }
    values    = { SIZEOF_LONG = "8" }
    strings   = { CALC_VERSION = "1.2.3" }
    template  = "config.h.in"
  }
```

Each `#mesondefine` line becomes the line that the name's map gives, as
in the table above, and `@SIZEOF_LONG@` becomes the value:

```c
/* calc's configuration */
#define HAVE_UNISTD_H
#undef HAVE_WINDOWS_H
#define HAVE_THREADS 1
/* undef HAVE_OTHER */
#define SIZEOF_LONG 8
#define CALC_VERSION "1.2.3"
```

`HAVE_OTHER` is in no map, so its line becomes a comment: the template
may name more macros than the recipe sets.

A template that **autoheader** wrote for a configure script marks each
macro with an `#undef` line. Name the format with `template_format`:

```c
/* Define to 1 if you have <unistd.h>. */
#undef HAVE_UNISTD_H
#undef HAVE_WINDOWS_H
#undef HAVE_THREADS
```

```jolt
  cfg = use rule.cxx.config {
    defines         = { HAVE_UNISTD_H = true, HAVE_WINDOWS_H = false }
    defines01       = { HAVE_THREADS = true }
    template        = "config.h.in"
    template_format = autoheader
  }
```

```c
/* Define to 1 if you have <unistd.h>. */
#define HAVE_UNISTD_H
/* #undef HAVE_WINDOWS_H */
#define HAVE_THREADS 1
```

As a configure script does, the rule comments out the `#undef` of a
macro that isn't defined, here `HAVE_WINDOWS_H`, in place of leaving
the `#undef` in the header.

With a template, the job checks both directions, and fails without
writing the header when they don't agree:

- A template that uses `@NAME@` for a name the recipe doesn't set fails,
  naming the template's line: `config.h.in:6: no value for SIZEOF_LONG`.
  Meson would write nothing in its place, and the header would be wrong
  without anyone noticing.
- An entry of the recipe that the template never uses fails too:
  `config.h.in: no line uses SIZEOF_LONG, an entry of values`. The
  sources wait for that macro, and a template without a line for it
  would lose it silently; add the line to the template, or remove the
  entry.

A template for CMake's `configure_file` (`#cmakedefine`) is filled by
[rule.cmake.template](cmake.md#generating-headers-from-confighin)
instead. See
[rule.cxx.config](../reference/builtin-rules.md#rulecxxconfig) for every
param and the exact rules of both template formats.

## What the settings become

Recipes don't name compiler options for the common settings. They set
toolchain-neutral params, and the rules translate them into the arguments
of the configuration's toolchain (the compiler suite it names: gcc, clang
or msvc), so one recipe builds with all three:

| Setting | gcc and clang | msvc |
| --- | --- | --- |
| `cxx.std = "c++20"` | `-std=c++20` | `/std:c++20` (`/std:c++latest` for c++23 and c++26) |
| `cxx.c_std = "c17"` | `-std=c17` | `/std:c17` (c23 is an error) |
| `cxx.optimize`: off, debug, speed, size | `-O0`, `-Og`, `-O2`, `-Os` | `/Od`, `/Od`, `/O2`, `/O1` |
| `cxx.debug_info = true` | `-g` | `/Z7`, and `/DEBUG` at link |
| `cxx.debug_level = lines` (with `cxx.debug_info`) | `-g1` (gcc), `-gline-tables-only` (clang), in place of `-g` | as `full`: `/Z7`, and `/DEBUG` at link |
| `cxx.warnings`: default, all, error | nothing, `-Wall -Wextra`, `-Wall -Wextra -Werror` | nothing, `/W4`, `/W4 /WX` |
| shared library | `-fPIC` (Linux) | |
| `cxx.visibility = hidden` | `-fvisibility=hidden` | |
| `cxx.defines` | `-D<value>` | `/D<value>` |
| include paths | `-I<path>` | `/I<path>` |
| `cxx.libs` | `-l<name>` | `<name>.lib` |

The [reference](../reference/builtin-rules.md#rulecxxlibrary) has the
remaining settings, among them the warning level `strict`, sanitizers,
link-time optimization and hardening.

**A compile's arguments** come in this order: language and standard,
optimize, debug info, warnings, PIC and visibility, defines, include
paths, and the raw flags last. Compilers let a later option override an
earlier one, so a raw flag can override the rest:
`cxx.flags = ["-O3"]` wins over the `-O2` of `speed`.

The raw flags are, in order:

1. the other cflags (those that are neither `-I` nor `-D`, such as
   `-pthread`) of the
   [pkg-config system libraries](system-libraries.md#libraries-described-by-pkg-config)
   the task sees;
2. `cxx.flags`;
3. the list of the source's language (`cxx.cflags`, `cxx.cxxflags` or
   `cxx.asflags`).

So `cxx.cxxflags = ["-O1"]` wins over `cxx.flags = ["-O3"]`.

**A link's arguments** are its objects, then the archives of its
dependencies in dependency order, their shared libraries and the libs,
then `cxx.ldflags` last.

With gcc and clang on every target but macOS, the archives, shared
libraries and libs are enclosed in one
`-Wl,--start-group ... -Wl,--end-group`. A linker that reads each
archive once, in order, can fail on archives that need each other; inside
the group they link whatever their order, with
whichever linker the driver runs (GNU ld, gold, lld or mold). A link
without any archive, shared library or lib has no group. macOS's ld64 and
msvc's link.exe, which resolve archives in any order, get none.

**The compiler** is `gcc` for C and `g++` for C++ with gcc, `clang` and
`clang++` with clang, and `cl.exe` with msvc. A link uses the C++ driver if
any of its objects is C++.

Archives are built in deterministic mode, and the same inputs and
toolchain give byte-identical objects, archives and programs on any
machine.

`jolt inspect -vv <task>` shows each job's exact command, without building
anything.

## What waits for what

A job waits only for the artifacts it reads, not for whole tasks. A
compile needs only headers from the task's dependencies, so it waits only
for their `headers` artifacts; a link waits only for their `archive` and
`shared` artifacts.

In a clean build of `app` requiring `util`, the compile of `main.cpp`
starts while `util` is still compiling; only the link waits for
`libutil.a`.

## Precompiled headers

A precompiled header saves compile time when every source of a task
includes the same heavy headers. Write one header that includes them and
name it as `cxx.pch` (and one for C sources as `cxx.c_pch`):

```
task core {
  use rule.cxx.library
  cxx.sources = ["src/a.cpp", "src/b.cpp"]
  cxx.headers = ["src/config.hpp"]
  cxx.pch     = "src/pch.hpp"
}
```

Jolt precompiles `src/pch.hpp` once, in a `cxx.pch` job with the task's
settings, before the compiles that use it. Every compile force-includes
it, so the sources needn't include it themselves.

- List the headers it includes from the workspace in `cxx.headers`, as for
  any compile (here `src/config.hpp`).
- Editing one of them runs the `cxx.pch` job and every compile again;
  editing a source runs only its compile.
- A source whose file block changes its defines, incpaths, flags or
  language is compiled without the precompiled header: it still
  force-includes the header, and compiles it from its text.
- It works with gcc, clang and msvc, but not with `cxx.modules`.

See
[Precompiled headers](../reference/builtin-rules.md#precompiled-headers).

## C++20 modules

With `cxx.modules = true`, a task's sources can be C++20 named modules:
interface units (`export module net;`, usually `.cppm`), partitions and
implementation units. A module must be compiled before the sources that
import it, but you don't list which source provides or imports which
module:

```
task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["net.cppm", "socket.cpp", "util.cpp"]
}
```

Jolt finds the order itself:

1. It scans each C++ source with the compiler's dependency scanner, one
   `cxx.scan` job each, cached like any job.
2. It compiles each source after the compiles of the modules it imports,
   and of nothing else.

A task that requires `net` and imports it waits for the compile of
`net.cppm`, not for `libnet.a`.

Modules need `cxx.std` = `c++20` or later and gcc 14 or later, or clang 17
or later with `clang-scan-deps` beside `clang++`. Header units
(`import <vector>;`) and `import std;` aren't supported yet.

See also: [System libraries](system-libraries.md),
[Third-party packages (joltpkgs)](../joltpkgs.md),
[Configurations and toolchains](configurations.md),
[Common recipes](recipes.md).
