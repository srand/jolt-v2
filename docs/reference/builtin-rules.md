# Builtin rules

A rule is reusable build logic that a task applies with a
`use rule.<name>` line: the task gives the rule values, and the rule turns
them into jobs, the units that Jolt schedules and runs, such as one
compile or one link. Jolt ships the rules on this page; a workspace can
add its own ([Rules and jobs](../rules/writing-rules.md)).

This page is the reference of each builtin rule: its params, the jobs it
declares, the artifacts it publishes and the values it provides. The
[builtin rules guide](../guide/cxx.md) has a page per language or tool
that explains when and how to use the rules, with examples, and each
section here links to its guide page. For the rules whose section has no
table of params, the guide page has it.

## How to read this page

**Params and addresses.** A builtin rule declares its params by short
names, such as `sources`. Its family is the first part of its name:
`cxx`, `cmake`, `meson`, `ninja`, `autotools`, `http`, `github`, `sbom`,
`patch`, `tree`, `archive`, `git`, `googletest`, `coverage`, `go`,
`rust`, `zig`, `java`, `dotnet`, `npm`, `pytest`, `mkdocs`, `doxygen`,
`lint`, `protobuf`, `flatbuffers`, `oci`, `k8s`, `helm` or `kustomize`.
A task sets a param in one of two places:

- in task scope, that is, in the task's body outside any use block, by
  its task-scope address `<family>.<name>` (`cxx.sources`). Every rule of
  the family that the task uses receives the value;
- in a use block, `use rule.<name> { ... }`, by its short name
  (`sources`), for that rule only.

The tables list both. See
[How values reach rules](../language/data-flow.md). Here `net` sets the
sources in task scope and `tool` in a use block:

```jolt
task net {
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp")
}

task tool {
  use rule.cxx.executable {
    sources = ["main.cpp"]
  }
}
```

**The param tables.** "Required" in the Default column means the param has
no default and must be set. Paths are relative to the file that sets them.
A `yes` in the per_file column means that a
[file block](../language/file-blocks.md) may give the param another value
for some of the task's sources. A type `T?` is optional: its value may be
`none`.

**Jobs.** Each section names the kinds of the jobs the rule declares, such
as `cxx.compile`; a job's kind shows in its line in the build's output and
in `resources <kind> { ... }`, with which a task changes a kind's CPUs,
memory and time limit ([Resources](../rules/resources.md)). Most jobs run
a command in a sandbox. Where a section says that Jolt runs or performs a
job itself, the work is done inside `jolt` and no external program is
needed.

**Artifacts.** A named artifact is a set of files and values that a task
publishes for the tasks that require it; they read its fields as
`<task>.<artifact>.<field>`
([Named artifacts and dependencies](../language/artifacts.md)). The
artifact tables give each artifact's fields. A transitive artifact is also
seen by the tasks that require a task that requires the publishing task,
and so on, unless a dependency on the way is `private`. A session artifact
holds what the jobs that ran in this build wrote: it is placed in
`.jolt/out` whether they succeeded or failed, and is never cached. A
failed test run's reports are published this way.

**Provides and results.** Besides publishing artifacts, a rule provides
values, usually the files its jobs wrote, to the use lines that follow it
in the same task. An assigned use line, `r = use rule.<name>`, makes them
the fields of the result `r` (`r.dir`). An unassigned one adds them to
task scope at `<family>.<name>`, where the later rules of the same family
receive them
([How values reach rules](../language/data-flow.md)).

**Candidates.** For a C or C++ compile, a candidate is a file the compile
may read, such as a header. It is available to the compile, but a change
to it runs the compile again only if the compile read it
([Headers](../caching.md#headers)).

## rule.cxx.library

Builds a C or C++ library. It compiles each source with one `cxx.compile`
job and builds a static library with one `cxx.archive` job, or a shared
library with one `cxx.link` job. The commands are those of the
configuration's toolchain (gcc, clang or msvc): the params say what you
want, such as `cxx.optimize = speed`, and Jolt writes each compiler's
flags. Guide: [C and C++](../guide/cxx.md).

| Param | Task-scope address | Type | Default | per_file | Meaning |
| --- | --- | --- | --- | --- | --- |
| `sources` | `cxx.sources` | `list<path>` | required | | The sources to compile. A header among them (`.h`, `.hh`, `.hpp`, `.hxx`, `.h++`, `.inl`, `.ipp`, `.tpp`) without `cxx.language` is a header source: not compiled, a candidate of every compile of the task, never exported. One with `cxx.language` set is compiled, and is a candidate of the task's other compiles. |
| `headers` | `cxx.headers` | `list<path>` | `[]` | | The task's headers: the `files` of its `headers` artifact, and candidate headers of its compiles. |
| `incpaths` | `cxx.incpaths` | `list<path>` | `[]` | yes | Include directories for this task's compiles. |
| `defines` | `cxx.defines` | `list<string>` | `[]` | yes | Definitions for this task's compiles, `NAME` or `NAME=VALUE`. |
| `flags` | `cxx.flags` | `list<string>` | `[]` | yes | Raw flags for sources of every language, passed last, after the other cflags of the task's pkg-config system libraries. |
| `cflags` | `cxx.cflags` | `list<string>` | `[]` | yes | Raw flags for C sources, passed after `cxx.flags`. |
| `cxxflags` | `cxx.cxxflags` | `list<string>` | `[]` | yes | Raw flags for C++ sources, passed after `cxx.flags`. |
| `asflags` | `cxx.asflags` | `list<string>` | `[]` | yes | Raw flags for assembly sources, passed to the gcc or clang driver after `cxx.flags`; an assembler option is `-Wa,<option>`. |
| `candidates` | `cxx.candidates` | `list<path>` | `[]` | yes | Files this task's own compiles may read besides their sources and headers: private headers, data for `#embed`, ... Staged for each compile, never exported. They count by path, and by content only once the compiler reports reading them; for assembly sources and with msvc, always by content. |
| `language` | `cxx.language` | `string` in `c`, `c++`, `asm` | from the extension | yes | The source's language. Set for a header source, it compiles it as that language. |
| `c_std` | `cxx.c_std` | `string` in `c11`, `c17`, `c23` | `c17` | | The C standard. |
| `std` | `cxx.std` | `string` in `c++17`, `c++20`, `c++23`, `c++26` | `c++20` | | The C++ standard. |
| `optimize` | `cxx.optimize` | `enum { off, debug, speed, size }` | `debug` | | Optimization level. |
| `debug_info` | `cxx.debug_info` | `bool` | `true` | | Keep debug information. |
| `debug_level` | `cxx.debug_level` | `enum { full, lines }` | `full` | | With `cxx.debug_info = true`, how much: `lines` keeps only functions and line tables, which a traceback needs to name functions, files and lines, without types or local variables: `-g1` with gcc, `-gline-tables-only` with clang. msvc has no such mode: with it `"lines"` gives full debug information (`/Z7` and `/DEBUG`), as `"full"` does. Ignored with `cxx.debug_info = false`. It combines with `cxx.split_debug` and `cxx.compress_debug`. `preset.cxx.release_traceback`, `preset.cxx.min_size_traceback` and `preset.cxx.traceback` set it to `"lines"`; see [Line tables for tracebacks](#line-tables-for-tracebacks). Not passed to rule.cmake and rule.meson. |
| `warnings` | `cxx.warnings` | `enum { default, all, error, strict }` | `default` | | Warning level: with gcc and clang nothing, `-Wall -Wextra`, `-Wall -Wextra -Werror`, or for `strict` those of `error` and `-Wpedantic -Wshadow -Wconversion -Wsign-conversion`, plus for C++ sources `-Wnon-virtual-dtor -Wold-style-cast -Woverloaded-virtual`; with msvc nothing, `/W4`, `/W4 /WX`, or `/W4 /WX /permissive-`. `preset.cxx.strict` sets `strict`. |
| `sanitizers` | `cxx.sanitizers` | `list<string>` of `address`, `undefined`, `thread`, `leak`, `memory` | `[]` | | The sanitizers every compile and link of the task is built with; see [Sanitizers](#sanitizers). |
| `lto` | `cxx.lto` | `bool` | `false` | | Link-time optimization of every compile, archive and link; see [Link-time optimization, hardening and frame pointers](#link-time-optimization-hardening-and-frame-pointers). `preset.cxx.lto` sets it. |
| `hardening` | `cxx.hardening` | `bool` | `false` | | The usual security hardening: stack protector, `_FORTIFY_SOURCE`, standard library assertions, control-flow protection, and on Linux PIE and read-only relocations. `preset.cxx.hardened` sets it. |
| `frame_pointers` | `cxx.frame_pointers` | `bool` | `false` | | Keep frame pointers, for profilers. `preset.cxx.profiling` sets it with `cxx.debug_info = true`. |
| `split_debug` | `cxx.split_debug` | `bool` | `false` | | Strip a shared library or executable and put its debug information in the `debug` artifact; see [Split debug information](#split-debug-information). Ignored for a static library and with `cxx.debug_info = false`. `preset.cxx.split_debug` sets it. |
| `compress_debug` | `cxx.compress_debug` | `bool` | `true` | | With `cxx.split_debug`, compress the debug sections of the debug files with zstd, where the toolchain's objcopy supports it. |
| `shared` | `cxx.shared` | `bool` | `false` | | Build a shared library instead of a static one. |
| `visibility` | `cxx.visibility` | `enum { default, hidden }` | `default` | | Which symbols a shared library exports. |
| `ldflags` | `cxx.ldflags` | `list<string>` | `[]` | | Raw flags for the link of a shared library, passed last, after the link group. |
| `libs` | `cxx.libs` | `list<string>` | `[]` | | Libraries to link, by `-l` name. Passed on to dependents in the `archive` or `shared` artifact. |
| `name` | `cxx.name` | `string` | the task's name | | Names the files: `lib<name>.a`, `lib<name>.so`, ... |
| `modules` | `cxx.modules` | `bool` | `false` | | C++20 named modules: each C++ source (also `.cppm`) gets a `cxx.scan` job, and its compile is ordered by what the scan finds it imports. Needs `cxx.std` = `c++20` or later and gcc or clang. |
| `coverage` | `cxx.coverage` | `bool` | `false` | | Instrument the compiles and links for code coverage: gcc's `--coverage`, clang's `-fprofile-instr-generate -fcoverage-mapping`. An error with msvc. Usually set by a configuration's preset; see [Code coverage](#code-coverage). |
| `resources` | `cxx.resources` | `list<path>` | `[]` | yes | Windows resource scripts (`.rc`) of a DLL or executable; see [Windows resources](#windows-resources). An error on a configuration whose `os` isn't `windows` and for a static library. |
| `version` | `cxx.version` | `string` | `""` | | The program's version, one to four numbers from 0 to 65535 (`"2.5.1"`): on Windows a generated VERSIONINFO resource. Ignored elsewhere and for a static library. |
| `version_info` | `cxx.version_info` | `map<string, string>` | `{}` | | The strings of that VERSIONINFO (`CompanyName`, `FileDescription`, ...). |
| `manifest` | `cxx.manifest` | `path?` | `none` | | An application manifest, embedded as `RT_MANIFEST` resource 1 (executable) or 2 (DLL). An error where `cxx.resources` is. |
| `pch` | `cxx.pch` | `path?` | `none` | | A header every C++ compile of the task force-includes, precompiled once; see [Precompiled headers](#precompiled-headers). An error with `cxx.modules`. |
| `c_pch` | `cxx.c_pch` | `path?` | `none` | | The same for the task's C compiles. |

The rule publishes these artifacts. `(static)` and `(shared)` mark the
ones a static and a shared library have. A BMI, in the `modules` row, is
the binary module interface that a compiler writes for a C++20 module.

| Artifact | Fields | Transitive | Produced by |
| --- | --- | --- | --- |
| `headers` | `files` (`list<path>`): `cxx.headers`; `incpaths` (`list<path>`); `defines` (`list<string>`). A task's `export headers` adds `incpaths` and `defines`. | yes | the task's files |
| `archive` (static) | `files`: `lib<name>.a` (`<name>.lib` with msvc); `libs`: `cxx.libs`; `lto` (`list<path>`): the archive if `cxx.lto = true`, empty otherwise | yes | `cxx.archive` |
| `modules` (with `cxx.modules`) | `scans` (`list<path>`): the scan results of its sources, from which Jolt knows each module's BMI; `std`: `cxx.std`; `toolchain`: the configuration's toolchain | yes | `cxx.scan` |
| `shared` (shared) | `files`: `lib<name>.so` (Linux), `lib<name>.dylib` (macOS), `<name>.dll` and `<name>.lib` (Windows); `libs`: `cxx.libs`; `runtime`: the shared libraries it needs at run time | no | `cxx.link` |
| `debug` (shared) | `files` (`list<path>`): with `cxx.split_debug`, its debug information, and that of the `debug` artifacts of its dependencies; see [Split debug information](#split-debug-information) | no | `cxx.link` |

With `cxx.coverage = true`, the `archive` and `shared` artifacts also
record the coverage: `coverage` (`list<path>`), the instrumented library;
`notes` (`list<path>`), gcc's notes files (`.gcno`), which its compiles
write beside their objects; and `sources` (`list<path>`), the sources
and headers it compiled. A shared library or program that links an
instrumented archive or shared library links the coverage runtime too.

A shared library is linked with its objects, then its dependencies'
archives, shared libraries and libs in dependency order, then
`cxx.ldflags`. With gcc and clang on every target but macOS, the
archives, shared libraries and libs are in one link group
(`-Wl,--start-group ... -Wl,--end-group`), so that archives that need
each other link whatever their order; a link with none of them has no
group, and ld64 (macOS) and msvc's link.exe get none.

It also provides `library` to the later use lines of its task: the `files`
of its `archive` artifact, or with `cxx.shared = true` those of its
`shared` artifact. The value is a list, so with `lib = use
rule.cxx.library` the library file is `lib.library[0]`; without an
assigned result it is `cxx.library` in task scope. On Windows a shared
library's `library` is the DLL and its import library,
`[<name>.dll, <name>.lib]`, in that order. A shared library also provides
`debug`, the `files` of its `debug` artifact (`cxx.debug` without an
assigned result).

## rule.cxx.executable

Builds a C or C++ program. It compiles like `rule.cxx.library` and links
one executable with one `cxx.link` job, with the archives and shared
libraries of its dependencies.

Params: those of `rule.cxx.library` except `cxx.shared` and
`cxx.visibility`. `cxx.ldflags` applies to the link of the executable;
`cxx.name` names it (`<name>`, or `<name>.exe` on Windows). Its link uses
the same order and link group as a shared library's.

| Artifact | Fields | Produced by |
| --- | --- | --- |
| `bin` | `program`: the executable; `files`: on Windows the DLLs it needs, beside it, and with msvc its PDB unless `cxx.split_debug` is set; `sanitizers` (`list<string>`): `cxx.sanitizers`; with coverage, also `coverage`, `notes` and `sources`, its own and those of what it links | `cxx.link` |
| `lib` | `files` (`list<path>`): the shared libraries it needs, flat (`lib/libcore.so`), which it finds through its rpath `$ORIGIN/../lib` (`@loader_path/../lib` on macOS); empty on Windows and when it needs none | the jobs of its dependencies |
| `debug` | `files` (`list<path>`): with `cxx.split_debug`, its debug information, and that of the `debug` artifacts of its dependencies, among them the shared libraries of its `lib` artifact; see [Split debug information](#split-debug-information) | `cxx.link` |

Like a shared library, it provides `debug`, the `files` of its `debug`
artifact, as a result for the later use lines of its task (`cxx.debug`
without an assigned result), and also `program`, its executable.

### Sanitizers

A sanitizer is a compiler feature that instruments a program to detect a
class of errors when it runs: invalid memory accesses, undefined
behaviour, data races, leaks or reads of uninitialized memory.
`cxx.sanitizers` names the sanitizers a task is built with, in any order
of `"address"`, `"undefined"`, `"thread"`, `"leak"` and `"memory"`. With gcc and
clang every compile gets `-fsanitize=<value>` for each, in the list's
order, and `-fno-omit-frame-pointer`, and with `"undefined"`
`-fno-sanitize-recover=undefined`; every link, of executables and shared
libraries, gets the same `-fsanitize` flags. With msvc, `"address"` gives
`/fsanitize=address` to compiles and links. The fingerprints of the
compiles and links cover it, so sanitized and unsanitized builds never
share objects or programs. The builtin presets `preset.cxx.asan`
(`["address", "undefined"]`), `preset.cxx.ubsan`, `preset.cxx.tsan` and
`preset.cxx.msan` (`["memory"]`) set it, usually for a whole
configuration:

```jolt
config linux-amd64-gcc-asan {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.cxx.asan
}
```

Each of these is an error naming the task, the values and the
configuration's toolchain: `"thread"` with `"address"` or `"leak"`;
`"memory"` with `"address"`, `"leak"` or `"thread"`, with a toolchain
other than clang, or on a configuration whose `os` isn't `linux`; with
msvc, any value but `"address"`; `"leak"` on a configuration whose `os`
isn't `linux`; any value with gcc for `windows`. The toolchain must have
the sanitizers' runtimes: a musl gcc, for one, has none, and the link
fails.

The `bin` artifact of an executable records its sanitizers, and the jobs
of `rule.googletest.run` run such a program with `ASAN_OPTIONS=halt_on_error=1:detect_leaks=1`
(`detect_leaks=0` on macOS), `UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`,
`TSAN_OPTIONS=halt_on_error=1` and `MSAN_OPTIONS=halt_on_error=1`, as far
as its sanitizers include them: a sanitizer's first report ends the
program, fails the job and follows its line.

MemorySanitizer (`"memory"`, `preset.cxx.msan`) reports a use of
uninitialized memory wherever memory was written by code that isn't
instrumented, even when it was initialized. So every library the program
links, the C++ standard library included, must be built with
`-fsanitize=memory` too: an instrumented libc++, and dependencies built
in the same configuration. Jolt doesn't check this; a program that links
an uninstrumented library reports uses that aren't.

### Link-time optimization, hardening and frame pointers

These three params each turn on a group of flags that every toolchain
spells differently. Link-time optimization lets the compiler optimize
across source files at the link. Hardening adds the protections against
memory-corruption exploits that distributions commonly build with. Frame
pointers let a profiler walk the stack cheaply.

`cxx.lto`, `cxx.hardening` and `cxx.frame_pointers` give every compile,
archive and link of the task the flags of the configuration's toolchain.
Their compile flags come after those of `cxx.warnings`, pic and
visibility and before the defines, and their link flags before
`cxx.ldflags`, so that `cxx.defines`, `cxx.flags` and `cxx.ldflags` can
override them (`cxx.flags += ["-U_FORTIFY_SOURCE"]`). The fingerprints
cover them, so builds with and without them never share objects,
archives or programs. They are params of `rule.cxx.library` and
`rule.cxx.executable` only: they don't reach `rule.cmake` or
`rule.meson` projects.

| Setting | gcc | clang | msvc |
| --- | --- | --- | --- |
| `cxx.lto` | compiles and links `-flto=auto`; archives with `gcc-ar` | compiles and links `-flto=thin`, links on Linux and Windows also `-fuse-ld=lld`; archives with `llvm-ar` | compiles `/GL`, links and `lib.exe` `/LTCG` |
| `cxx.hardening` | see below | see below, and C++ compiles also `-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST` | compiles `/GS /guard:cf`; links `/guard:cf /DYNAMICBASE /HIGHENTROPYVA`, on amd64 also `/CETCOMPAT` |
| `cxx.frame_pointers` | compiles `-fno-omit-frame-pointer`, on amd64 and arm64 also `-mno-omit-leaf-frame-pointer` | as gcc | nothing: amd64's unwind data and arm64's frame records already give full stacks |

With gcc and clang, `cxx.hardening = true` gives every compile
`-fstack-protector-strong`; every compile whose `cxx.optimize` isn't
`off` `-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3`; every C++ compile
`-D_GLIBCXX_ASSERTIONS`; on amd64 `-fcf-protection=full`, and on arm64
Linux `-mbranch-protection=standard`. On Linux an executable's compiles
also get `-fPIE` and a static library's `-fPIC`, an executable's link
`-pie`, and the links of executables and shared libraries
`-Wl,-z,relro,-z,now`; macOS and Windows get no PIE or relro flag. It is
an error on a configuration whose `os` is `none`: a bare-metal program
provides its own stack-protector and fortify runtime. A compile that
`cxx.sanitizers` already gives `-fno-omit-frame-pointer` gets it once.

An archive built with `cxx.lto = true` holds LTO objects, which only the
archiver that knows them indexes: its `archive` artifact lists it in
`lto`, and every link of it gets the LTO link flags, even one whose task
doesn't set `cxx.lto`. The builtin presets `preset.cxx.lto`,
`preset.cxx.hardened` and `preset.cxx.profiling` set them:

```jolt
config linux-amd64-gcc-hardened {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.cxx.release
  use preset.cxx.hardened
}
```

### Line tables for tracebacks

With `cxx.debug_info = true` and `cxx.debug_level = lines`, each
compile keeps only the debug information a traceback needs: the functions
and the line tables, without types or local variables. An optimized
program built so, such as a go++ program that prints its traceback on
SIGQUIT, or one that takes a `std::stacktrace`, names each frame's
function and, for code compiled with line tables, its source file and
line, with debug sections much smaller than those of full debug
information. Three builtin presets set it:

| Preset | Values |
| --- | --- |
| `preset.cxx.release_traceback` | `cxx.optimize = speed`, `cxx.debug_info = true`, `cxx.debug_level = lines`, `cxx.defines += ["NDEBUG"]` |
| `preset.cxx.min_size_traceback` | `cxx.optimize = size`, `cxx.debug_info = true`, `cxx.debug_level = lines`, `cxx.defines += ["NDEBUG"]` |
| `preset.cxx.traceback` | `cxx.debug_info = true`, `cxx.debug_level = lines` |

`preset.cxx.traceback` changes the preset before it, such as
`preset.cxx.release` or one of the workspace's, to keep line tables;
`preset.cxx.release_debug_info` and `preset.cxx.debug` set
`cxx.debug_level = full`, so one of them after it gives full debug
information again:

```jolt
config release {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.cxx.release
  use preset.cxx.traceback
}
```

Only the compiles change: the links and archives are as with full debug
information. With msvc, whose PDB always holds full information,
`lines` is `full`. With `cxx.split_debug`, the line tables are split
off and compressed as full debug information is.

### Split debug information

Debug information is often much larger than the program itself. Splitting
it off lets you ship a small program and keep the debug information for a
debugger to load when it is needed. With `cxx.split_debug = true`, the
link of a shared library or executable
writes the stripped file in place of the unsplit one, under the same name,
in its `shared` or `bin` artifact, and its debug information in its
`debug` artifact, which `jolt build` leaves in
`.jolt/out/<config>/<task>/debug/`. The program runs, runs as a tool and
runs in `rule.googletest.run` as before. A static library and a task with
`cxx.debug_info = false` ignore it, with no error and no `debug` artifact,
so a configuration can set it for every task:

```jolt
config release {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.release_debug_info
  use preset.cxx.split_debug
}
```

| Target | The link | The `debug` artifact |
| --- | --- | --- |
| ELF (`os` `linux` or `none`) with gcc or clang | `-Wl,--build-id=sha1`, then objcopy `--only-keep-debug` into `<file>.debug` and `--strip-debug --add-gnu-debuglink=<file>.debug` | `<file>.debug` (`app.debug`, `libcore.so.debug`) and a copy at `.build-id/<xx>/<rest>.debug` by the build ID, as gdb's `debug-file-directory` and debuginfod look it up |
| Windows with gcc or clang (MinGW) | the same objcopy steps, without a build ID | `<file>.debug` (`app.exe.debug`, `core.dll.debug`); the import library is unchanged |
| macOS | `-Wl,-oso_prefix,.`, then `dsymutil` into `<file>.dSYM` and `strip -S`, which keeps the symbol table | the bundle `<file>.dSYM` |
| msvc | unchanged: the program names its PDB by its file name (`/PDBALTPATH:%_PDB%`) | the PDB of the executable, which is no longer in `bin`, and of a DLL |

objcopy is GNU objcopy for gcc and llvm-objcopy for clang, found as the
archiver is: in the toolchain's program directories and its drivers'
directories, also with its target as a prefix, or for a Nix toolchain on
its driver's PATH; dsymutil and strip are the macOS toolchain's. Their
contents are part of the toolchain's identity. A toolchain from a task
names them in its `export toolchain` as `objcopy`, `dsymutil` and `strip`;
a worker that runs the link resolves them in the toolchain artifact it
stages, as it does the drivers.
A build in which a task splits with a toolchain that lacks one fails
before any job runs, naming the toolchain, the program and the task.

With `cxx.compress_debug = true`, the default, the debug sections of the
`.debug` files are compressed with zstd when the toolchain's objcopy
lists zstd in its `--help`, and left uncompressed otherwise; with
`false` they are uncompressed. Uncompressed means decompressed
(`--decompress-debug-sections`): sections the linker compressed, as some
toolchains do by default, are uncompressed too. It changes neither the stripped file, a
`.dSYM` bundle nor a PDB.

An executable's or shared library's `debug` artifact also holds the
files of the `debug` artifacts of its direct dependencies (`deps.debug`),
which hold those of their own, in the same layout, so that one directory
serves a debugger for everything in `bin`;
a dependency built without `cxx.split_debug` adds nothing. No job waits
for a `debug` artifact. The same inputs give byte-identical stripped and
debug files on any machine. `cxx.split_debug` and `cxx.compress_debug`
are part of the fingerprint of the link only: turning them on relinks
without recompiling. Like the params of the previous section, they don't
reach `rule.cmake` or `rule.meson` projects.

### Windows resources

On a configuration whose `os` is `windows`, a DLL or executable gets its
icons, dialogs, version information and application manifest from
resource scripts and a few params:

```jolt
task app {
  use rule.cxx.executable
  cxx.sources      = ["main.cpp"]
  cxx.headers      = ["resource.h"]
  cxx.resources    = ["app.rc"]
  cxx.candidates   = ["app.ico"]
  cxx.version      = "2.5.1"
  cxx.version_info = { "CompanyName" = "Acme AB", "FileDescription" = "Acme app" }
  cxx.manifest     = "app.manifest"
}
```

Each script of `cxx.resources` is compiled by one `cxx.resource` job into
an object named after the script's path relative to the task's directory
with `.o` appended (gcc) or `.res` (clang and msvc):

| Toolchain | Resource compiler |
| --- | --- |
| gcc (MinGW) | `windres -O coff`, preprocessing with the toolchain's C driver |
| clang | `llvm-rc`, after the toolchain's C driver preprocessed the script |
| msvc | `rc.exe`; or `llvm-rc`, after `cl /P` preprocessed the script, when the toolchain's rc reports itself as LLVM's |

The script is preprocessed with `RC_INVOKED` defined and gets the defines
and include directories of a C compile of the task, file blocks
included, then the toolchain's include directories, so that it includes
`"resource.h"` from the task's headers and `<windows.h>` from the
toolchain. The files it references (`ICON`, `BITMAP`, `RCDATA`,
`#include`, ...) are read through `cxx.candidates` and counted by content
with the task's headers: changing an icon runs the resource job and the
link again, not the compiles. A file it references that isn't staged
fails the job with the resource compiler's error.

`cxx.version` generates a script with a `VERSIONINFO` resource:
`FILEVERSION` and `PRODUCTVERSION` from its parts (`"1.2"` is `1,2,0,0`),
`FILETYPE` `VFT_APP` or `VFT_DLL`, one string table `040904B0` (U.S.
English, Unicode) with the entries of `cxx.version_info`, sorted by key,
and `FileVersion` and `ProductVersion` set to `cxx.version` unless
`cxx.version_info` sets them. Its keys are the standard names `Comments`,
`CompanyName`, `FileDescription`, `FileVersion`, `InternalName`,
`LegalCopyright`, `LegalTrademarks`, `OriginalFilename`, `PrivateBuild`,
`ProductName`, `ProductVersion` and `SpecialBuild`; another key, or a
version that isn't one to four numbers from 0 to 65535, is an evaluation
error. A task that needs another string writes its own `VERSIONINFO` in a
script of `cxx.resources`. `cxx.version` and `cxx.version_info` are
ignored on other platforms and for static libraries, so a task sets its
version once for every platform. `cxx.manifest` adds the manifest to that
generated script, which the link then embeds as the only manifest (with
msvc `/MANIFEST:NO`).

The link of the executable or DLL links the resource objects right after
the task's objects, in `cxx.resources` order, and the generated one last;
two resources with the same type and ID fail the link with the linker's
error. The resource compiler is found as the archiver is (windres also
with the target as a prefix, `x86_64-w64-mingw32-windres`), an installed
msvc's is the `rc.exe` of its Windows SDK; a toolchain
from a task names it in its `export toolchain` as `rc`. A build in which a
task has resources and the toolchain has no resource compiler fails
before any job runs. The resource objects and programs are byte-identical
on any machine.

### Precompiled headers

A precompiled header is a header that the compiler parses once and saves
in a binary form, which the compiles then load instead of parsing the
header again. It shortens the compiles of a task whose sources all
include the same large headers.

`cxx.pch` names one header that every C++ compile of the task
force-includes (includes before the first line of the source, as with
`-include`), and `cxx.c_pch` one for its C compiles; the sources
needn't include it themselves. Each is a workspace file, or a file that
an earlier use line of the task generates.

```jolt
task core {
  use rule.cxx.library
  cxx.sources = ["src/a.cpp", "src/b.cpp"]
  cxx.headers = ["src/config.hpp"]
  cxx.pch     = "src/pch.hpp"
}
```

The header is compiled once per language by a job of its own, `cxx.pch`,
with exactly the task-scope settings a compile of that language gets:
gcc writes `pch.hpp.gch` (`-x c++-header`, or `c-header`), and each
compile gets `-include <its directory>/pch.hpp -Winvalid-pch`, so that a
`.gch` gcc can't use fails the compile with gcc's reason instead of
falling back to the header's text; clang writes `pch.hpp.pch` with
`-Xclang -fno-pch-timestamp`, and each compile gets `-include-pch`; msvc
(cl or clang-cl) compiles an otherwise empty source with `/Yc` and `/FI`
(clang-cl also with `-Xclang=-fno-pch-timestamp`) into `pch.hpp.cxx.pch` (`pch.h.c.pch` for C) and its object, each compile
gets `/Yu`, `/FI` and `/Fp`, and the object is archived or linked after
the objects of the task's sources. These options come after the
incpaths and before the flags.

A source whose file block changes `cxx.defines`, `cxx.incpaths`,
`cxx.flags`, `cxx.cflags`, `cxx.cxxflags` or `cxx.language` is compiled
without the precompiled header: it still force-includes the header, and
compiles it from its text (`-include <header>`, `/FI<header>`). A task
none of whose compiles uses it has no `cxx.pch` job. Assembly sources and
header sources get neither.

The `cxx.pch` job is a compile for the cache: its source is the header,
and its candidate headers are the task's, so editing the header or a
header it reads runs it and every compile that uses it again, while
editing a source runs only that source's compile. A compile that uses it
reads its precompiled header by the job's fingerprint, never by its
bytes, so the cache stays exact even where `.gch` files differ from
machine to machine. The task's `resources cxx.compile` apply to it unless
it sets `resources cxx.pch`. The precompiled headers are in none of the
task's artifacts, and dependent tasks never see them. `jolt generate compdb` gives
each compile the force-include of the header instead, and runs no
`cxx.pch` job. `cxx.pch = none` clears a precompiled header a preset or
configuration gave; with `cxx.modules = true`, either param is an error.

## rule.cxx.tidy

Checks each C and C++ source with clang-tidy, clang's static analyzer and
linter, one `cxx.tidy` job per
source, and fails on any diagnostic it reports: a warning, an error or a
compiler diagnostic (`clang-diagnostic-*`, such as an argument clang
doesn't accept or a missing header).

```jolt
task lib {
  cxx.sources = ["parser.cpp", "lexer.cpp"]
  cxx.std     = "c++23"
  use rule.cxx.library
  use rule.cxx.tidy
}
```

In the example, the task sets its sources and standard once, in task
scope, and both rules receive them. This works because `rule.cxx.tidy`
declares the params of `rule.cxx.library` that decide how a source is
compiled, with the same task-scope addresses: `sources`, `headers`,
`incpaths`, `defines`, `flags`, `cflags`, `cxxflags`, `candidates`,
`language`, `c_std`, `std`, `pch` and `c_pch`. So a task that also uses
`rule.cxx.library` or `rule.cxx.executable` checks its sources with the
settings they are compiled with, a file block's per-file values included.
For `pch` and `c_pch`, each job gets `-include` with the header of its
source's language, never a precompiled header. Its own param:

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `checks` | `cxx.checks` | `list<string>` | `[]` | Passed as `--checks=<joined with commas>`, which clang-tidy applies after the `.clang-tidy` files' `Checks`: `["-*", "bugprone-*"]` runs only the bugprone checks. |

| Artifact | Fields | Produced by |
| --- | --- | --- |
| `tidy` | `files` (`list<path>`): one empty file per checked source, named by its path relative to its workspace root with `.tidy` appended (`lib/parser.cpp.tidy`) | `cxx.tidy` |

- **What is checked.** C and C++ sources that are files of a workspace:
  assembly sources, header sources and sources another job generates
  (those `rule.protobuf.cxx` provides, for example) get no job; a header
  source is checked through the sources that include it. A task with no
  source to check is an error.
- **The arguments.** clang-tidy gets, after `--`, the arguments a clang
  compile of the source would get: its language, standard, defines and
  include directories (the task's, its `export headers`' and its
  dependencies'), `cxx.flags` and `cxx.cflags` or `cxx.cxxflags`, and
  `--sysroot` if the toolchain has one. Before them come the target the
  toolchain's driver reports (`--target`), `-nostdlibinc` and `-isystem`
  for each of the toolchain's system include directories, so that
  clang-tidy reads the toolchain's headers, a gcc toolchain's too. A flag
  clang doesn't accept is a diagnostic; replace it for this rule only in
  its use block.
- **Which checks.** Those of the `.clang-tidy` files clang-tidy finds for
  the source: the nearest one up to the root of the source's workspace,
  and those it inherits from (`InheritParentConfig`), never one outside
  the workspace. Without a file and without `cxx.checks`, clang-tidy's
  default checks run.
- **What is reported.** Diagnostics in the source and in the headers of
  its workspace that it includes; never those in dependency artifacts,
  the toolchain, included workspaces or generated files, whatever
  `HeaderFilterRegex` the files set. The failed job's line is followed by
  clang-tidy's output, and the build's error names the task instance, the
  source and the number of diagnostics. Jolt never applies a fix.
- **Caching.** A clean source's job is stored in the cache; its
  fingerprint covers the source, the headers it reads (as a compile's),
  the `.clang-tidy` files, the arguments and clang-tidy's identity, so
  editing a `.clang-tidy` file, changing `cxx.checks` or replacing
  clang-tidy runs the checks again. A failed job runs again in every
  build. The checks don't wait for the task's compiles.
- **Which clang-tidy.** The toolchain's only: the `clang_tidy` of its
  definition, or of a toolchain task's `export toolchain`; otherwise the
  `clang-tidy` in the directory of the C driver, and failing that the one
  on `PATH` (inside the build's Nix shell or image root). If none is
  found, the build fails before any job runs, naming the task, the
  toolchain and the places looked in. See
  [Toolchain definitions](../guide/configurations.md). In a distributed
  build, clang-tidy is chosen as the toolchain is: each worker finds the
  clang-tidy of each gcc and clang toolchain it offers in the same places
  and reports its identity with it, and the scheduler chooses the
  identity most of the workers with the build's toolchain identity
  report. The client fingerprints the checks with that identity, so it
  needs no clang-tidy itself, and they run only on workers that report it
  (and on the client only if its own clang-tidy is that one). If no such
  worker reports a clang-tidy within 60 s of the build's start, the checks
  fail, naming the job, the execution platform, the toolchain and
  clang-tidy. A toolchain from a task, a Nix shell's toolchain and one
  inside an image bring their clang-tidy with them, which the client
  identifies.
- **Errors.** An msvc toolchain, and `cxx.modules = true` in the task,
  are evaluation errors naming the task and the use line.

## rule.cxx.embed

Embeds files in a C or C++ library or program as byte arrays, so that the
program carries data such as an image or a certificate inside it and
needs no file at run time. Two jobs, which Jolt runs itself, generate the
code: `cxx.embed_header` writes `<header>.h`, which declares the arrays,
and `cxx.embed` writes `<header>.c`, which defines them, each in a
directory of its own. A later `use rule.cxx.library` or `use
rule.cxx.executable` of the task compiles the source with the task's
settings.

In this task, the use block gives the files and a prefix for their names,
and the executable's sources then include the generated `embed.h`:

```jolt
task app {
  use rule.cxx.embed { files = ["assets/logo.png", "certs/ca.pem"]  prefix = "res_" }
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
```

```cpp
#include "embed.h"
// res_assets_logo_png[], res_assets_logo_png_size, res_certs_ca_pem[], res_certs_ca_pem_size
std::span<const unsigned char> logo(res_assets_logo_png, res_assets_logo_png_size);
```

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `files` | `cxx.embed_files` | `list<path>` | required | The files to embed: workspace files, files of a direct dependency's artifact, or files a job of an earlier use line of the task produces (`t.dir / "index.html"` of `t = use rule.tree`). |
| `prefix` | `cxx.embed_prefix` | `string` | `""` | Put before each file's identifier. |
| `header` | `cxx.embed_header` | `string` | `"embed"` | The name of the header and the source, without extension and directory. |

| Provides | Value |
| --- | --- |
| `sources` | `[<header>.c]` |
| `headers` | `[<header>.h]` |
| `incpaths` | the directory that holds `<header>.h` |
| `candidates` | the copies of the files that `#embed` reads (gcc and clang) |

- **Identifiers.** A file's identifier is `prefix` followed by its path,
  with every character other than an ASCII letter or digit replaced by
  `_`: the path relative to the task's recipe directory for a workspace
  file, and relative to the artifact or output directory for a file of a
  dependency's artifact or of a job's output. `"assets/logo.png"` with
  `prefix = "res_"` gives `res_assets_logo_png` and
  `res_assets_logo_png_size`.
- **The header** declares, for each file in the order of `files`,
  `extern const unsigned char <id>[];` and `extern const size_t
  <id>_size;`, includes `<stddef.h>` and wraps the declarations in
  `extern "C"` for C++. It needs no C++ standard library: a C++ program
  reads a file as `std::span<const unsigned char>(<id>, <id>_size)`.
- **The source** defines each file's bytes exactly, without a
  terminating zero byte; an empty file is a one-byte array holding 0 with
  size 0. With gcc 15 or later and clang 19 or later it reads them with
  `#embed` of a copy of the file beside it, which the compile counts by
  content; with an older gcc or clang, a toolchain from a task (whose
  version isn't known) and msvc, as a literal byte array. It compiles
  without a warning under every `cxx.warnings` and `cxx.c_std`.
- **Without a result** the provided values reach the task's later use
  lines. **With a result** (`e = use rule.cxx.embed { ... }`) they reach
  only the use lines that read them (`use rule.cxx.library { use e }`).
  A dependent task that includes the header needs its directory in the
  task's export: `export headers { incpaths += e.incpaths }`.
- **Caching.** The `cxx.embed` job's fingerprint covers the files'
  contents and identifiers, `prefix`, `header` and the toolchain's kind
  and version. The `cxx.embed_header` job reads no embedded file: its
  fingerprint covers only the identifiers, in their order, and `header`.
  Editing an embedded file runs the `cxx.embed` job, the compile of the
  source and the link again; the header's job and the compiles that only
  include the header come from the cache.
- **Errors.** At the use line, naming the task: an empty `files`; two
  files with the same identifier, or one's `<id>_size` equal to
  another's `<id>`; an identifier that starts with a digit or is a C or
  C++ keyword (set `prefix`); a `header` that isn't a file name without a
  directory; two uses in one task with the same `header`; a workspace
  file that doesn't exist. A file of a job's output that the job didn't
  produce fails the `cxx.embed` job, naming the file.

## rule.cxx.config

Writes a configuration header, the `config.h` that a project's sources
include to learn what the platform has and how the project is configured,
from values the recipe names. One `cxx.config` job writes the header;
Jolt performs it itself, with no command, host program or toolchain, so
it works in every configuration. It either writes the whole header, or
fills the `config.h.in` that a project already has for Meson or for
autoconf. Guide: [C and C++](../guide/cxx.md#a-configuration-header).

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

| Param | Type | Default | Meaning |
| --- | --- | --- | --- |
| `output` | `string` | `"config.h"` | The header's path in the job's output: relative, without a `..` part. `"calc/config.h"` is included as `"calc/config.h"`. |
| `defines` | `map<string, bool>` | `{}` | `true` gives `#define <name>`, `false` gives `#undef <name>`. |
| `defines01` | `map<string, bool>` | `{}` | `true` gives `#define <name> 1`, `false` gives `#define <name> 0`. |
| `values` | `map<string, string>` | `{}` | `#define <name> <value>`, the value as it is; an empty value gives `#define <name>`. |
| `strings` | `map<string, string>` | `{}` | `#define <name> "<value>"`, the value as a C string literal: `\` before each backslash and double quote, `\n` for a newline. |
| `template` | `path?` | `none` | A `config.h.in` to fill: a workspace file, a file of a direct dependency's artifact, or a file a job of an earlier use line of the task produces. Without one, the header is written whole. |
| `template_format` | `enum { meson, autoheader }` | `meson` | How the template is written. Set only with `template`. |

These params have **no task-scope address**: they are set in the rule's
use block only. The rule is of the family `cxx`, where `cxx.defines` is
the list of defines of the task's compiles; it stays that, and neither
it nor any other task-scope value reaches `rule.cxx.config`.

Each entry of the four maps names one macro. A name is a C identifier,
and is in one of the maps only.

**Without a template** the header holds a comment, `#pragma once` and one
line per entry, sorted by name in byte order (upper case before `_`
before lower case), so that the same entries give the same bytes on
every machine. The task above writes:

```c
/* Generated by Jolt (rule.cxx.config). Do not edit. */

#pragma once

#define CALC_VERSION "1.2.3"
#define HAVE_THREADS 1
#define HAVE_UNISTD_H
#undef HAVE_WINDOWS_H
#define SIZEOF_LONG 8
```

**With a Meson template** (`template_format = meson`, the default), the
job fills a file written for Meson's `configure_file`:

- A line `#mesondefine <name>` is replaced by the name's line of the
  table above, or by `/* undef <name> */` when no param has the name.
  Spaces and tabs may come before the `#`, after it and around the name.
- `@<name>@` in any other line is replaced by the name's value: the
  value of `values` or `strings` as it is (a string without its quotes),
  and `1` or `0` for `defines01`. A name of `defines` has no value: it is
  an error there.
- As in Meson, `\@<name>\@` gives `@<name>@` unreplaced, an `@<name>@`
  right after a `\` is kept, and each pair of `\` before an `@` gives one
  `\`.
- Every other byte is copied as it is, line endings too; a replaced
  `#mesondefine` line ends in `\n`.

**With an autoheader template** (`template_format = autoheader`), the job
fills a `config.h.in` that autoheader wrote for a configure script, as
the script's `config.status` does:

- A line `#undef <name>` is replaced by the name's line of the table, or
  by `/* #undef <name> */` when no param has the name or `defines` has it
  as `false`. Spaces and tabs may come before the `#`, after it and after
  the name.
- Every other line is copied as it is.

**Errors when the task is evaluated**, each naming the task, the name and
where the use block writes it: a name that isn't a C identifier; a name
in two of the four maps; an `output` that is empty, absolute, holds a
`..` part or names a directory; an entry of `values` whose value holds a
newline; `template_format` set without `template`.

**Errors of the job**, which then writes no header, each naming the
template, and the line for the first two:

- an `@<name>@` whose name no param has:
  `config.h.in:12: no value for CALC_NAME` (Meson replaces it by
  nothing);
- an `@<name>@` whose name is in `defines`;
- an entry whose name the template never uses:
  `config.h.in: no line uses SIZEOF_LONG, an entry of values`. A define
  that the sources wait for is then not lost silently, as autoheader
  refuses to lose one.

| Provides | Value |
| --- | --- |
| `file` | The header. |
| `headers` | `[the header]` |
| `incpaths` | The directory of the job's output that `output` is relative to. |

- **With a result** (`cfg = use rule.cxx.config { ... }`),
  `use rule.cxx.library { use cfg }` adds the directory to the compiles'
  include directories and the header to the task's headers, so the
  compiles may read it and wait for its job. **Without a result** the
  values are added to `cxx.headers` and `cxx.incpaths` for the task's
  later use lines, which is why the rule comes before the rule that
  compiles.
- **Dependent tasks.** The header is among the files of the library's
  `headers` artifact. A task that requires this one and includes the
  header, directly or through a public header, also needs its directory:
  `export headers { incpaths += cfg.incpaths }`.
- **Caching.** The job is named `<instance> cxx.config <output>`. Its
  fingerprint covers `output`, every entry, the template format and the
  template (its content and executable flag, or its producer and path),
  and not the configuration: the same values are one cache entry, and
  one header, in every configuration.

## rule.cmake

Builds and installs a CMake project, such as a third-party library, and
publishes what it installs as artifacts that C and C++ tasks link like
any library's. Guide: [CMake projects](../guide/cmake.md).

`cmake.opaque` chooses between two ways of running the project's build:

- `false` (the default): Jolt runs the project's build steps as jobs of
  its own. A `cmake.configure` job runs cmake, which generates a Ninja
  build file. A `cmake.import` job reads that file. Each build step in it,
  such as one compile or one link, is called an edge, and becomes one
  `cmake.edge` job, for the edges that the build needs. A `cmake.install`
  job installs the result. Each edge is cached and scheduled on its own,
  so changing one source of the project reruns only the edges that depend
  on it.
- `true`: one opaque `cmake` job that configures, builds and installs,
  whose parts Jolt can't see or cache.

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `opaque` | `cmake.opaque` | `bool` | `false` | One job per Ninja edge (`false`), or one opaque `cmake` job (`true`). |
| `srcdir` | `cmake.srcdir` | `path` | `"."` (the recipe's directory) | The directory with the top-level `CMakeLists.txt`: in the workspace, or in a direct dependency's artifact (`protobuf_src.download.dir`). |
| `options` | `cmake.options` | `list<string>` | `[]` | Cache entries, `NAME=VALUE` or `NAME:TYPE=VALUE`, passed last. |
| `build_type` | `cmake.build_type` | `enum { Debug, Release, RelWithDebInfo, MinSizeRel }` | `Release` | `CMAKE_BUILD_TYPE`. |
| `generator` | `cmake.generator` | `string` in `Ninja`, `Unix Makefiles` | `Ninja` | The CMake generator. Only with `cmake.opaque = true`: with `false`, anything but `Ninja` is an error. |
| `targets` | `cmake.targets` | `list<string>` | `[]` (the default target) | The targets to build. |
| `shared` | `cmake.shared` | `bool` | `false` | `BUILD_SHARED_LIBS`, and whether `cmake.libs` are shared libraries. |
| `libs` | `cmake.libs` | `list<string>` | `[]` | The libraries the project installs, by `-l` name. |
| `pkgconfig` | `cmake.pkgconfig` | `list<string>` | `[]` | pkg-config modules the project installs that name its libraries, in place of `cmake.libs` (see below). Not with `cmake.libs` or `cmake.shared = true`. |
| `programs` | `cmake.programs` | `list<string>` | `[]` | The programs the project installs in `bin`, named without the `.exe` they have on Windows. |

With `cmake.opaque = true`, the `cmake` job asks for 4 CPUs
(`resources cmake { cpus = ... }` in the task changes that). With
`cmake.opaque = false`, each `cmake.edge` job runs one command.
The project's custom commands may run the host programs that the task
grants with `use host.<name>` in its use block, as
`use rule.cmake { use host.python3 }`, in either mode.

The artifacts are the same in both modes, produced by the `cmake` job or
the `cmake.install` job:

| Artifact | Fields | When |
| --- | --- | --- |
| `cmake` | `prefix`: `install/` | always; transitive |
| `headers` | `incpaths = [install/include]`, `defines = []`; a task's `export headers` adds to them | always; transitive |
| `archive` | `files`: `install/lib/lib<name>.a` for each of `cmake.libs`, in order, or, with `cmake.pkgconfig`, `jolt-pkgconfig.libs` (below); `libs = []` | `cmake.shared = false`; transitive |
| `shared` | `files`: `lib<name>.so` for each of `cmake.libs`, copied to the top of the artifact; `runtime`: those of its shared dependencies | `cmake.shared = true` |
| `bin` | `program`: `install/bin/<first of cmake.programs>`; `programs`: a map from each name to `install/bin/<name>`; `files`: each `install/bin/<name>` | `cmake.programs` isn't empty |

It also provides `install`, the job's `install/` directory, as a result:
with `r = use rule.cmake`, `r.install / "include/eigen3"` names a directory
of the installed tree ([path operator](../language/types.md#the-path-operator)).
Without an assigned result, it is `cmake.install` for the task's later use
lines.

A project that installs many libraries, which must be linked in a
particular order, usually also installs pkg-config modules (`.pc` files)
that say which libraries to link and in what order. With
`cmake.pkgconfig`, you name those modules instead of listing the libraries
in `cmake.libs`, and the task's libraries and their link order come from
them:

- After the install step, the `cmake` or `cmake.install` job resolves the
  modules together as `pkg-config --static --libs` would, with Jolt's own
  pkg-config.
- It looks for modules in the task's own `install/lib/pkgconfig` and
  `install/share/pkgconfig` first, then in those of its `rule.cmake` and
  `rule.meson` dependencies and the modules of its system libraries, so
  that `Requires` and `Requires.private` are followed across
  dependencies.
- Of the `-l` names the resolution gives, in its order, a library in the
  task's own `install/` is one of the task's libraries; one in a
  dependency's install tree is left to that dependency's artifact; any
  other, such as `pthread`, is linked by its `-l` name after them, with
  the task's other link flags.
- The job writes the list to the file `jolt-pkgconfig.libs`, which the
  `archive` artifact names. A link that reads it links those libraries in
  its place, expanding the file when it runs. So `jolt inspect` shows
  `jolt-pkgconfig.libs` as the archive's file, not the libraries it lists.
- A module it doesn't find fails the job, naming the module.
- `cmake.pkgconfig` with `cmake.shared = true` is an evaluation error: set
  `cmake.libs` for shared libraries.

## rule.cmake.test

Runs the tests a CMake project declares with `add_test`, against the build
of the task's earlier `use rule.cmake` line, which must be in the default
mode (`cmake.opaque = false`); without such a line, or with
`cmake.opaque = true`, the task is an evaluation error naming it. Guide:
[CMake projects](../guide/cmake.md#running-the-projects-tests).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `test_per_test` | `cmake.test_per_test` | `bool` | `true` | One job per test (`true`), or one `cmake.test_all` job that runs ctest (`false`). |
| `test_regex` | `cmake.test_regex` | `string` | `""` | ctest's `-R`: the tests whose names match. |
| `test_exclude_regex` | `cmake.test_exclude_regex` | `string` | `""` | ctest's `-E`. |
| `test_labels` | `cmake.test_labels` | `string` | `""` | ctest's `-L`: the tests with a matching label. |
| `test_exclude_labels` | `cmake.test_exclude_labels` | `string` | `""` | ctest's `-LE`. |
| `test_data` | `cmake.test_data` | `list<path>` | `[]` (all of `cmake.srcdir`) | The files and directories below `cmake.srcdir` the tests may read. |
| `test_build_files` | `cmake.test_build_files` | `list<string>` | `[]` | Other files of the build directory the tests read, relative to it. |

By default a `cmake.test_list` job lists the tests with
`ctest --show-only=json-v1` and the filters, and creates one `cmake.test`
job per enabled test, named `<instance> cmake.test <test>`. Each runs its
test's command as ctest would: with its `WORKING_DIRECTORY` (default the
build directory), `ENVIRONMENT`, `ENVIRONMENT_MODIFICATION`, its result
judged by `PASS_REGULAR_EXPRESSION`, `FAIL_REGULAR_EXPRESSION`,
`SKIP_REGULAR_EXPRESSION`, `SKIP_RETURN_CODE` and `WILL_FAIL`. Its
`TIMEOUT` is the job's time limit and `PROCESSORS` its CPUs. The setup
tests of the fixtures it requires run before it in the same job, and their
cleanup tests after it. `RUN_SERIAL` and `RESOURCE_LOCK` keep tests of the
task from running at the same time on one machine. A test job reads its
program, what the program links, the files the command names and
`test_data`: only those are staged, and only a change to them runs the test
again. A `DISABLED` test gets no job, and is a skipped test case in the
report. A test whose command is outside the build directory, `/bin/sh` and
the granted host programs, or whose program the build doesn't make, fails
its job, naming the test and the path.

With `cmake.test_per_test = false`, one `cmake.test_all` job, 4 CPUs by
default, runs `ctest -j <cpus> --output-junit` with the filters.

A `cmake.test_report` job merges the reports into `<task>.xml`, the
`report` artifact (requesting the task runs its tests), and the session
artifact `junit`. The test jobs keep going after a failed test; the build
fails, naming the task and each failed test.

## rule.cmake.template

Expands templates written for CMake's `configure_file(... @ONLY)`, such
as a project's `config.h.in`, without running cmake. Use it to build a
CMake project's sources with `rule.cxx.library` instead of `rule.cmake`
when all that the project needs of CMake is a generated header. Jolt
performs one `cmake.template` job per template itself, with no command,
host program or toolchain, so it works in every configuration, also with
msvc, and with or without rule.cmake. Guide:
[CMake projects](../guide/cmake.md#generating-headers-from-confighin).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `templates` | `cmake.templates` | `list<path>` | `[]` | The templates: workspace files, files of a direct dependency's artifact, or files a job of the task produces. At least one. |
| `values` | `cmake.values` | `map<string, string>` | `{}` | The value of each name the templates use. A key is one or more of `A-Z a-z 0-9 _ / . + -`. |
| `template_dir` | `cmake.template_dir` | `string` | `""` | The directory below the job's output for the expanded files: a relative path with `/`, without empty, `.` or `..` parts. |

A template's expanded file is its name without the last suffix `.in`, or
else `.cmake` (`config.h.in` and `config.h.cmake` give `config.h`,
`FooConfig.cmake.in` gives `FooConfig.cmake`), at
`<template_dir>/<name>` in the job's output; its job is named
`<instance> cmake.template <template_dir>/<name>`. A template whose name
ends in neither, and two templates that give the same file, are
evaluation errors. The expansion is configure_file's:

- `@NAME@` is replaced by the value of `NAME`, as it is.
  `${NAME}`, `$ENV{NAME}`, `$CACHE{NAME}`, backslashes and an `@` that
  starts no reference stay.
- `#cmakedefine NAME ...` becomes `#define NAME ...` when the value is
  true, and `/* #undef NAME */` when it is false or `NAME` has no value.
- `#cmakedefine01 NAME` becomes `#define NAME 1` or `#define NAME 0`.
- As in CMake, the name may be empty (`#cmakedefine` followed by spaces
  and no name character): an empty name has no value.
- A value is false when it is empty, `0`, `N`, `NO`, `OFF`, `FALSE` or
  `IGNORE` in any case, `NOTFOUND`, or ends in `-NOTFOUND`; anything else,
  `0.0` included, is true.
- Lines are written with `\n`, the last one too, without a `\r` before
  it; other bytes are copied as they are, a NUL byte too (where CMake
  cuts short a line that holds one and `@`, `$` or `\`). The expanded
  file has the template's executable flag.

Unlike CMake, an `@NAME@` whose name has no entry in `values` fails the
job, naming each reference by the template's line:
`config.h.in:12: no value for CALC_VERSION`. A job's fingerprint covers
the template's content and executable flag (or its producer and path),
the values and the output path, not the configuration: the same template
and values are one cache entry in every configuration.

| Provides | Value |
| --- | --- |
| `files` | Every expanded file, in the order of `templates`. |
| `headers` | Those with a header extension (`.h`, `.hh`, `.hpp`, `.hxx`, `.h++`, `.inl`, `.ipp`, `.tpp`). |
| `sources` | Those with an extension rule.cxx.library compiles (`.c`, `.cc`, `.cpp`, `.cxx`, `.c++`, `.S`, `.s`). |
| `incpaths` | The output directory of each job. |

An assigned use passes them on as fields of its result,
`cfg = use rule.cmake.template { ... }`; an unassigned one as
`cmake.files`, `cmake.headers`, `cmake.sources` and `cmake.incpaths`,
which no other builtin rule reads. The rule exports no artifact.

## rule.meson

Builds and installs a Meson project, the way [rule.cmake](#rulecmake)
builds a CMake project: the params, modes and artifacts correspond. Guide:
[Meson projects](../guide/meson.md). `meson.opaque` chooses the jobs:

- `false` (the default): a `meson.configure` job, a `meson.import` job,
  one `meson.edge` job per edge of the project's Ninja graph that the
  build needs, and a `meson.install` job.
- `true`: one opaque `meson` job that configures, builds and installs.

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `opaque` | `meson.opaque` | `bool` | `false` | One job per Ninja edge (`false`), or one opaque `meson` job (`true`). |
| `srcdir` | `meson.srcdir` | `path` | `"."` (the recipe's directory) | The directory with the top-level `meson.build`: in the workspace, or in a direct dependency's artifact. |
| `options` | `meson.options` | `list<string>` | `[]` | Meson options, `NAME=VALUE`, passed as `-D<entry>`; one that names a setting of the rule replaces it. |
| `buildtype` | `meson.buildtype` | `enum { plain, debug, debugoptimized, release, minsize }` | `release` | Meson's `buildtype`. |
| `targets` | `meson.targets` | `list<string>` | `[]` (the default targets) | The targets to build. |
| `shared` | `meson.shared` | `bool` | `false` | `default_library=shared` or `static`, and whether `meson.libs` are shared libraries. |
| `libs` | `meson.libs` | `list<string>` | `[]` | The libraries the project installs, by `-l` name. |
| `pkgconfig` | `meson.pkgconfig` | `list<string>` | `[]` | pkg-config modules the project installs that name its libraries, in place of `meson.libs`, as for [rule.cmake](#rulecmake). Not with `meson.libs` or `meson.shared = true`. |
| `programs` | `meson.programs` | `list<string>` | `[]` | The programs the project installs in `bin`, named without the `.exe` they have on Windows. |

With `meson.opaque = true`, the `meson` job asks for 4 CPUs
(`resources meson { cpus = ... }` in the task changes that).
The project's custom targets and generators may run the host programs
that the task grants with `use host.<name>` in its use block, as
`use rule.meson { use host.python3 }`.

| Artifact | Fields | When |
| --- | --- | --- |
| `meson` | `prefix`: `install/` | always; transitive |
| `headers` | `incpaths`: `install/include/`; `defines = []` | always; transitive |
| `archive` | `files`: `install/lib/lib<name>.a` for each of `meson.libs`, in order, or, with `meson.pkgconfig`, `jolt-pkgconfig.libs`, as for rule.cmake; `libs = []` | `meson.shared = false`; transitive |
| `shared` | `files`: `lib<name>.so` for each of `meson.libs`, copied to the top of the artifact; `runtime`: those of its shared dependencies | `meson.shared = true` |
| `bin` | `program`: `install/bin/<first of meson.programs>`; `programs`: a map from each name to `install/bin/<name>`; `files`: each `install/bin/<name>` | `meson.programs` isn't empty |

It also provides `install`, the job's `install/` directory, as a result:
with `r = use rule.meson`, `r.install / "include/eigen3"` names a directory
of the installed tree ([path operator](../language/types.md#the-path-operator)).
Without an assigned result, it is `meson.install` for the task's later use
lines.

## rule.meson.test

Runs the tests a Meson project declares with `test()`, against the build
of the task's earlier `use rule.meson` line, which must be in the default
mode (`meson.opaque = false`), as [rule.cmake.test](#rulecmaketest) does
for CMake. Benchmarks never run. Guide:
[Meson projects](../guide/meson.md#running-the-projects-tests).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `test_per_test` | `meson.test_per_test` | `bool` | `true` | One job per test (`true`), or one `meson.test_all` job that runs `meson test` (`false`). |
| `test_suites` | `meson.test_suites` | `list<string>` | `[]` (all) | The suites whose tests run, as `meson test --suite`. |
| `test_exclude_suites` | `meson.test_exclude_suites` | `list<string>` | `[]` | As `meson test --no-suite`. |
| `test_timeout_multiplier` | `meson.test_timeout_multiplier` | `int`, at least 1 | `1` | Multiplies each test's `timeout`. |
| `test_data` | `meson.test_data` | `list<path>` | `[]` (all of `meson.srcdir`) | The files and directories below `meson.srcdir` the tests may read. |
| `test_build_files` | `meson.test_build_files` | `list<string>` | `[]` | Other files of the build directory the tests read, relative to it. |

By default a `meson.test_list` job lists the tests with
`meson introspect --tests` and creates one `meson.test` job per test the
suites select, named `<instance> meson.test <test>` (a name that two tests
share takes the suite first). Each runs as `meson test` would: with its
`env`, `workdir`, `args`, its result judged by its `protocol` (`exitcode`,
or `tap`, where a `not ok` line fails it), exit status 77 a skip and 99 an
error, and `should_fail`. Its `timeout` times the multiplier is the job's
time limit; a test with `is_parallel : false` runs alone among the task's
test jobs on one machine. What a test job reads is as for rule.cmake.test.

With `meson.test_per_test = false`, one `meson.test_all` job, 4 CPUs by
default, runs `meson test --no-rebuild` and takes its JUnit report.

A `meson.test_report` job merges the reports into `<task>.xml`, the
`report` artifact, and the session artifact `junit`.

## rule.ninja

Builds a Ninja build file that rule.cmake and rule.meson don't generate: a
`build.ninja` written by hand, or one another job writes. Guide:
[Ninja build files](../guide/ninja.md). An edge is one build step of the
file: a command with its inputs and outputs. `ninja.opaque` chooses the
jobs:

- `false` (the default): a `ninja.import` job, which runs no command, and
  one `ninja.edge` job per edge that the targets need, shown by the edge's
  first output (`hello@linux-amd64-gcc ninja.edge main.o`).
- `true`: one `ninja` job that runs `ninja -C <build directory> -f <file>
  -j ${cpus} <targets>` on 4 CPUs (`resources ninja { cpus = ... }` in the
  task changes that).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `opaque` | `ninja.opaque` | `bool` | `false` | One job per edge (`false`), or one `ninja` job (`true`). |
| `file` | `ninja.file` | `path` | `"build.ninja"` (in the recipe's directory) | The Ninja build file: a workspace file, an output of another job of the task, or a file of a direct dependency's artifact. Its directory is the build directory. |
| `targets` | `ninja.targets` | `list<string>` | `[]` (Ninja's default targets) | The targets to build. |
| `env` | `ninja.env` | `map<string, string>` | `{}` | Variables added to every job's environment. |

The build directory's files that no edge outputs are the source files,
read from where the build directory is; the edges write their outputs
below the build directory in their own output directories, never into the
workspace. Commands find the configuration's toolchain (`cc`, `c++`,
`gcc`, `ar`...) and the host programs the task grants with
`use rule.ninja { use host.python3 }` on `PATH`; `CC`, `CXX` and `AR` are
the toolchain's.

Jobs see the workspace or artifact that holds the build directory
below `/jolt/ninja`, so that `../` paths name the same files there.

The import checks the file before any edge runs. It fails, naming the
edge's first output, for:

- an output over a source file or outside the build directory;
- an input that doesn't exist and that no edge outputs;
- an absolute path that isn't below the build directory, a workspace, a
  dependency's staged artifact (`/jolt/deps/...`, read from that
  artifact), the toolchain, a granted host program or `/bin/sh`;
- a `../` path that leaves the workspace or artifact the build directory
  is in;
- an edge with `dyndep`;
- a target that isn't in the file (with `ninja.opaque = true`, evaluation
  fails instead for a workspace file).

An edge with `deps = gcc` and a `depfile`, or with `deps = msvc`, is
fingerprinted as a compile: a change to any header it read, below the
build directory, through `../` or in a dependency's artifact, reruns only
the compiles that read it.

| Artifact | Fields | When |
| --- | --- | --- |
| `files` | `files`: the outputs of the targets (a phony target standing for the outputs it leads to), each once, below `build/` | always |

It also provides `out`, the build directory's outputs, as a result: with
`r = use rule.ninja`, `export bin { program = r.out / "hello" }` exports a
typed artifact.

## rule.autotools

Configures, builds and installs a project with a `configure` script and
makefiles, such as those autoconf and automake generate. Guide:
[Autotools projects](../guide/autotools.md). Two jobs: an
`autotools.configure` job, which runs `autoreconf -fi` if `srcdir` has no
`configure` but a `configure.ac`, then `./configure`, and whose artifact
is the configured tree; and an `autotools.build` job, which runs
`make -j<cpus>` and `make install DESTDIR=<out>/install` in a copy of it.

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `srcdir` | `autotools.srcdir` | `path` | `"."` (the recipe's directory) | The directory with `configure` or `configure.ac`: in the workspace, in a direct dependency's artifact, or produced by a job of the same task. |
| `args` | `autotools.args` | `list<string>` | `[]` | Further arguments of `configure`, after the rule's own. |
| `cflags` | `autotools.cflags` | `list<string>` | `[]` | Added to `CFLAGS`. |
| `cxxflags` | `autotools.cxxflags` | `list<string>` | `[]` | Added to `CXXFLAGS`. |
| `ldflags` | `autotools.ldflags` | `list<string>` | `[]` | Added to `LDFLAGS`. |
| `shared` | `autotools.shared` | `bool` | `false` | `--enable-shared --disable-static` or `--enable-static --disable-shared`, and whether `autotools.libs` are shared libraries. |
| `libs` | `autotools.libs` | `list<string>` | `[]` | The libraries the project installs, by `-l` name. |
| `pkgconfig` | `autotools.pkgconfig` | `list<string>` | `[]` | pkg-config modules the project installs that name its libraries, in place of `autotools.libs`, as for [rule.cmake](#rulecmake). Not with `autotools.libs` or `autotools.shared = true`. |
| `programs` | `autotools.programs` | `list<string>` | `[]` | The programs the project installs in `bin`, named without the `.exe` they have on Windows. |

`configure` gets, in order: `--prefix=/`; `--host=<the toolchain's
target>` when the configuration cross-compiles; `--enable-static
--disable-shared` or `--enable-shared --disable-static`; `CC`, `CXX`,
`AR`, `RANLIB`, `CPPFLAGS`, `CFLAGS`, `CXXFLAGS`, `LDFLAGS` and
`PKG_CONFIG` as `VAR=value` arguments; then `autotools.args`. The
`autotools.build` job asks for 4 CPUs and the configure job for 1
(`resources autotools.build { cpus = ... }` changes that).

A job may run only the programs it has been granted, and the rule grants
the ones an autotools build always needs:

- `make` is a builtin host program.
- `/bin/sh` and the utilities that configure scripts and makefiles run
  (`sed`, `grep`, `awk`, `cp`, `install` and others, see the guide) need
  no grant.
- `autoreconf`, `autoconf`, `autoheader`, `autom4te`, `aclocal`,
  `automake`, `libtoolize` and `m4`, and the configuration's
  [perl toolchain](../guide/perl.md), are used only when the configure job
  runs `autoreconf`.
- Other programs need `use host.<name>` in the use block.

A configuration whose toolchain is msvc, or that names none, is an
evaluation error.

| Artifact | Fields | When |
| --- | --- | --- |
| `autotools` | `prefix`: `install/` | always; transitive |
| `headers` | `incpaths`: `install/include/`; `defines = []` | always; transitive |
| `archive` | `files`: `install/lib/lib<name>.a` for each of `autotools.libs`, in order, or, with `autotools.pkgconfig`, `jolt-pkgconfig.libs`, as for rule.cmake; `libs = []` | `autotools.shared = false`; transitive |
| `shared` | `files`: `lib<name>.so` for each of `autotools.libs`, copied to the top of the artifact (the file its soname names is copied there too); `runtime`: those of its shared dependencies | `autotools.shared = true` |
| `bin` | `program`: `install/bin/<first of autotools.programs>`; `programs`: a map from each name to `install/bin/<name>`; `files`: each `install/bin/<name>` | `autotools.programs` isn't empty |

It also provides `install`, the build job's `install/` directory, as a
result; without an assigned result, it is `autotools.install` for the
task's later use lines.

## rule.http.get and rule.http.post

Download one file with one `http` job, check its SHA-256 and optionally
unpack it: `rule.http.get` with a GET request, `rule.http.post` with a
POST request and a body. A job's sandbox has no network, so Jolt performs
the request itself, and the required `sha256` makes the result the same
for every build. Guide: [Downloads](../guide/downloads.md).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `url` | `http.url` | `string` | required | An absolute `http://` or `https://` URL. |
| `sha256` | `http.sha256` | `string` | required | The SHA-256 of the response body, 64 lower-case hex characters. |
| `headers` | `http.headers` | `map<string, string>` | `{}` | Request headers. No credential headers. |
| `body` | `http.body` | `string` | `""` | The request body. `rule.http.post` only. |
| `redirect` | `http.redirect` | `enum { follow, error }` | `follow` | Follow up to 10 redirects, or fail on one. |
| `extract` | `http.extract` | `bool` | `true` | Unpack the file: a tar archive (`.tar`, `.tar.gz`, `.tgz`, `.tar.xz`, `.txz`, `.tar.bz2`, `.tbz2`, `.tbz`, `.tar.zst`, `.tzst`, `.tar.lz4`) or `.zip` into `tree/`; a single `.gz`, `.xz`, `.bz2`, `.zst` or `.lz4` file to `tree/<name without the extension>`. |
| `strip` | `http.strip` | `int` | `0` | Leading path parts to drop from each archive entry. |
| `filename` | `http.filename` | `string` | the last segment of the URL's path, without its query | The name the file is stored and recognized under. |

| Artifact | Fields | Transitive |
| --- | --- | --- |
| `download` | with `http.extract = true`: `dir = tree/`; with `false`: `dir = file/`, `file = file/<filename>` | no |

They also provide `dir` (and, with `http.extract = false`, `file`), the
same paths, as a result for the later use lines of the task
(`src = use rule.http.get { ... }`, then `srcdir = src.dir`).

## rule.http.put

Upload files a build produced to a web server, such as a release archive
to a file server, with one `http.put` job per file of `files`. Each job is
a PUT request that Jolt sends itself, with the file's content as its body
(`Content-Type: application/octet-stream` unless `headers` names one).

- A `url` that ends with `/` is a directory: each file goes to `url`
  followed by its file name, percent-encoded. Any other `url` is the
  target of the one file of `files`.
- An upload is an action, not a result to reuse, so an `http.put` job is
  never looked up in a cache and publishes nothing. It runs in every build
  that requests the task, after the jobs that produce its files, even when
  those were found in the cache.

Its line names the URL and the status code:

```
succeeded release.upload http.put app-1.0.tar.gz https://files.example/app/1.0/app-1.0.tar.gz 201 (1.2 s)
```

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `files` | `http.files` | `list<path>` | required | The files to upload: files of direct dependencies' artifacts, outputs of the task's earlier use lines, or workspace files. No two with the same file name. |
| `url` | `http.url` | `string` | required | An absolute `http://` or `https://` URL without user information; it must end with `/` for more than one file. |
| `headers` | `http.headers` | `map<string, string>` | `{}` | Request headers. No `Authorization`, `Proxy-Authorization` or `Cookie`. |
| `secret` | `http.secret` | `string` | `""` | The name of a secret (an identifier in lower case) that authenticates the requests. |
| `auth` | `http.auth` | `enum { bearer, basic, token }` | `bearer` | How the secret is sent: `Authorization: Bearer <value>`, `Authorization: Basic` with `username` and the value, or `Authorization: <value>`. |
| `username` | `http.username` | `string` | `""` | The user name for `auth = basic`, which also needs `secret`. |
| `status` | `http.status` | `list<int>` | `[200, 201, 204]` | The status codes, 100 to 599, that count as success. A redirect isn't followed. |
| `retries` | `http.retries` | `int` | `3` | How often, 0 to 10, a connection or TLS failure, 60 s without data, or a status of 429 or 5xx that isn't in `status` is retried, after 1, 4 and 10 s, then 10 s. |

A secret is a credential that is kept out of recipes: the recipe gives
only its name. The secret's value comes from the machine that runs the
job, as for `use caps.secret.<name>`
([The sandbox](../rules/sandbox.md#capabilities)): the environment
variable `JOLT_SECRET_<NAME>` or the file `<name>` of the machine's
`secrets_dir`. The param is the grant: the task needs no
`use caps.secret` line. A build whose client lacks the secret fails before
any job runs. The value never appears in Jolt's output, logs, fingerprints
or `jolt inspect`; in an error, such as a 401 or 403 response's body, it is
replaced by `****`.

The rules of the family `http` share their task-scope values: `http.url`
would reach both a download and an upload. A task that also uses
`rule.http.get` therefore sets `url` and `headers` in each use block.

This task uploads the files of the `dist` artifact of the task `app.pkg`.
Here that is an artifact with a `files` field that `app.pkg` exports
itself; the `dist` artifact of [rule.archive](#rulearchive) has the one
field `file`, which you would pass as `[app.pkg.dist.file]`:

```
task release.upload {
  requires = [app.pkg]
  use rule.http.put {
    files  = app.pkg.dist.files
    url    = "https://files.example/app/1.0/"
    secret = "files_token"
  }
}
```

It exports no artifact. In a remote build (`--remote`), its jobs run on a
worker that offers the secret, which sends the requests with its own
value, and the client needs no secret; the client's line names the URL and
the status as above. The jobs of a task with `local = true` run on the
client. The requests go through the proxy of `HTTPS_PROXY` (or
`HTTP_PROXY` for an `http://` URL) of the client's or worker's
environment, unless `NO_PROXY` names the host, as a download's do
([downloads](../guide/downloads.md#where-the-request-is-sent-from)).

## rule.github.release

Publish a GitHub release with assets a build produced, with one
`github.release` job, which Jolt performs itself through GitHub's REST API
(`Accept: application/vnd.github+json`, `X-GitHub-Api-Version:
2022-11-28`, `Authorization: Bearer` with the token). The job looks for the
release whose tag is `tag` among the repository's releases, drafts
included; if there is none, it creates one with `tag`, `target`, `name`,
`notes`, `draft` and `prerelease`. An existing release is used as it is:
its name, notes, draft and prerelease aren't changed. It then attaches each
file of `assets`, in the order of the list, under its file name:

- an asset the release doesn't have is uploaded;
- one it has whose digest, as GitHub reports it (`sha256:<hex>`), equals
  the file's SHA-256 is kept, so that repeating a successful build uploads
  nothing;
- one whose digest differs, or that has none, is deleted and uploaded
  again with `replace = true`; with `replace = false` the job fails, naming
  the asset and the release, before it uploads anything.

Assets the release has that `assets` doesn't name are kept. Like
`http.put`, a `github.release` job is never looked up in a cache and
publishes nothing: it runs in every build that requests the task, after
the jobs that produce its assets. Its line names the repository and tag,
the release's page and the numbers of assets uploaded, replaced and kept:

```
succeeded release.github github.release acme/app v1.0 https://github.com/acme/app/releases/tag/v1.0 2 uploaded, 0 replaced, 0 kept (2.4 s)
```

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `repo` | `github.repo` | `string` | required | The repository, as `<owner>/<name>`. |
| `tag` | `github.tag` | `string` | required | The release's tag; not empty. |
| `name` | `github.name` | `string` | `tag` | The title of a release the job creates. |
| `notes` | `github.notes` | `string` | `""` | The description of a release the job creates. |
| `target` | `github.target` | `string` | `""` | The branch or commit GitHub creates the tag from when it doesn't exist; the repository's default branch when empty. |
| `draft` | `github.draft` | `bool` | `false` | Whether a release the job creates is a draft. |
| `prerelease` | `github.prerelease` | `bool` | `false` | Whether a release the job creates is a prerelease. |
| `assets` | `github.assets` | `list<path>` | `[]` | The files to attach: files of direct dependencies' artifacts, outputs of the task's earlier use lines, or workspace files. No two with the same file name. |
| `replace` | `github.replace` | `bool` | `false` | Whether an asset of the same name whose digest differs is replaced. |
| `secret` | `github.secret` | `string` | `"github_token"` | The name of the secret that holds the token. |
| `api` | `github.api` | `string` | `"https://api.github.com"` | The API's base URL, an absolute `https://` URL, such as `https://github.example.com/api/v3` for GitHub Enterprise Server. |

The token comes from the machine that runs the job, as for `rule.http.put`;
the param `secret` is the grant of `caps.secret.<secret>`. It is sent only
to the host of `api` and of the release's upload URL. A failed request
names the repository, the tag, the request's URL and the status, and the
secret for a 401 or 403; a 404 for the repository says that it doesn't
exist or the token may not read it. A connection failure, 60 s without
data, or a status of 429 or 5xx is retried 3 times, after 1, 4 and 10 s; a
403 or 429 with `Retry-After` or `x-ratelimit-remaining: 0` is retried
after the time it gives if that is at most 60 s, and otherwise fails naming
the time. Assets attached before a failure stay attached, and the next
build continues from them.

```
task release.github {
  requires = [app.pkg]
  use rule.github.release {
    repo   = "acme/app"
    tag    = "v1.0"
    draft  = true
    assets = app.pkg.dist.files
  }
}
```

It exports no artifact. In a remote build, its job runs on a worker that
offers the secret, as `rule.http.put`'s do. Its requests go through the
proxy of `HTTPS_PROXY` and `NO_PROXY`, as `rule.http.put`'s do.

## rule.sbom

Write a software bill of materials (SBOM): a document that lists every
component that went into a piece of software, with versions, origins and
licenses, in one of the two standard formats. The document describes the
task instance that uses the rule, its subject, and the subject's closure.
The closure is:

- every task instance the subject requires, directly or not, private
  requires included;
- their tools, the task instances that `requires` entries with `@exec`
  name, and the toolchain tasks of their configurations, with their
  closures;
- what their jobs fetch.

One `sbom` job, which Jolt performs itself without a command, a sandbox or
network access, writes the document. It reads only the artifacts of the
`go.modules`, `rust.crates`, `python.wheels` and `sbom.license` jobs of
the closure, and waits only for those: writing the bill of materials of a
program compiles and links nothing.

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `format` | `sbom.format` | `enum { cyclonedx, spdx }` | `cyclonedx` | CycloneDX 1.6 JSON, `<task>.cdx.json`, or SPDX 2.3 JSON, `<task>.spdx.json`. |

The document lists:

- each task instance of the closure, by its task name, with the bom-ref
  `task:<task instance>` (as `task:lib:debug=true@linux-amd64-gcc`), the
  property `jolt:config` and as version the BLAKE3 hash of the sorted
  fingerprints of its declared jobs, other than `sbom` jobs: editing a
  source changes its task instance's version, and only that one's. A
  task of a remote include also records the include's url and SHA-256;
- the file of each `http` job, `pkg:generic/<file>?checksum=sha256:<sha256>&download_url=<url>`;
- the checkout of each `git` job, `pkg:generic/<name>@<rev>?vcs_url=git+<url>@<rev>`;
- each module whose `.zip` a `go.modules` job fetches, `pkg:golang/<path>@<version>`,
  with its `go.sum` hash as the property `jolt:go.sum`;
- each crate of a `rust.crates` job, `pkg:cargo/<name>@<version>`, with its
  `Cargo.lock` checksum;
- the image of each `oci.pull` job, one per platform,
  `pkg:oci/<name>@<digest>?arch=<arch>&repository_url=<image>`;
- each system library, `syslib:<name>`: one described by a pkg-config
  module by the module and its version, one described by `libs` by the
  file each name resolves to and its SHA-256, both resolved on the machine
  that runs the `sbom` job;
- each toolchain the jobs run, `toolchain:<toolchain>@<config>`, where
  `<toolchain>` is its name as the configuration names it (a builtin's,
  such as `gcc`, a definition's, or a task's), named by its kind (gcc,
  clang, msvc, go, rust, zig or python), with its version; a Nix
  toolchain's store paths, `nix:<base name>`; a python toolchain's wheels,
  `pkg:pypi/<name>@<version>?file_name=<wheel>`.

The document also says how each component is related to the subject:
whether it ends up in the software or was only used to build it.
Requiring a task instance without `@exec`, and using a package, download,
image or system library, is a runtime edge; a tool, a toolchain and a
`requires` entry with `@exec` (a dependency built for the execution
platform, to run during the build) are build-time edges. A component that every
path from the subject reaches through a build-time edge is build-time: in
CycloneDX it has the scope `excluded`, any other `required`; in SPDX a
runtime edge is `A DEPENDS_ON B`, a build-time one `B BUILD_TOOL_OF A`.

A component's license is its task instance's `rule.sbom.license`, for the
task instance and its downloads and checkouts, or else its package's
metadata: a crate's `license` (a legacy `/` read as `OR`), a wheel's
`License-Expression`, or its `License` when that is an SPDX license
expression. Go modules have none. Without one it is `NOASSERTION`; a value
that isn't an SPDX license expression is recorded by name in CycloneDX,
and in SPDX as `licenseComments` with `licenseDeclared` `NOASSERTION`.
Jolt concludes no license (`licenseConcluded` is `NOASSERTION`) and scans
no files. Each license file, those of `rule.sbom.license` and those a
package names or has at its root (`LICENSE*`, `LICENCE*`, `COPYING*`,
`NOTICE*`), is listed under its component by name and SHA-256, and copied
to `licenses/sha256/<SHA-256>` beside the document.

The document is deterministic: no timestamp (SPDX's `created` is
`1970-01-01T00:00:00Z`), no machine path, user or host name, and no Jolt
version; everything sorted. Its `serialNumber` (SPDX: `documentNamespace`)
is a version 5 UUID, in Jolt's namespace
`6e2ba1ea-9028-577f-95ce-cc320245f2cb`, of the document written without
it. So it is cached
like any job's artifact, locally and in the shared cache, until a job of
the closure, its packages, toolchains or licenses change.

```
task app.sbom {
  requires = [app]
  use rule.sbom {
    format = spdx
  }
}
```

It exports the artifact `sbom` (not transitive): `file`, the document,
and `dir`, the directory that holds it and `licenses/`; and provides
`file` to the task's later use lines, such as a `rule.http.put` that
uploads it. A task uses `rule.sbom` at most once. With `--remote` the
`sbom` job runs on the client.

## rule.sbom.license

Declare the license of the task, an SPDX license expression such as
`MIT` or `Apache-2.0 OR MIT`, and its license files, for the bills of
materials of the tasks that require it. Use it in the task that downloads
or builds a third-party package.
One `sbom.license` job, which Jolt performs itself, hashes each file,
checks it against its pin in `sha256` if it has one, and keeps a copy.

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `license` | `sbom.license` | `string?` | `none` | The task's license, an SPDX license expression (license identifiers, `LicenseRef-` and `DocumentRef-` references, `WITH`, `AND`, `OR` and parentheses); identifiers aren't checked against the SPDX license list. |
| `files` | `sbom.files` | `map<string, path>` | `{}` | The license files, each under the name the bill of materials records it by: workspace files, files of direct dependencies' artifacts, or files the task's earlier use lines produce, such as a download's `LICENSE`. A name is a relative path without a `..` part. |
| `sha256` | `sbom.sha256` | `map<string, string>` | `{}` | For a name of `files`, the SHA-256 its content must have, `sha256:<64 lower-case hexadecimal characters>`. |

A use with neither a license nor files, a license that isn't an SPDX
license expression (the error names the position where it fails), a bad
name or pin, are evaluation errors. A file that differs from its pin fails
the job with both hashes, and the bill of materials isn't written.

```
task zlib_src {
  src = use rule.http.get {
    url    = "https://zlib.net/zlib-1.3.1.tar.gz"
    sha256 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
    strip  = 1
  }
  use rule.sbom.license {
    license = "Zlib"
    files   = { "LICENSE" = src.dir / "LICENSE" }
  }
}
```

It exports the artifact `license` (not transitive): `expression`, the
license (`""` without one), `files`, a JSON file with the license and each
file's name and hashes, and `dir`, which holds a
copy of each file at `sha256/<SHA-256>`. `rule.sbom` reads it from every
task instance of its closure that has one, without a `requires` entry.

## rule.patch

Copies a directory and applies patch files to the copy with one `patch`
job, which Jolt runs itself: no `patch` program is needed. Its usual use
is to fix a downloaded source tree before building it. Guide:
[Patching a downloaded tree](../guide/downloads.md#patching-a-downloaded-tree).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `dir` | `patch.dir` | `path` | required | The directory to patch: a workspace directory or one of a dependency's artifact, as `zlib_src.download.dir`. It is never changed. |
| `patches` | `patch.patches` | `list<path>` | required | The patch files, applied in this order. Each must exist; the list can't be empty. |
| `strip` | `patch.strip` | `int`, at least 0 | `1` | Leading path parts dropped from each file name in a patch, as `patch -p` drops them. |

| Artifact | Fields | Transitive |
| --- | --- | --- |
| `patched` | `dir = tree/`: the patched copy | no |

It also provides `dir`, the patched copy, as a result for the later use
lines of the task (`p = use rule.patch { ... }`, then `srcdir = p.dir`).
`patch.dir` may itself be such a result, as `src.dir` of
`src = use rule.http.get`: the `patch` job then waits for the job that
writes it.

A patch file is a unified diff, as `diff -u` and `git diff` write it, of
one or more files. git's headers for a new file, a deleted file, a rename
(with or without changes) and a change of the executable flag are
applied; a binary patch, a copy, a change to a symbolic link or a
submodule, a context diff and a file that holds no diff fail the job,
naming the patch file and its line. Text before and between the files,
such as the mail of `git format-patch`, is skipped.

Each hunk applies where its context and removed lines match the file
exactly, byte for byte (a CRLF line matches only a CRLF line). If they
don't match at the line the hunk states, it applies at the nearest line
where they do, and the job prints a note:

```text
note: zlib/patches/0001-fix.patch:12: hunk #1 of zutil.c applied at an offset of 3 lines
```

There is no fuzz: a hunk that matches nowhere fails the job, naming the
patch file, the hunk's line and the file. The job also fails on a file
name that is absolute, has a `..` part or leads through a symbolic link
outside the copy, on a change to a symbolic link, a change to a file that
doesn't exist, a new file that already exists and a rename onto a file
that exists. A failed job publishes nothing.

Its fingerprint covers the content of each patch file and their order,
`patch.strip`, and the files of `patch.dir`; not the task, the
configuration or the patch files' names.

## rule.tree

Lays out a directory from workspace files, files and directories of the
artifacts of direct dependencies, and what earlier use lines of the task
produced, with one `tree` job, which Jolt runs itself: no command runs.
Use it to stage the files of a package or an image in the layout they are
shipped in, such as `bin/app` and `lib/libcore.so`.
Guide: [Staging and packaging](../guide/packaging.md).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `files` | `tree.files` | `map<string, path>` or `layout` | `{}` | Each key is a destination, a path in the tree; its value is the source placed there. Or a [layout](language.md#layout-params): `"lib" / tool.lib.files + tool.bin.program as "bin/tool"`, each element at its place. |

| Artifact | Fields | Transitive |
| --- | --- | --- |
| `tree` | `dir`: the tree, its files at the artifact's root (`"." / outputs("tree/", strip = 1)[0]`, see [Placing files in an artifact](language.md#placing-files-in-an-artifact)) | no |

A destination is a relative path with `/` as separator, such as
`"bin/app"`: no empty, `.` or `..` part, no leading or trailing `/` and
no `\`; or `"."`, the root of the tree, for a directory source only. A
source is a workspace file or directory, relative to the recipe; a file
or directory of a direct dependency's artifact, such as
`app.bin.program` or `sdk.download.dir / "include"`; or a field of the
result of an earlier use line, such as `src.dir` of
`src = use rule.http.get`. The `tree` job waits for the jobs that produce
sources of the last two kinds.

A file is placed with its content and executable flag, a symbolic link as
a link with the same target. A directory is placed with everything below
it: for a workspace directory, its files as `glob("<dir>/**")` returns
them (not `.jolt`, and not its empty directories); for a directory of an
artifact or a job's output, also its links and empty directories. Two
directory sources at one path merge. Two entries that place a file or
link at one path, or a file where the other places a directory,
conflict: between two workspace sources that is an evaluation error
naming the task, the path and both keys; otherwise the `tree` job fails,
naming the path and both keys. A link whose target is absolute, leads
outside the tree or names nothing in it fails the job.

A destination that isn't a relative path, and a workspace source that
doesn't exist, lies outside the workspace or below `.jolt`, are
evaluation errors naming the task, the key and the line.

`files` may instead be a layout ([Layout params](language.md#layout-params)):
`"<dir>" / <source>` places each file or directory of the source by its
name below `<dir>`, `<source> as "<dest>"` one file or directory at
`<dest>`, and a path without a placement at its name at the root:

```
task pkg {
  requires = [tool]
  use rule.tree {
    files = "lib" / tool.lib.files + tool.bin.program as "bin/tool" + ["README.md"]
  }
}
```

The `tree` job places each element as it places a map entry's source,
directories, links and `strip` included, and its fingerprint covers each
element's place and source. Two elements placed at one path that the
evaluation sees are an evaluation error naming the place and both
sources; a collision only the files of placed directories show fails the
`tree` job.

An unassigned `use rule.tree` publishes the `tree` artifact, read as
`<task>.tree.dir` by tasks that require the task; a task may have only
one. An assigned one, `t = use rule.tree { ... }`, publishes nothing and
only provides `dir` to the later use lines (`t.dir`), so a task may lay
out several intermediate trees. The job's fingerprint covers each
destination and its source: a workspace file's path, content and
executable flag, the files below a workspace directory, or the
fingerprint of the job that produces a source and its path in that job's
output. It doesn't cover the configuration, so a tree of workspace files
is built once for every configuration.

## rule.archive

Packs a directory into one deterministic archive file with one `archive`
job, which Jolt runs itself, with 1 CPU: no `tar` or `zip` program is
needed. Guide: [Staging and packaging](../guide/packaging.md#packing-a-release).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `dir` | `archive.dir` | `path` | required | The directory to pack: a workspace directory, a directory of a direct dependency's artifact, or one a job of the task produces, such as `t.dir` of `t = use rule.tree`. |
| `format` | `archive.format` | `string` in `tar`, `tar.gz`, `tar.zst`, `zip` | `"tar.gz"` | The archive's format. |
| `name` | `archive.name` | `string` | `""`, the task's name | The archive's file name without its extension; not `.` or `..`, without `/` or `\`. |

| Artifact | Fields | Transitive |
| --- | --- | --- |
| `dist` | `file = <name>.<format>`: the archive | no |

It also provides `file`, the archive, to the later use lines of the task
(`a = use rule.archive { ... }`, then `a.file`).

The archive holds an entry for every file, symbolic link and directory
below `dir`, empty directories included (for a workspace `dir`, its
files as `glob("<dir>/**")` returns them, not `.jolt`, with the
directories that hold them), with paths relative to `dir`, ordered by
path in byte order; directories end with `/`. Every entry has fixed
metadata: modification time 0 (1980-01-01 in a zip), owner and group 0
without names, mode 0755 for directories and executable files, 0644 for
other files, 0777 for links, which keep their targets. A tar is in the
ustar format, with a PAX header only for a path ustar can't hold; a zip
deflates files and stores directories and links, with Unix modes and no
extra fields; gzip's header has no name or time. The same tree therefore
gives the same bytes on every machine, whatever the files' timestamps,
owners and permissions other than the executable flag.

The job's fingerprint covers `format`, `name` and the files below `dir`
(their paths relative to `dir`, contents and executable flags), or the
fingerprint of the job that produces `dir` and its path in that job's
output; not the configuration. A missing `dir`, a workspace `dir` that
isn't a directory, a `format` not in the list and an invalid `name` are
evaluation errors naming the task, the param and the line.

## rule.git

Check out a git repository at a pinned commit, with its submodules, with
one `git` job that runs the machine's `git`. The commit id pins the
content, as the `sha256` of a download does, so the checkout is cached
like any artifact. Guide:
[Git repositories](../guide/downloads.md#git-repositories).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `url` | `git.url` | `string` | required | The repository's absolute `https://` URL, without a user name or password, or an ssh URL (`ssh://[user@]host[:port]/path` or `user@host:path`) without a password. |
| `rev` | `git.rev` | `string` | required | The commit to check out, as its full id: 40 (SHA-1) or 64 (SHA-256) lower-case hex characters. Not a branch, a tag or an abbreviated id. |
| `submodules` | `git.submodules` | `bool` | `false` | Also check out the submodules, recursively, at the commits `rev` records. |
| `depth` | `git.depth` | `int` | `1` | How much history to fetch; `0` fetches all of it. Not part of the fingerprint. |
| `reference` | `git.reference` | `string` | `""` | A local repository to borrow objects from, used only if it exists (git's `--reference-if-able`). Not part of the fingerprint. |
| `lfs` | `git.lfs` | `bool` | `false` | Fetch the Git LFS objects (needs `git-lfs` on the machine). |
| `sparse` | `git.sparse` | `list<string>` | `[]` | Directories to check out instead of the whole tree; relative, without `..`. |

| Artifact | Fields | Transitive |
| --- | --- | --- |
| `git` | `dir = tree/`: the checked-out tree, without `.git` directories or files | no |

It also provides `dir`, the checked-out `tree/`, to the later use lines
of its task: the field `dir` of an assigned result (`src = use rule.git
{ ... }`, then `srcdir = src.dir`), or else `git.dir` in task scope.

## rule.googletest.run

Runs test programs written with googletest and publishes their results as
JUnit XML reports. Guide: [googletest programs](../guide/googletest.md).

The rule runs each program of `program`:

- By default, that is the program of each task in the task's `requires`
  whose `bin` artifact has a `program` (`rule.cxx.executable` sets it).
  Required tasks without one, such as libraries, aren't run.
- A task runs a program it builds itself by setting `program` from the
  result of an earlier use line, as `exe = use rule.cxx.executable` and
  `use rule.googletest.run { program = [exe.program] }`: its jobs wait for
  the link.
- Having no program to run, because the task requires no task with a
  program and doesn't set `program`, is an error naming the task.

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `program` | `googletest.program` | `list<path>` | the programs of the `bin` artifacts of the task's `requires` | The programs to run. |
| `filter` | `googletest.filter` | `string` | `"*"` | `--gtest_filter`: the tests to run. |
| `repeat` | `googletest.repeat` | `int`, at least 1 | `1` | `--gtest_repeat`. |
| `shuffle` | `googletest.shuffle` | `bool` | `false` | `--gtest_shuffle`. |
| `seed` | `googletest.seed` | `int`, 0 to 99999 | `0` | `--gtest_random_seed`. |
| `brief` | `googletest.brief` | `bool` | `false` | `--gtest_brief`. |
| `disabled` | `googletest.disabled` | `bool` | `false` | `--gtest_also_run_disabled_tests`. |
| `fail_fast` | `googletest.fail_fast` | `bool` | `false` | `--gtest_fail_fast`; with `googletest.parallel = true`, the first failed suite job cancels those that haven't started instead. |
| `parallel` | `googletest.parallel` | `bool` | `false` | Each test suite in a job of its own (`true`), or each program in one job (`false`). |
| `coverage` | `cxx.coverage` | `bool` | `false` | Collect the programs' coverage data and publish a `coverage` artifact; see [Code coverage](#code-coverage). |
| `exclude` | `coverage.exclude` | `list<string>` | `[]` | Glob patterns, relative to the workspace root, of files the coverage report leaves out, such as `"tests/**"`. |

`googletest.parallel` chooses the jobs. With `false`, each program runs in
one `googletest.run` job. With `true`, the suites of a program run as
separate jobs, which can run at the same time and are cached one by one:

- A `googletest.list` job lists the program's test cases
  (`--gtest_list_tests`, with `googletest.filter` and
  `googletest.disabled`). A test case whose suite or name starts with
  `DISABLED_` is listed only with `googletest.disabled = true`.
- It creates one `googletest.suite` job per test suite with at least one
  listed test case, named `<task of the program> <Suite>`. The job runs
  the program once with `--gtest_filter` set to exactly the suite's listed
  test cases (`Suite.Name`, joined with `:`).
- A `googletest.report` job merges their reports, with a test count equal
  to the number of listed test cases.
- `googletest.shuffle` and a `googletest.seed` other than 0 are errors
  with `googletest.parallel = true`.

A failed suite doesn't stop the program's other suites. The suite jobs
have `keep_going = !googletest.fail_fast` and the report job
`after_failure = true`
([keep_going and after_failure](language.md#keep_going-and-after_failure)).
So when a suite job fails, the program's other suite jobs still run,
unless `googletest.fail_fast` is true, which cancels those that haven't
started. The report job runs after them and merges the reports that exist
into `junit`; the build then fails, and `report` isn't published. A
failure of another task's job, and an interrupt, stop them as any job.

Each of these jobs needs 1 CPU by default
(`resources googletest.suite { ... }` in the task changes that). Every job
that runs a program (`googletest.run`, `googletest.list` and
`googletest.suite`) may use the host programs that the task grants with
`use host.<name>` in its use block, which must be defined in the task's
workspace.

The params can't be set on the command line directly, because a build
request binds a task's parameters, not a rule's. A task declares a param
of its own and forwards it, as `use rule.googletest.run { filter =
filter }`; `jolt build "unittests:filter='Parser*'"` then runs only the
matching tests.

| Artifact | Fields | Produced by |
| --- | --- | --- |
| `report` | `files` (`list<path>`): one JUnit XML report per program, `<task of the program>.xml` | `googletest.run`, or `googletest.report` with `googletest.parallel = true` |
| `junit` (session) | `files` (`list<path>`): the same reports as `report`, which a failed run leaves in `.jolt/out/<config>/<task>/junit/` too, and with `googletest.parallel = true` each suite job's report | as `report`, and `googletest.suite` |
| `coverage` (with `cxx.coverage = true`) | `data` (`list<path>`): `data/`, its merged coverage data; `html` (`list<path>`): `html/`, the HTML report, `html/index.html` first; `sources` (`list<path>`): the sources the report shows | `coverage.report` |

It also provides `report`, those report files, as a result for the later
use lines of its task, and with coverage `coverage`, the directories
`data/` and `html/`.

## Code coverage

Code coverage says which lines, functions and branches of the sources the
tests ran. Measuring it takes instrumented programs, which are slower, so
it is usually turned on in a configuration of its own, next to the normal
one. A configuration measures the code coverage of its tests when a
preset it uses sets `cxx.coverage = true` for C and C++,
`go.coverage = true` for Go and `rust.coverage = true` for Rust. This
`jolt.build` preset and `jolt.workspace` configuration do that;
`jolt build unittests@linux-amd64-gcc-cov` then builds and runs the tests
of a task `unittests` with coverage:

```
preset coverage {
  cxx.coverage     = true
  go.coverage      = true
  rust.coverage    = true
  cxx.optimize     = off
  coverage.exclude = ["tests/**"]
}

config linux-amd64-gcc-cov {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.coverage
}
```

In it, `rule.cxx.library` and `rule.cxx.executable` instrument their
compiles and links, and every job of `rule.googletest.run` that runs a
program (`googletest.run`, or with `googletest.parallel = true` each
`googletest.suite`) collects the coverage data the program writes and
converts them with the toolchain's tools: gcc's `gcov`, of the same
version, from the directory of its driver (for a Nix toolchain, from its
closure), or clang's `llvm-profdata` and `llvm-cov` from the directory of
its driver. A toolchain without them fails the job, naming the toolchain
and the tool; a program that writes no coverage data fails it too, naming
the task of the program and `cxx.coverage`. msvc has no coverage support:
`cxx.coverage = true` with msvc is an evaluation error. `rule.cmake`,
`rule.meson` and `rule.autotools` never instrument what they build.

With `go.coverage = true`, every job of `rule.go.test` that runs tests
(`go.test`, or with `go.parallel = true` each package's) runs `go test`
with `-cover`, `-covermode=count` (`atomic` with `go.race = true`) and
`-coverpkg=./...`, so that a package without tests of its own is measured
by the tests of the packages that use it, and converts the profile with
`go tool cover`: lines and functions, by their name and first line; Go
has no branches (`–`). Packages outside the module and cgo's C code
aren't measured.

With `rust.coverage = true`, every job of `rule.rust.test` that runs
tests (`rust.test`, or with `rust.parallel = true` each package's)
compiles with `-C instrument-coverage` (in `RUSTFLAGS`), writes the
profiles into the job's own output, and converts them with the
`llvm-profdata` and `llvm-cov` of the toolchain's `llvm-tools` component
(`lib/rustlib/<host>/bin` of its sysroot; `rustup component add
llvm-tools`). A rust toolchain without them is an evaluation error naming
the toolchain, the two tools and the component. Functions have their
demangled Rust names; there are no branches (`–`). The crates of
`Cargo.lock`, doc tests and the C code of build scripts aren't measured.

A [toolchain from a task](../guide/configurations.md#a-toolchain-from-a-task) names its coverage tools in its `export
toolchain` block: `gcov` for gcc, `llvm_profdata` and `llvm_cov` for
clang, paths of the task's files like `cc`. A test job of a coverage
configuration with such a toolchain that names none fails, naming the
toolchain, the task and the missing field.

A `coverage.report` job, which Jolt runs itself on 1 CPU (`resources
coverage.report { ... }` changes that), merges the data of the task's
jobs: hit counts add up, a branch is taken if it was taken in any job,
and a function is the same function by its file, name and first line.
The merge doesn't depend on the order of the data. It writes them under
`data/` and an HTML report under `html/` of the task's `coverage`
artifact (`.jolt/out/<config>/<task>/coverage/html/index.html`):

- `index.html` starts with summary cards: the number of files, and the
  line, function and branch coverage of all of them. Then a table has a
  row of totals and one row per source file, sorted by path, with the
  lines, functions and branches covered, their total, and the percentage,
  truncated to one decimal, with a bar, green for the covered part and red
  for the rest; `–` where a file has no branches. A percentage is tinted
  green from 80 %, yellow from 50 % and red below.
- `files/<path>.html` has the file's summary cards and shows each line of
  the file with its hit count: lines that ran are green, lines that didn't
  are red, and lines with branches not all taken are yellow, with the
  branches taken (`1/2`); then the file's functions with their calls.

The report lists only the files of the task's workspace: not those of the
workspaces it includes, which have reports of their own, not generated
files, not the toolchain's headers, and not those `coverage.exclude`
matches. It uses no network resource and nothing of the build's time,
host or user: the same data give byte-identical files. A test that fails
publishes no coverage artifact.

## rule.coverage.report

A test task's `coverage` artifact covers what that task's tests ran. This
rule gives one report for several test tasks: it merges the `coverage`
artifacts of the tasks in its task's `requires` in
one `coverage.report` job, into the task's own `coverage` artifact, the
same as a test task's. A task that uses it where none of its required
tasks has a `coverage` artifact, as in a configuration that doesn't set
`cxx.coverage`, `go.coverage` or `rust.coverage`, is an evaluation error naming the task and the
configuration.

```
task coverage {
  requires = [unittests, go.tests, rust.tests]
  use rule.coverage.report
}
```

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `exclude` | `coverage.exclude` | `list<string>` | `[]` | Glob patterns of files the report leaves out. |

| Artifact | Fields | Produced by |
| --- | --- | --- |
| `coverage` | `data`, `html` and `sources`, as for `rule.googletest.run` | `coverage.report` |

It also provides `coverage`, the directories `data/` and `html/`.

## rule.go.executable and rule.go.test

Build a Go program and run Go tests with the configuration's go
toolchain. This section lists their artifacts and results; the guide
[Go programs](../guide/go.md) has the params and explains the jobs. The
jobs are:

- `go.modules`, `go.build`, `go.test`, `go.list` and `go.report`;
- `go.stdcache`, a Go build cache that Jolt adds: the standard library
  compiled and vetted (as `go test` vets) with the job's settings, one per
  configuration and settings for the whole build;
- `go.depcache`, another: the packages of the modules `go.sum` pins,
  compiled and vetted, one per module and settings when it pins any.

The `go.build` and `go.test` jobs start from both caches
([The Go build caches](../guide/go.md#the-go-build-caches)).

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.go.executable` | `bin` | `program`: the program; `files`: on Windows, with `cgo`, the DLLs it links | no |
| `rule.go.executable` | `lib` | `files`: with `cgo`, the shared libraries it links, flat, found through its rpath `$ORIGIN/../lib`; empty on Windows and otherwise | no |
| `rule.go.executable`, `rule.go.test` | `modules` | `dir = modcache/`: the module cache | no |
| `rule.go.test` | `report` | `files`: `<task>.xml` | no |
| `rule.go.test` | `junit` (session) | `files`: `<task>.xml`, as `report`, and each `go.test` job's report | no |
| `rule.go.test`, `go.coverage = true` | `coverage` | `data`, `html` and `sources` (the module), as for `rule.googletest.run` | no |

`rule.go.executable` also provides `program` and `cache`, the module
cache's directory, as a result for the later use lines of the task, and
`rule.go.test` provides `cache` and `report`, the path of `<task>.xml`,
and with `go.coverage = true` `coverage`, the directories `data/` and
`html/` ([Code coverage](#code-coverage); `coverage.exclude`, a list of glob
patterns, leaves files out of its report).
`go.module` names the module's root and takes workspace paths only: a
directory that a job produces is an error naming the rule, the param and
the line.

One failing test job doesn't hide the others' results.
`rule.go.test`'s test jobs (``go.test``, or with `go.parallel = true` the jobs
``go.list`` creates) have `keep_going = true` and ``go.report`` has
`after_failure = true` ([keep_going and
after_failure](language.md#keep_going-and-after_failure)): when
a test job fails, the task's other test jobs still run, and ``go.report``
runs after them and merges the reports that exist into `junit`, which
also holds each test job's report; the build then fails, and `report`
isn't published. A failure of another task's job, and an interrupt, stop
them as any job.

## rule.rust.executable and rule.rust.test

Build a Rust program and run Rust tests with cargo and the configuration's
rust toolchain, over the jobs `rust.crates`, `rust.build`, `rust.test`,
`rust.list` and `rust.report`. This section lists their artifacts and
results; the guide has the params and explains the jobs:
[Rust programs](../guide/rust.md).

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.rust.executable` | `bin` | `program`: the binary; `files`: on Windows, with `cc`, the DLLs it links | no |
| `rule.rust.executable` | `lib` | `files`: with `cc`, the shared libraries it links, flat, found through its rpath `$ORIGIN/../lib`; empty on Windows and otherwise | no |
| `rule.rust.executable`, `rule.rust.test` | `crates` | `dir`: the crates of `Cargo.lock`, vendored, at the artifact's root (`strip = 1`) | no |
| `rule.rust.test` | `report` | `files`: `<task>.xml` | no |
| `rule.rust.test` | `junit` (session) | `files`: `<task>.xml`, as `report`, and each `rust.test` job's report | no |
| `rule.rust.test`, `rust.coverage = true` | `coverage` | `data`, `html` and `sources` (the Cargo workspace), as for `rule.googletest.run` | no |

`rule.rust.executable` also provides `program` and `cache`, the
directory of the crates, as a result for the later use lines of the task,
and `rule.rust.test` provides `cache` and `report`, the path of
`<task>.xml`, and with `rust.coverage = true` `coverage`, the
directories `data/` and `html/` ([Code coverage](#code-coverage);
`coverage.exclude` leaves files out of its report). `rust.workspace`
names the Cargo workspace's root and takes workspace paths only: a
directory that a job produces is an error naming the rule, the param and
the line.

`rule.rust.test`'s test jobs (``rust.test``, or with `rust.parallel = true` the jobs
``rust.list`` creates) have `keep_going = true` and ``rust.report`` has
`after_failure = true` ([keep_going and
after_failure](language.md#keep_going-and-after_failure)): when
a test job fails, the task's other test jobs still run, and ``rust.report``
runs after them and merges the reports that exist into `junit`, which
also holds each test job's report; the build then fails, and `report`
isn't published. A failure of another task's job, and an interrupt, stop
them as any job.

## rule.zig.executable, rule.zig.library and rule.zig.test

Build a Zig program or library and run Zig tests with the configuration's
zig toolchain, over the jobs `zig.build` and `zig.test`. Guide, with the
params: [Zig programs](../guide/zig.md).

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.zig.executable` | `bin` | `program`: the program; `files`: on Windows, with `cc`, the DLLs it links | no |
| `rule.zig.executable` | `lib` | `files`: with `cc`, the shared libraries it links, flat, found through its rpath `$ORIGIN/../lib`; empty on Windows and otherwise | no |
| `rule.zig.library` | `archive` | `files`: `lib<name>.a` (`<name>.lib` on Windows) | yes |
| `rule.zig.library`, `shared = true` | `shared` | `files`: `lib<name>.so` (`.dylib`, `<name>.dll`); `runtime` | yes |
| `rule.zig.library` | `headers` | `files`, `incpaths` and `defines`, empty: an `export headers` block of the task adds the library's C headers | yes |
| `rule.zig.test` | `report` | `files`: `<task>.xml` | no |

`rule.zig.executable` also provides `program`, `rule.zig.library`
`archive` or `shared`, the library's path, and `rule.zig.test` `report`,
the path of `<task>.xml`, as results for the later use lines of the task.

## rule.java.library, rule.java.executable and rule.java.test

Compile Java with the configuration's java toolchain's JDK against its
locked Maven artifacts, and run JUnit tests with the JUnit console
launcher, over the jobs `java.compile`, `java.bin`, `java.list`,
`java.test` and `java.report`. Guide, with the params: [Java programs and
JUnit tests](../guide/java.md).

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.java.library` | `java` | `jar`: the task's jar; `maven`: its Maven artifacts with their versions from the lock, `<groupId>:<artifactId>:<version>[:<classifier>]` | yes |
| `rule.java.executable` | `java` | as `rule.java.library` | yes |
| `rule.java.executable` | `bin` | `program`: the launcher `<name>` (`<name>.cmd` on Windows) at the artifact's root | no |
| `rule.java.executable` | `lib` | `files`: the jars it runs, in `<name>/`, which the launcher finds as `../lib/<name>/` | no |
| `rule.java.test` | `report` | `files`: `<task>.xml` | no |
| `rule.java.test` | `junit` (session) | `files`: `<task>.xml`, as `report`, and each `java.test` job's report | no |

`rule.java.library` and `rule.java.executable` also provide `jar`, and
`rule.java.executable` `program`, and `rule.java.test` `report`, the path
of `<task>.xml`, as results for the later use lines of the task. A
configuration's java toolchain also runs the job `java.artifacts`, which
belongs to no rule: Jolt fetches the lock's jars and checks their sha256.

`rule.java.test`'s test jobs (`java.test`, or with `parallel = true` the
jobs `java.list` creates, one per test class) have `keep_going = true` and
`java.report` has `after_failure = true` ([keep_going and
after_failure](language.md#keep_going-and-after_failure)), as
for `rule.pytest`.

## rule.dotnet.library and rule.dotnet.executable

Compile C# sources into an assembly with the configuration's dotnet
toolchain, against the dependencies' assemblies and the NuGet packages of
the toolchain's lock, over the job `dotnet.compile`; `rule.dotnet.executable`
also lays out a framework-dependent program with the job `dotnet.bin`.
Guide, with the params: [C# and NuGet packages](../guide/dotnet.md).

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.dotnet.library`, `rule.dotnet.executable` | `dotnet` | `dll`: `<name>.dll`; `pdb`: `<name>.pdb`; `nuget`: the task's packages as `<id>/<version>` of the lock | yes |
| `rule.dotnet.executable` | `bin` | `program`: the launcher `<name>` (`<name>.cmd` on Windows) | no |
| `rule.dotnet.executable` | `lib` | `files`: `<name>/`, with the assemblies and the runtime configuration, which the launcher finds as `../lib/<name>/` | no |

`rule.dotnet.library` also provides `dll`, and `rule.dotnet.executable`
`program`, as results for the later use lines of the task. A
configuration's dotnet toolchain with packages also runs the job
`dotnet.packages`, which belongs to no rule. `dotnet.compile` and
`dotnet.bin` need 1 CPU; `resources dotnet.compile { ... }` changes it.

## rule.npm.run and rule.npm.test

Run a script of a Node.js package's `package.json`, or its tests, with the
configuration's node toolchain, over the jobs `npm.packages` (which Jolt
performs itself, fetching the tarballs `package-lock.json` pins),
`npm.install`, `npm.run`, `npm.test` and `npm.report`. Guide, with the
params: [Node.js packages and npm scripts](../guide/node.md).

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.npm.run`, `rule.npm.test` | `packages` | `dir`: the npm cache of the fetched tarballs | no |
| `rule.npm.run`, `rule.npm.test` | `modules` | `dir`: the `node_modules` directories of `npm.dir` and its workspaces | yes |
| `rule.npm.run` | `files` | `files`: the script's `outputs` | no |
| `rule.npm.test` | `report` | `files`: `<task>.xml` | no |
| `rule.npm.test` | `junit` (session) | `files`: `<task>.xml`, as `report`, and each `npm.test` job's report | no |

`rule.npm.run` also provides `files`, and `rule.npm.test` `report`, as
results for the later use lines of the task. One `npm.packages` and one
`npm.install` job serve every npm rule of a task with the same `npm.dir`.
`rule.npm.test`'s `npm.test` jobs have `keep_going = true` and
`npm.report` has `after_failure = true`, as for `rule.pytest`. `npm.run`,
`npm.test` and `npm.report` need 1 CPU; `resources npm.test { ... }`
changes it.

## rule.pytest

Run Python tests with pytest, with the interpreter and environment of the
configuration's python toolchain, over the jobs `pytest.test`,
`pytest.list` and `pytest.report`. Guide, with the params:
[Python packages and pytest](../guide/python.md).

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.pytest` | `report` | `files`: `<task>.xml` | no |
| `rule.pytest` | `junit` (session) | `files`: `<task>.xml`, as `report`, and each `pytest.test` job's report | no |

`rule.pytest` also provides `report`, the path of `<task>.xml`, as a
result for the later use lines of the task. A configuration's python
toolchain with packages also runs the jobs `python.wheels` and
`python.venv`, which belong to no rule.

`rule.pytest`'s test jobs (``pytest.test``, or with `pytest.parallel = true` the jobs
``pytest.list`` creates) have `keep_going = true` and ``pytest.report`` has
`after_failure = true` ([keep_going and
after_failure](language.md#keep_going-and-after_failure)): when
a test job fails, the task's other test jobs still run, and ``pytest.report``
runs after them and merges the reports that exist into `junit`, which
also holds each test job's report; the build then fails, and `report`
isn't published. A failure of another task's job, and an interrupt, stop
them as any job.

## rule.mkdocs

Build a MkDocs site strictly, with `python -m mkdocs build --strict`, with
the interpreter and environment of the configuration's python toolchain,
whose packages include mkdocs, over the job `mkdocs.build`. Guide, with
the params: [Documentation](../guide/documentation.md#a-mkdocs-site).

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.mkdocs` | `html` | `dir`: the site, with `index.html` at the artifact's root (`strip = 1`) | no |

In `.jolt/out/<config>/<task>/html/` the site's files are placed directly,
`index.html` among them, without the job's `html/` directory, as the
export block places them (`"." / outputs("html/", strip = 1)[0]`, see
[Placing files in an artifact](language.md#placing-files-in-an-artifact)); the same holds for `rule.doxygen`'s `html` and `xml`.

`rule.mkdocs` also provides `html`, the site's directory, as a result for
the later use lines of the task. The job reads `config`, every file below
`docs` and `data`, without network, and runs with `SOURCE_DATE_EPOCH=0`
and `PYTHONHASHSEED=0`. A configuration that names no python toolchain,
or one whose packages don't include mkdocs, is an evaluation error naming
the task and its location.

## rule.doxygen

Generate API documentation with the host program `doxygen`, over the job
`doxygen`, from a Doxyfile, its overrides and the tags Jolt sets. Guide,
with the params and the tags: [Documentation](../guide/documentation.md#api-documentation-with-doxygen).

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.doxygen` | `html` | `dir`: the HTML, with `index.html` at the artifact's root (`strip = 1`) | no |
| `rule.doxygen` | `xml` (with `xml = true`) | `dir`: the XML, with `index.xml` at the artifact's root (`strip = 1`) | no |

`rule.doxygen` also provides `html` and, with `xml = true`, `xml`, those
directories, as results for the later use lines of the task. The job runs
with `SOURCE_DATE_EPOCH=0`, with the timestamps off, and uses no C/C++
toolchain. A use block that grants `dot` (`use host.dot`) gets `DOT_PATH`
and the Doxyfile's `HAVE_DOT`; without it, `HAVE_DOT = NO`.

## rule.lint

Runs a linter or formatter over a task's files, so that style and static
checks are cached and distributed like any other job and a file is
checked again only when it changes: one cached `lint.run` job
per file, or per batch of files, and a `lint.report` job that merges their
JUnit reports. The rule runs any program you name; the
[lint presets](builtin-presets.md#linters-and-formatters) set it up for
common ones. Guide: [Linters and formatters](../guide/lint.md).

```jolt
task lint.sh {
  use rule.lint {
    use preset.lint.shellcheck
    files = glob("scripts/**/*.sh")
  }
}
```

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `files` | `lint.files` | `list<path>` | required | The files to check: workspace files, files of direct dependencies' artifacts, and files jobs of the same task produce. |
| `program` | `lint.program` | `tool` | required | The linter or formatter: `host.<name>`, or `task <task>[@<config>]`, the program of a task's `bin` artifact. |
| `args` | `lint.args` | `list<string>` | `[]` | Its arguments. An element that is exactly `${file}` is replaced by the files a run checks, and `${file}` inside a longer element by the one file it checks; with neither, and `stdin = false`, the files are appended. In a recipe, write it `\${file}`. |
| `mode` | `lint.mode` | `enum { check, format }` | `check` | `check`: a run that exits with anything but 0 fails. `format`: the program's standard output is the file formatted, and a file whose output differs fails with a unified diff. |
| `stdin` | `lint.stdin` | `bool` | `false` | The program reads the file from its standard input, one run per file. |
| `config` | `lint.config` | `list<path>` | `[]` | Configuration files the program reads. |
| `config_names` | `lint.config_names` | `list<string>` | `[]` | Names of configuration files the program searches for in parent directories: each file of that name in a file's directory or above it, up to its workspace's root, is an input. |
| `batch` | `lint.batch` | `int` | `1` | Files per job. |

| Artifact | Fields | Produced by |
| --- | --- | --- |
| `lint` | `files`: per file, an empty `<name>.lint` (mode `check`) or its formatted content at `<name>` (mode `format`) | `lint.run` |
| `report` | `files`: `<task>.xml` | `lint.report` |
| `junit` (session) | `files`: `<task>.xml` and each `lint.run` job's report | `lint.report`, `lint.run` |
| `formatted` (session, mode `format`) | `files`: the formatted content of each file a job that ran in this build checked, at `<name>`, whether it passed or failed | `lint.run` |

`<name>` is a file's path relative to the root of its workspace, or, for a
file a job produced or a dependency's artifact holds, the producing task's
name followed by its path in that output (`gen/include/version.h`). The
rule also provides `report`, the path of `<task>.xml`.

- **Jobs.** The files are split, in their order, into batches of `batch`
  files; each batch is one `lint.run` job, named in the build's output by
  its first file and, for more than one file, `+` and the number of its
  other files (`succeeded lint.sh lint.run scripts/a.sh +7` for a batch of
  8 files). A changed file runs only
  its batch's job again. The job runs the program in its sandbox, without
  network, in the root of the task's workspace, with each workspace file
  named by its path relative to it (`scripts/a.sh`). It reads only its
  files and their configuration files. In mode `check` without `stdin`
  the program runs once for the batch, otherwise once per file.
- **Failures.** The failed job's line is followed by the program's output
  and, in mode `format`, a unified diff of each file that isn't
  formatted, as `diff -u` writes one (`--- a/<name>`, `+++ b/<name>`, three
  lines of context, hunks headed `@@ -3 +3 @@` or `@@ -1,5 +1,6 @@`). With
  a batch, the files a failed run's output names failed, or all of them
  if it names none. The build's error names the task instance and each
  failed file once. The `lint.run` jobs have `keep_going = true` and
  `lint.report` has `after_failure = true`, so one build names every
  failing file; the `lint` and `report` artifacts aren't published then.
  Jolt never changes the workspace: after a failed format check
  `.jolt/out/<config>/<task>/formatted/` holds the formatted files.
- **Caching.** A job's fingerprint covers its files' names and contents,
  the configuration files, the program's identity (a host program's hash,
  or the fingerprints of the jobs that build a task's program), `args`,
  `mode` and `stdin`. A clean job is cached, locally or on another
  machine; a failed one runs again in every build.
- **Reports.** Each job's JUnit report has one testsuite named after the
  task with one testcase per file, of classname `lint.check` or
  `lint.format`; a failed file has a failure whose message is
  `exit status <n>` or `not formatted`, with the program's output or the
  diff. The email report lists the failed files as failed tests.
- **Errors.** Evaluation errors naming the task and the location: `files`
  empty; `batch` less than 1; `${file}` inside a longer element of `args`
  in mode `check` with `stdin = false` and `batch` greater than 1; two
  files with the same `<name>`; a task that uses `rule.lint` twice (run
  another tool in a task of its own).
- **Presets.** `preset.lint.clang_format`, `preset.lint.shellcheck`,
  `preset.lint.ruff_check`, `preset.lint.ruff_format`, `preset.lint.gofmt`
  and `preset.lint.rustfmt` ([Builtin presets](builtin-presets.md#linters-and-formatters))
  set the params for those programs, which are builtin host programs.
  Change a job kind's resources with `resources lint.run { ... }`.

## rule.protobuf.cxx, rule.protobuf.go and rule.protobuf.rust

Generate C++, Go or Rust from `.proto` files with one `protobuf.generate` job
that runs protoc for all of `protos`; they compile nothing. A task assigns
the use to a result and passes it to a rule of the language, which
compiles the generated code: `pb = use rule.protobuf.cxx { ... }`, then
`use rule.cxx.library { use pb }`. Guide, with
an example: [Protocol buffers](../guide/protobuf.md).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `protos` | `protobuf.protos` | `list<path>` | required | The `.proto` files to generate code for; empty is an error naming the task. |
| `import_paths` | `protobuf.import_paths` | `list<path>` | the directories of `protos` (`p.dir`; for a `.proto` file a job produces, the directory that holds it in that job's output) | protoc's `-I` directories, to which the `incpaths` of the dependencies' `proto` artifacts are added. |
| `grpc` | `protobuf.grpc` | `bool` | `false` | Also generate gRPC services, for C++ and Go for each `.proto` file that declares a `service`. For C++ and Go, a `.proto` file a job produces is then an evaluation error naming the file and `grpc`. |
| `protoc` | `protobuf.protoc` | `tool` | `host.protoc` | The protoc that runs. |
| `grpc_cpp_plugin` | `protobuf.grpc_cpp_plugin` | `tool` | `host.grpc_cpp_plugin` | `rule.protobuf.cxx`: the gRPC plugin, run with `grpc = true`. |
| `module` | `go.module` (declared `from go.module`) | `path` | `"."`, the recipe's directory | `rule.protobuf.go`: the directory that holds `go.mod`, as for `rule.go.executable`; a directory of the workspace. |
| `package` | `protobuf.package` | `path` | required | `rule.protobuf.go`: the directory of the Go package the generated files belong to, relative to the recipe: `module` or a directory below it, else an evaluation error naming the task, the package and the module. |
| `protoc-gen-go` | `protobuf.protoc-gen-go` | `tool` | `host.protoc-gen-go` | `rule.protobuf.go`: Go's plugin. |
| `protoc-gen-go-grpc` | `protobuf.protoc-gen-go-grpc` | `tool` | `host.protoc-gen-go-grpc` | `rule.protobuf.go`: Go gRPC's plugin, run with `grpc = true`. |
| `protoc-gen-prost` | `protobuf.protoc-gen-prost` | `tool` | `host.protoc-gen-prost` | `rule.protobuf.rust`: prost's plugin. |
| `protoc-gen-tonic` | `protobuf.protoc-gen-tonic` | `tool` | `host.protoc-gen-tonic` | `rule.protobuf.rust`: tonic's gRPC plugin, run with `grpc = true`. |

| Rule | Result fields |
| --- | --- |
| `rule.protobuf.cxx` | `sources`: the `.pb.cc` (and, with gRPC, the `.grpc.pb.cc` of each `.proto` file with a service) files; `headers`: the `.pb.h` (and `.grpc.pb.h`) files; `incpaths`: their directory |
| `rule.protobuf.go` | `sources`: `<package>/<name>.pb.go` (and, with gRPC, `<name>_grpc.pb.go` for each `.proto` file with a service), by their paths below the module |
| `rule.protobuf.rust` | `dir`: the directory `rust/` of the generated `.rs` files, one per protobuf package (`<package>.rs`, and `<package>.tonic.rs` with gRPC), for `rule.rust.executable`'s and `rule.rust.test`'s `generated` |

| Artifact | Fields | Transitive |
| --- | --- | --- |
| `proto` | `files`: `protos`; `incpaths`: `import_paths` | yes, except through a private dependency |

A `.proto` file's imports resolve only against the task's own import paths
and the `incpaths` of the `proto` artifacts it sees; importing a `.proto`
file of another task that no such artifact publishes fails the job with
protoc's error naming the import.

The fingerprint of a `protobuf.generate` job covers its `.proto` files,
those of its dependencies' `proto` artifacts and those below its import
paths, which it may import, the params, and the identities of protoc and
of the plugins it runs.

## rule.flatbuffers.cxx, rule.flatbuffers.go and rule.flatbuffers.rust

Generate C++, Go or Rust from FlatBuffers schemas with one
`flatbuffers.generate` job that runs flatc for all of `schemas`; they
compile nothing. A task assigns the use to a result and passes it to a rule
of the language. Guide, with an example: [FlatBuffers](../guide/flatbuffers.md).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `schemas` | `flatbuffers.schemas` | `list<path>` | required | The `.fbs` files to generate code for; empty is an error naming the task. |
| `include_paths` | `flatbuffers.include_paths` | `list<path>` | the directories of `schemas` (`s.dir`; for a schema a job produces, the directory that holds it in that job's output) | flatc's `-I` directories, to which the `incpaths` of the dependencies' `flatbuffers` artifacts are added. |
| `grpc` | `flatbuffers.grpc` | `bool` | `false` | Also generate gRPC services (`--grpc`; flatc writes none for Rust). For C++ and Go, a schema a job produces is then an evaluation error naming the schema and `grpc`; for Go, so is a schema whose namespace's last element isn't the Go package's name. |
| `flags` | `flatbuffers.flags` | `list<string>` | `[]` | More flatc options, after Jolt's, as `--gen-object-api`. |
| `flatc` | `flatbuffers.flatc` | `tool` | `host.flatc` | The flatc that runs. |
| `package` | `flatbuffers.package` | `path` | required | `rule.flatbuffers.go`: the directory of the Go module the generated files belong to, relative to the recipe; the generated Go, one file per schema (`--gen-onefile`), is in the package named after its last element (`--go-namespace`), which `flags` can override. |

| Rule | Result fields |
| --- | --- |
| `rule.flatbuffers.cxx` | `sources`: the `.grpc.fb.cc` files with gRPC (none without); `headers`: the `<name>_generated.h` (and `.grpc.fb.h`) files; `incpaths`: their directory |
| `rule.flatbuffers.go` | `sources`: `<package>/<name>_generated.go` (and `<service>_grpc.go` for each `rpc_service` with gRPC), by their paths below the module |
| `rule.flatbuffers.rust` | `dir`: the directory `rust/` of the generated `<name>_generated.rs` files, for `rule.rust.executable`'s and `rule.rust.test`'s `generated` |

| Artifact | Fields | Transitive |
| --- | --- | --- |
| `flatbuffers` | `files`: `schemas`; `incpaths`: `include_paths` | yes, except through a private dependency |

The fingerprint of a `flatbuffers.generate` job covers its schemas, those
of its dependencies' `flatbuffers` artifacts and the `.fbs` files below
its include paths, which they may include, the params, and the identity of
flatc.

## rule.oci.pull

Fetches a container image from a registry, pinned by its digest, with one
`oci.pull` job, which Jolt runs itself, without a command or sandbox, and
publishes it as an OCI image archive (a tar file in the standard image
layout). Use it for the base image of a `rule.oci.build`, or for an image
that a configuration's jobs run in. Guide: [Container images](../guide/containers.md).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `image` | `oci.image` | `string` | required | The repository with its registry: `<registry>/<repository>`, such as `docker.io/library/busybox`. |
| `digest` | use block only | `string` | required | The digest of the image manifest or index: `sha256:` and 64 lower-case hex characters. |
| `name` | use block only | `string` | `""`, which is `image` | The name Dockerfiles of other tasks use in `FROM`, such as `busybox:1.36`. |
| `platform` | use block only | `string` | `""`, which is the configuration's `<os>/<arch>` | The platform picked from an index: `<os>/<arch>[/<variant>]`. |
| `platforms` | `oci.platforms` | `list<string>` | `[]` | When not empty, the images of these platforms are pulled, as an image index, for a `rule.oci.build` with the same `platforms`. |

`name`, `digest` and `platform` identify the image the use pulls, so they
come only from its own use block and their defaults: neither a task-scope
`oci.name`, `oci.digest` or `oci.platform` nor what an earlier unassigned
`rule.oci.pull` provided there reaches them.

| Artifact | Fields | Transitive |
| --- | --- | --- |
| `image` | `archive`: `[<task>.oci.tar]`; `digest`: `[<task>.digest]`, a file holding the digest of the image manifest; `name`; `image`, the `image` param, which `rule.k8s.images` writes; `platform` | no |

The fingerprint covers `image`, `digest` and `platform`, not `name`.

It also provides the image's fields as a result for the later use lines
of its task: `archive` (the path of `<task>.oci.tar`), `name`, `digest`
(the path of `<task>.digest`) and `platform`.

- Without an assigned result they are `oci.archive`, `oci.name`,
  `oci.digest` and `oci.platform` in task scope, which a later
  `rule.oci.build` receives: it gets the pulled image's platform. A later
  `rule.oci.pull` gets none of them.
- A later `rule.oci.build` of the task finds the pulled image under its
  name in `FROM` either way, assigned or not, and its job waits for the
  pull's.
- Two pulls of one task under one name are an error naming both use
  lines.
- A task has one `image` artifact: a second unassigned pull replaces the
  first's image with its own, so the first pull's job runs only if a job
  that runs reads its image.

## rule.oci.build

Assembles a container image from a Dockerfile, without a container
runtime such as Docker: one `oci.build` job per stage the target stage
needs, which Jolt runs itself. Each `RUN` instruction is a job of its own,
of the kind `oci.run`, which runs its command in the sandbox with the
stage's file system as its root; the stage's `oci.build` job waits for
them ([RUN steps](../guide/containers.md#run-steps)). Guide: [Container images](../guide/containers.md).

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `source` | `oci.source` | `string` | `"Dockerfile"` | The Dockerfile's path, relative to the recipe, or its text if it has a newline; a workspace path only. |
| `context` | `oci.context` | `path` | `"."` | The directory `COPY` and `ADD` read: a workspace directory, a directory of a direct dependency's artifact, or one a job of the task produces, such as `t.dir` of `t = use rule.tree`. |
| `buildargs` | `oci.buildargs` | `map<string, string>` | `{}` | Values of the Dockerfile's `ARG`s. |
| `labels` | `oci.labels` | `map<string, string>` | `{}` | Labels added to the image's configuration. |
| `annotations` | `oci.annotations` | `map<string, string>` | `{}` | Annotations added to the image's manifest. |
| `target` | `oci.target` | `string` | `""`, the last stage | The stage to build. |
| `platform` | `oci.platform` | `string` | `""`, which is the configuration's `<os>/<arch>` | The image's platform. |
| `tags` | `oci.tags` | `list<string>` | `[]`, which is `[<task name>]` | The image's tags; an empty list set by the task is an error. |
| `compression` | `oci.compression` | `enum { off, gz, bz2, xz, zst, lz4 }` | `off` | Compresses the whole archive with gzip, bzip2, xz, zstd or lz4: `<task>.oci.tar.<compression>`. |
| `extract` | `oci.extract` | `bool` | `false` | Publish the root file system `rootfs/` instead of an archive. |
| `squash` | `oci.squash` | `bool` | `false` | Merge the layers that the target stage adds on top of its base image into one; the base image's layers stay as they are. |
| `platforms` | `oci.platforms` | `list<string>` | `[]` | When not empty, such as `["linux/amd64", "linux/arm64"]`: build the image once per platform and publish one archive that holds an image index with one image per platform. Each `FROM` needs a base image for each platform. An error with `oci.platform` set too, and with `oci.extract = true`. |

| Artifact | Fields | Transitive |
| --- | --- | --- |
| `image` | `archive`: `[<task>.oci.tar]` (or `.oci.tar.<compression>`), or with `oci.extract`, `rootfs`: `[rootfs/]`; `digest`: `[<task>.digest]`; `tags`; `platform`, or with `oci.platforms`, `platforms` instead | no |

`FROM` names `scratch`, an earlier stage, an image of a direct
dependency (the `name` of a pulled image or a tag of a built one), or the
name of an image a `rule.oci.pull` on an earlier use line of the same
task pulls. Two direct dependencies that publish images under the same
name are an error naming the image and both tasks. A task that pulls an
image and builds one publishes the built image, whichever use line comes
first: its image artifact is the build's, without a `name`.

`source` takes a workspace path only: a path that a job produces is an
error naming the rule, the param and the line. `context` may be a
directory that a job produces or a dependency publishes. It is then read
from that job's output, which the `oci.build` jobs wait for; their
fingerprint covers that job's fingerprint and the context's path within
its output, and its `.dockerignore` applies as a workspace context's
does.

## rule.oci.push

Uploads images to a registry, with one `oci.push` job per image, which
Jolt runs itself. Guide: [Container images](../guide/containers.md).

The rule pushes each image archive of `archive`:

- By default, those are the archives of the `image` artifacts of the
  task's `requires`.
- A task pushes an image it builds itself by setting `archive` from the
  result of an earlier use line, as `img = use rule.oci.build` and
  `use rule.oci.push { archive = [img.archive] }`: the push job waits for
  the build.
- After an unassigned `rule.oci.pull` or `rule.oci.build` of the same
  task, which provides `oci.archive`, `archive` defaults to the task's own
  image instead, the one its `image` artifact holds, and doesn't receive
  that `oci.archive`.
- Having no image to push, because the task requires no task with an image
  artifact, doesn't set `archive` and pulls or builds no image of its own
  before the push, is an error naming the task.

A push is an action, not a result to reuse: a push job is never looked up
in a cache and publishes nothing. It runs in every build that requests
the task.

| Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `refs` | `oci.refs` | `list<string>` | `[]`, which is the tags of each image | The references to push to: `<registry>/<repository>:<tag>`. |
| `archive` | `oci.archive` | `list<path>` | the task's own image after an unassigned pull or build of the task; otherwise the archives of the `image` artifacts of the task's `requires` | The OCI image archives to push. |

Credentials come from the registry's `auths` entry (`auth` or
`identitytoken`) in `$DOCKER_CONFIG/config.json`, or else
`~/.docker/config.json`; credential helpers aren't run. It exports no
artifact.

## Kubernetes rules

These rules produce and check Kubernetes manifests, the YAML descriptions
of the objects to deploy to a cluster. Guide:
[Kubernetes](../guide/kubernetes.md).

| Rule | Does |
| --- | --- |
| `rule.k8s.manifests` | Publishes YAML files as manifests. |
| `rule.helm.template` | Renders a Helm chart into manifests with `helm template`. |
| `rule.kustomize.build` | Builds a kustomization into manifests with `kustomize build`. |
| `rule.k8s.images` | Pins the images that manifests name to the digests of the images the build made or pulled. |
| `rule.k8s.validate` | Checks manifests against the schemas of a Kubernetes version. |
| `rule.helm.pull` | Fetches a Helm chart pinned by its digest. |

`rule.k8s.manifests`, `rule.helm.template`, `rule.kustomize.build` and
`rule.k8s.images` publish the artifact `manifests`, whose field `file` is
one YAML stream `<task>.yaml`, each document a Kubernetes object after a
line `---`, and provide `manifests`, that path in a list.

- A later `rule.k8s.images` or `rule.k8s.validate` of the task receives
  it as `k8s.manifests`; without one they read the `manifests` artifacts
  of the task's direct dependencies.
- A task has one `manifests` artifact: two unassigned use lines that both
  produce manifests are an error naming both, unless the later one reads
  the earlier one's, as `rule.k8s.images` does.
- Every document must be a mapping with `apiVersion`, `kind` and
  `metadata.name`; a `List` isn't split.

| Rule | Param | Task-scope address | Type | Default | Meaning |
| --- | --- | --- | --- | --- | --- |
| `rule.k8s.manifests` | `files` | `k8s.files` | `list<path>` | required | The YAML files whose documents it publishes, in order; empty and comment-only documents are left out. |
| `rule.k8s.images` | `manifests` | `k8s.manifests` | `list<path>` | the task's own, else its direct dependencies' | The manifests whose pod templates' images it pins. |
| `rule.k8s.images` | `repositories` | `k8s.repositories` | `map<string, string>` | `{}` | For an image reference, the repository to write instead of the image's own. |
| `rule.k8s.images` | `strict` | `k8s.strict` | `bool` | `false` | Whether an image no dependency's image matches is an error, not a warning. |
| `rule.k8s.validate` | `manifests` | `k8s.manifests` | `list<path>` | as for `rule.k8s.images` | The manifests to validate. |
| `rule.k8s.validate` | `schemas` | `k8s.schemas` | `path` | required | A directory of the OpenAPI v3 documents of a Kubernetes version (`*_openapi.json`, as `api/openapi-spec/v3`). |
| `rule.k8s.validate` | `crds` | `k8s.crds` | `list<path>` | `[]` | YAML files of CustomResourceDefinitions. |
| `rule.k8s.validate` | `strict` | `k8s.strict` | `bool` | `true` | Whether a field the schema doesn't define is an error. |
| `rule.k8s.validate` | `allow_unknown` | `k8s.allow_unknown` | `list<string>` | `[]` | `<apiVersion>/<kind>` or `<apiVersion>/*` whose documents aren't validated. |
| `rule.helm.template` | `chart` | `helm.chart` | `path` | `"."` | The chart directory, holding `Chart.yaml`: of the workspace or of a dependency's artifact. |
| `rule.helm.template` | `release` | `helm.release` | `string` | `""`, the task's name | The release name. |
| `rule.helm.template` | `namespace` | `helm.namespace` | `string` | `"default"` | The release's namespace. |
| `rule.helm.template` | `values` | `helm.values` | `list<path>` | `[]` | Values files, applied in order. |
| `rule.helm.template` | `set` | `helm.set` | `map<string, string>` | `{}` | Values as strings (`--set-string`), in key order, after `values`. |
| `rule.helm.template` | `kube_version` | `helm.kube_version` | `string` | required | The Kubernetes version, `<major>.<minor>[.<patch>]`. |
| `rule.helm.template` | `api_versions` | `helm.api_versions` | `list<string>` | `[]` | More API versions for `Capabilities.APIVersions`. |
| `rule.helm.template` | `include_crds` | `helm.include_crds` | `bool` | `true` | Whether the chart's CRDs are rendered. |
| `rule.helm.template` | `hooks` | `helm.hooks` | `bool` | `true` | Whether hook resources are rendered. |
| `rule.helm.template` | `args` | `helm.args` | `list<string>` | `[]` | More arguments to `helm template`; not `--repo`, `--dependency-update`, `--output-dir`, `--post-renderer`, `--namespace`, `--kube-version` or `--values` (`-f`). |
| `rule.kustomize.build` | `dir` | `kustomize.dir` | `path` | `"."` | The kustomization's directory. |
| `rule.kustomize.build` | `inputs` | `kustomize.inputs` | `list<path>` | `[]`, every file below `dir` | The files the build may read, as `glob("../../base/**") + glob("**")` for an overlay. |
| `rule.kustomize.build` | `args` | `kustomize.args` | `list<string>` | `[]` | More arguments to `kustomize build`; not `--enable-helm`, `--enable-alpha-plugins`, `--enable-exec` or `--output` (`-o`). |
| `rule.helm.pull` | `chart` | use block only | `string` | required | `oci://<registry>/<repository>`, or `<repository URL>/<name>`. |
| `rule.helm.pull` | `version` | use block only | `string` | required | The chart's exact version. |
| `rule.helm.pull` | `digest` | use block only | `string` | required | `sha256:<hex>`: of the OCI manifest for `oci://`, else of the `.tgz`. |

| Rule | Artifact | Fields | Transitive |
| --- | --- | --- | --- |
| `rule.k8s.manifests`, `rule.k8s.images`, `rule.helm.template`, `rule.kustomize.build` | `manifests` | `file`: `<task>.yaml` | no |
| `rule.k8s.validate` | `validate` | `file`: `<task>.validated`, empty | no |
| `rule.helm.pull` | `chart` | `archive`: `<name>-<version>.tgz`; `dir`: `chart/`, the chart unpacked; `name`; `version`; `digest` | no |

Jolt performs `k8s.manifests`, `k8s.images`, `k8s.validate` and
`helm.pull` itself, without a command or a sandbox; no job gets network
access. `helm.template` runs `${host.helm} template <release> <chart>
--namespace <namespace> --kube-version <kube_version>`, then
`--api-versions`, `--include-crds`, `--no-hooks`, `-f` and
`--set-string` as the params say, then `args`, with `HOME`,
`HELM_CACHE_HOME`, `HELM_CONFIG_HOME` and `HELM_DATA_HOME` empty
directories of the job; `kustomize.build` runs `${host.kustomize} build
<dir>` then `args` in the root of the task's workspace. Their standard
output is the manifests; their standard error is shown after the job's
line. Neither uses a C/C++ toolchain.

`rule.k8s.images` replaces each image field of a pod template
(`containers`, `initContainers` and `ephemeralContainers` of a Pod, of
`spec.template.spec` of a Deployment, ReplicaSet, StatefulSet, DaemonSet,
Job, ReplicationController and PodTemplate, and of
`spec.jobTemplate.spec.template.spec` of a CronJob) that equals a tag of a
built image or the `name` of a pulled one of a direct dependency with
`<repository>:<tag>@<digest>`, every other byte of the document kept.
`rule.k8s.validate` checks each document against the schema of its
`apiVersion` and `kind`, from `schemas` or a served version of a
CustomResourceDefinition of `crds` or of the manifests, and reports every
error with the document's file, position, kind, namespace and name and
the field's path. A workspace chart whose `Chart.yaml` lists dependencies
is rendered from a copy in `${tmp}/chart`, with the charts of its
`jolt.helm.lock` staged in `charts/` by `helm.pull` jobs (see
[jolt generate helm.lock](cli.md#jolt-generate-helmlock)).

## Builtin host programs

A host program is a program installed on the machine that runs a job,
which a rule uses with `use host.<name>`. A workspace defines its own in
a `*.rules` file
([Host programs](../rules/tools-and-hosts.md#host-programs)); Jolt
defines these, so that the builtin rules and your own rules can use them
without a definition. In a definition, `dirs` lists directories that jobs
using the program may also read, such as cmake's modules; a relative path
is relative to the directory of the program's executable. Where no directory
matches cmake's and ctest's, as with Homebrew's CMake, their jobs read
`../share/cmake`.

On macOS, Homebrew keeps each program in a directory of its own and links
it, and its data, from `/opt/homebrew/bin` and `/opt/homebrew/share`. Jobs
that use such a program may read the directories of `/opt/homebrew/share`
that its `dirs` name, too: for `../share/aclocal*`, for example,
`/opt/homebrew/share/aclocal`, with the macro files that every installed
package links there.

| Name | Definition |
| --- | --- |
| `cmake` | `host cmake { dirs = ["../share/cmake-*"] }` |
| `ctest` | `host ctest { dirs = ["../share/cmake-*"] }` |
| `ninja` | `host ninja` |
| `make` | `host make` |
| `autoreconf`, `autoconf`, `autoheader`, `autom4te` | `host <name> { dirs = ["../share/autoconf"] }` |
| `aclocal`, `automake` | `host <name> { dirs = ["../share/automake-*", "../share/aclocal*"] }` |
| `libtoolize` | `host libtoolize { dirs = ["../share/libtool", "../share/aclocal"] }` |
| `m4` | `host m4` |
| `meson` | `host meson { dirs = ["../lib/python*"] }`; its jobs may also read and run the interpreter its `#!` line names, with that interpreter's `lib/<name>*` directories |
| `protoc` | `host protoc { dirs = ["../include"] }`, with the well-known types |
| `grpc_cpp_plugin` | `host grpc_cpp_plugin` |
| `protoc-gen-go` | `host protoc-gen-go` |
| `protoc-gen-go-grpc` | `host protoc-gen-go-grpc` |
| `protoc-gen-prost` | `host protoc-gen-prost` |
| `protoc-gen-tonic` | `host protoc-gen-tonic` |
| `flatc` | `host flatc` |
| `doxygen` | `host doxygen`, unless the workspace defines it, which it may |
| `dot` | `host dot { dirs = ["../lib"] }`, with its plugins, unless the workspace defines it, which it may |
| `helm` | `host helm`, unless the workspace defines it, which it may |
| `kustomize` | `host kustomize`, unless the workspace defines it, which it may |
| `clang-format` | `host clang-format`, unless the workspace defines it, which it may |
| `shellcheck` | `host shellcheck`, unless the workspace defines it, which it may |
| `ruff` | `host ruff`, unless the workspace defines it, which it may |
| `gofmt` | `host gofmt`, unless the workspace defines it, which it may |
| `rustfmt` | `host rustfmt`, unless the workspace defines it, which it may |

## Artifacts any task can export

A task can define artifacts of its own with `export <name> { ... }`, with
any name and fields
([Named artifacts and dependencies](../language/artifacts.md)). Besides
adding to its rules' artifacts, a task can export these three, whose names
and fields Jolt itself reads:

| Artifact | Fields | See |
| --- | --- | --- |
| `bin` | `program` (one file), `programs` (a map from name to one file), `files` | [Tools](../rules/tools-and-hosts.md#tools) |
| `toolchain` | `kind` (`gcc`, `clang`, `msvc`); gcc and clang: `cc`, `cxx`, `ar`, optional `sysroot`; optional coverage tools ([Code coverage](#code-coverage)): `gcov` for gcc, `llvm_profdata` and `llvm_cov` for clang; gcc and clang: optional `clang_tidy`, which [`rule.cxx.tidy`](#rulecxxtidy) runs, and optional `runtime_libpaths`, the directories of the shared libraries its programs need when a job runs them; gcc and clang: optional `objcopy`, and for macOS `dsymutil` and `strip`, which [`cxx.split_debug`](#split-debug-information) runs; msvc: `cl`, `link`, `lib`, `incpaths`, `libpaths` | [A toolchain from a task](../guide/configurations.md#a-toolchain-from-a-task) |
| `env` | `NAME = "value"` and `LIST += [...]` entries | [Environment variables from a task](../guide/configurations.md#environment-variables-from-a-task) |
