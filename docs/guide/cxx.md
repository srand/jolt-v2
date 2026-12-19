# C and C++

Jolt's builtin C/C++ rules are `rule.cxx.library`, for static and shared
libraries, and `rule.cxx.executable`, for programs. They compile each
source with one `cxx.compile` job, so compiles run in parallel across
tasks and each object is cached on its own. All their params start with
`cxx.`; the [reference](../reference/builtin-rules.md#rulecxxlibrary)
lists every one with its type and default.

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

This builds `libnet.a` (`net.lib` with msvc) in the task's `archive`
artifact. `cxx.name` names the files apart from the task:
`cxx.name = "jolt"` in a task `jolt.lib` builds `libjolt.a`.

- **Headers.** `cxx.headers` lists the library's headers. They become the
  `files` of its `headers` artifact, and they are the candidate headers
  that decide which compiles rerun when a header changes (see
  [Caching](../caching.md#headers)). List every header your sources or
  your dependents include.
- **Include paths and defines for dependents.** `export headers` adds
  include directories and defines to the `headers` artifact. Every task
  that requires `net`, directly or through other tasks, compiles with them.
  `net`'s own compiles get the exported include directories but not the
  exported defines: a define the library itself needs goes in
  `cxx.defines` too.
- **Include paths and defines for this task only.** `cxx.incpaths` and
  `cxx.defines` apply to the task's own compiles and aren't passed on.

Each compile gets, in this order: the task's `cxx.incpaths`, the include
paths of its own `headers` export, and those of its dependencies' `headers`
artifacts in dependency order; and the task's `cxx.defines` followed by
the defines of its dependencies' `headers`.

## An executable

```jolt
task app {
  use rule.cxx.executable
  requires    = [net]
  cxx.sources = ["main.cpp"]
  cxx.libs    = ["m"]
}
```

This links `app` (`app.exe` on Windows) into the task's `bin` artifact,
whose `program` is the executable, so the task can also be used as a
[tool](../rules/tools-and-hosts.md#tools). After `jolt build app`, run it
from `.jolt/out/<config>/app/bin/app`.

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
-lpthread`.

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
  cxx.visibility = "hidden"
  export headers { incpaths = ["include"] }
}
```

With `cxx.shared = true` the library is linked by one `cxx.link` job into
the `shared` artifact: `libutil.so` on Linux, `libutil.dylib` on macOS,
`util.dll` and its import library `util.lib` on Windows. Every compile is
position-independent.

- **Exports.** With `cxx.visibility = "default"` every global symbol is
  exported, on Windows too. With `"hidden"`, only symbols your code marks
  for export are.
- **Names.** The soname is `libutil.so` on Linux; the install name is
  `@rpath/libutil.dylib` on macOS.
- **Linking.** A shared library is linked with the archives and shared
  libraries of its dependencies, its `cxx.libs` and its `cxx.ldflags`. The
  archives it absorbs are not passed on: a task that requires `util` sees
  its `shared` artifact, not the archive of `base`.
- **Runtime.** Its `shared` artifact's `runtime` field lists the shared
  libraries it needs at run time, those of its own shared dependencies.

### Shared libraries in the lib artifact

An executable's `bin` artifact holds the executable, and its `lib`
artifact every shared library it needs, directly or through other shared
libraries, flat by their file names (`lib/libcore.so`). On Linux the
executable is linked with the rpath `$ORIGIN/../lib`, and on macOS with
`@loader_path/../lib`; a shared library is linked with `$ORIGIN`
(`@loader_path`), so that it finds those it needs beside it. So
`.jolt/out/<config>/app/bin/app`, a copy of it with the contents of `lib`
in a sibling directory (`/usr/bin` and `/usr/lib`), or a job that runs it
as a tool or in rule.googletest.run, which gets both artifacts side by
side, runs without `LD_LIBRARY_PATH` or any other setting. On Windows the
DLLs stay beside the `.exe` in `bin`, where they are found anyway, and
`lib` is empty. A program that needs no shared library has an empty `lib`
artifact too, so `<task>.lib.files` reads on every configuration
(DSL-037).

## Sources and languages

A source's language follows its extension: `.c` is C; `.cc`, `.cpp`,
`.cxx` and `.c++` are C++; `.S` and `.s` are assembly. A header (`.h`,
`.hh`, `.hpp`, `.hxx`, `.h++`, `.inl`, `.ipp`, `.tpp`) is a header source,
which isn't compiled (see [Private files a compile reads](#private-files-a-compile-reads)).
Any other extension is an error naming the file, unless a file block sets
`cxx.language`, which also makes a header a source that is compiled:

```jolt
task lib {
  use rule.cxx.library
  cxx.sources = glob("src/*.c") + ["src/table.inc"]
  cxx.c_std   = "c11"
  file "src/table.inc" { cxx.language = "c++" }
}
```

C sources get `cxx.c_std`, C++ sources `cxx.std`, and assembly no
standard. Raw flags come in two kinds: `cxx.flags` reach the sources of
every language, and each language has a list of its own, `cxx.cflags` for
C, `cxx.cxxflags` for C++ and `cxx.asflags` for assembly, which come after
`cxx.flags`. A C++-only option such as `-freflection` belongs in
`cxx.cxxflags`, so that the task's C and assembly sources don't get it:

```jolt
task lib {
  use rule.cxx.library
  cxx.sources  = glob("src/*.cpp", "src/*.c", "src/*.S")
  cxx.flags    = ["-fno-omit-frame-pointer"]
  cxx.cxxflags = ["-freflection"]
  cxx.asflags  = ["-Wa,--noexecstack"]
}
```

A source whose `cxx.language` is set gets the list of that language,
whatever its extension. `cxx.asflags` are arguments of the gcc or clang
driver that compiles the assembly, so an option of the assembler itself is
written `-Wa,<option>`. Every compile gets the task's `cxx.optimize`,
`cxx.debug_info` and `cxx.warnings`. Assembly with msvc is an error. See
[Per-file values](../language/file-blocks.md) for setting defines, include
paths and flags for some files only.

## Private files a compile reads

A compile's sandbox holds its source, the task's `cxx.headers` and the
headers of the dependencies it sees. A header the task keeps to itself, or
data that `#embed` reads, goes in `cxx.candidates`:

```jolt
task lib {
  use rule.cxx.library
  cxx.sources    = glob("src/*.cpp")
  cxx.headers    = glob("include/**/*.h")
  cxx.candidates = glob("src/*.h") + ["data/logo.bin"]
  export headers { incpaths = ["include"] }
}
```

The task's own compiles may read them; they are never exported, so the
compiles of tasks that require `lib` don't see them. Like headers, they
count in a compile's fingerprint by path, and by content only once its
compiler reports reading them: changing `data/logo.bin` recompiles only
the sources that embed it. gcc and clang report only what the
preprocessor reads (`#include`, `#embed`), so a file that a flag names,
such as profile data, counts by path only. An assembly source's
candidates, which its `.incbin` may read without the compiler reporting
it, and every candidate with msvc, count by content. Set them per file
with a file block (`file "a.cpp" { cxx.candidates += [...] }`) so that
only that file's compile depends on them.

Headers listed among the sources are candidates too: a task's private
headers can stay in `cxx.sources`, as a glob of its source directory
lists them:

```jolt
task parser {
  use rule.cxx.library
  cxx.sources = glob("src/*")   # parse.cpp, lex.cpp and token.hpp
}
```

Such a header source gets no compile and no object (nor a `cxx.tidy` job
of `rule.cxx.tidy`), is a candidate of every compile of the task, and is
never exported: a header of the task's interface goes in `cxx.headers`.
[`jolt generate compdb`](../reference/cli.md#jolt-generate-compdb) gives it an entry, so
that your editor indexes it with the task's settings. With `cxx.language`
set for it in a file block, it is compiled as a source of that language
instead, and is still a candidate of the task's other compiles and
`cxx.tidy` jobs.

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

Its two jobs write `embed.h` and `embed.c`, which the later
`use rule.cxx.executable` compiles with the task's settings. With gcc 15
or later and clang 19 or later the source reads the files with `#embed`;
otherwise, and with msvc, it holds them as byte arrays. Editing an
embedded file compiles only `embed.c` again (and links): the header
depends only on the files' names, so `main.cpp`'s compile comes from the
cache. See
[rule.cxx.embed](../reference/builtin-rules.md#rulecxxembed) for the
identifiers, `header` and the errors.

## What the settings become

The rules translate toolchain-neutral settings into each toolchain's
arguments:

| Setting | gcc and clang | msvc |
| --- | --- | --- |
| `cxx.std = "c++20"` | `-std=c++20` | `/std:c++20` (`/std:c++latest` for c++23 and c++26) |
| `cxx.c_std = "c17"` | `-std=c17` | `/std:c17` (c23 is an error) |
| `cxx.optimize`: none, debug, speed, size | `-O0`, `-Og`, `-O2`, `-Os` | `/Od`, `/Od`, `/O2`, `/O1` |
| `cxx.debug_info = true` | `-g` | `/Z7`, and `/DEBUG` at link |
| `cxx.debug_level = "lines"` (with `cxx.debug_info`) | `-g1` (gcc), `-gline-tables-only` (clang), in place of `-g` | as `"full"`: `/Z7`, and `/DEBUG` at link |
| `cxx.warnings`: default, all, error | nothing, `-Wall -Wextra`, `-Wall -Wextra -Werror` | nothing, `/W4`, `/W4 /WX` |
| shared library | `-fPIC` (Linux) | |
| `cxx.visibility = "hidden"` | `-fvisibility=hidden` | |
| `cxx.defines` | `-D<value>` | `/D<value>` |
| include paths | `-I<path>` | `/I<path>` |
| `cxx.libs` | `-l<name>` | `<name>.lib` |

A compile's arguments come in this order: language and standard, optimize,
debug info, warnings, PIC and visibility, defines, include paths, and the
raw flags last, so that a raw flag can override the rest:
`cxx.flags = ["-O3"]` wins over the `-O2` of `"speed"`. The raw flags are,
in order, the other cflags of the pkg-config system libraries the task
sees (such as `-pthread`), `cxx.flags`, and the list of the source's
language (`cxx.cflags`, `cxx.cxxflags` or `cxx.asflags`), so that
`cxx.cxxflags = ["-O1"]` wins over `cxx.flags = ["-O3"]`.

A link's arguments are its objects, then the archives of its
dependencies in dependency order, their shared libraries and the libs,
then `cxx.ldflags` last. With gcc and clang on every target but macOS,
the archives, shared libraries and libs are enclosed in one
`-Wl,--start-group ... -Wl,--end-group`, so that archives that need each
other link whatever their order, with whichever linker the driver runs
(GNU ld, gold, lld or mold). A link without any has no group; macOS's
ld64 and msvc's link.exe, which resolve archives in any order, get none.

The compiler is `gcc` for C and `g++` for C++ with gcc, `clang` and
`clang++` with clang, and `cl.exe` with msvc. A link uses the C++ driver if
any of its objects is C++. Archives are built in deterministic mode, and
the same inputs and toolchain give byte-identical objects, archives and
programs on any machine.

`jolt inspect -vv <task>` shows each job's exact command.

## What waits for what

A compile waits only for the `headers` artifacts of the task's
dependencies, and a link only for their `archive` and `shared` artifacts.
In a clean build of `app` requiring `util`, the compile of `main.cpp`
starts while `util` is still compiling; only the link waits for
`libutil.a`.

## Precompiled headers

When every source of a task includes the same heavy headers, name one
header that includes them as `cxx.pch` (and one for C sources as
`cxx.c_pch`). Every compile force-includes it, so the sources needn't
include it, and Jolt precompiles it once, in a `cxx.pch` job with the
task's settings, before the compiles that use it:

```
task core {
  use rule.cxx.library
  cxx.sources = ["src/a.cpp", "src/b.cpp"]
  cxx.headers = ["src/config.hpp"]
  cxx.pch     = "src/pch.hpp"
}
```

List the headers it includes from the workspace in `cxx.headers`, as for
any compile. Editing one of them runs the `cxx.pch` job and every compile
again; editing a source runs only its compile. A source whose file block
changes its defines, incpaths, flags or language compiles the header from
its text instead. It works with gcc, clang and msvc, but not with
`cxx.modules`. See
[Precompiled headers](../reference/builtin-rules.md#precompiled-headers).

## C++20 modules

With `cxx.modules = true`, a task's sources can be C++20 named modules:
interface units (`export module net;`, usually `.cppm`), partitions and
implementation units. You don't list which source provides or imports which
module:

```
task net {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["net.cppm", "socket.cpp", "util.cpp"]
}
```

Jolt scans each C++ source with the compiler's dependency scanner (one
`cxx.scan` job each, cached like any job), then compiles each source after
the compiles of the modules it imports, and of nothing else; a task that
requires `net` and imports it waits for the compile of `net.cppm`, not for
`libnet.a`. Modules need `cxx.std` = `c++20` or later and gcc 14 or later,
or clang 17 or later with `clang-scan-deps` beside `clang++`. Header units
(`import <vector>;`) and `import std;` aren't supported yet.

See also: [System libraries](system-libraries.md),
[Configurations and toolchains](configurations.md),
[Common recipes](recipes.md).
