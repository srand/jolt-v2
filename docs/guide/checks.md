# Checks: asking the toolchain

This page is about recipes that depend on what the compiler and its
libraries offer: whether a header exists, whether the C library has a
function, how large a type is, whether the compiler knows a flag. Read it
when you port a project that has a `configure` script, a `meson.build`
with `cc.has_header(...)` calls or a CMake file with `check_include_file`,
or when one source tree must build for targets that differ. It builds on
[C and C++](cxx.md) and on
[Configurations and toolchains](configurations.md).

Example: `examples/checks` in the Jolt repository asks every kind of question on this page, writes the answers into a `config.h`, and builds a library that uses zlib only where the checks find it.

## What a check is

A **check** is a question that a recipe asks the toolchain while its task
is evaluated. You write it as a function call, and get an ordinary value
back:

```jolt
# net/jolt.build
task net {
  use rule.cxx.library
  let epoll = cc.has_header("sys/epoll.h")
  cxx.sources = ["net.c"] + (epoll ? ["epoll.c"] : ["poll.c"])
  cxx.defines = epoll ? ["HAVE_EPOLL=1"] : []
}
```

`cc.has_header("sys/epoll.h")` is `true` when the C compiler of the
task's configuration finds the header `sys/epoll.h`. Here the answer
decides which source file the library is built from and whether its
sources see the define `HAVE_EPOLL`. On Linux `net` compiles `net.c` and
`epoll.c`; for a target without epoll, `net.c` and `poll.c`.

To answer, Jolt writes a tiny source file (for this check, the one line
`#include <sys/epoll.h>`), and runs the compiler on it in a job of its
own, a **check job**. The first build that asks prints the job's line:

```console
$ jolt build net
succeeded net@linux-amd64-gcc cxx.check cc.has_header("sys/epoll.h") = true (0.1 s)
succeeded net@linux-amd64-gcc cxx.compile net.c.o (0.2 s)
...
```

The line names the call and its answer, and the task whose evaluation
asked first.

Three things distinguish a check from a `configure` script:

- **The answer is cached, like every job's output.** A check job has a
  fingerprint (see [Caching and fingerprints](../caching.md)) and its
  answer is stored in the local cache and the shared cache under it. The
  next build, another task, another workspace and another machine that
  shares the cache get the answer without running the compiler, and
  print no line for it. A project with 200 checks asks each question once
  per toolchain, not once per build tree.
- **The answer is the target's.** A check compiles, and at most links;
  it never runs a program it built. So `cc.sizeof("long")` is 4 when you
  cross-compile for 64-bit Windows on a Linux machine, where it would be
  8 for the machine itself. A `configure` script needs a cache file of
  hand-written answers for that case.
- **The answer is about the toolchain, not about your task.** A check's
  compile doesn't get the task's `cxx.flags`, `cxx.defines` or include
  directories, nor the presets it applies or the headers of the tasks it
  requires. It gets the configuration's compiler, target and sysroot and
  what the call itself names. The same call therefore has the same
  answer in every task, which is what allows the answer to be shared.

## cc and cxx

Every check function exists twice: `cc.<name>(...)` compiles its check as
C, and `cxx.<name>(...)` as C++. Use the one that matches the code that
depends on the answer: a C++ header such as `<atomic>` is found by
`cxx.has_header("atomic")` and not by `cc.has_header("atomic")`.

Because `cc` names the check functions, a task or rule that calls one
can't also have a param, a `let` or a result symbol called `cc`: Jolt
reports an error that names both places.

## The check functions

Each returns a `bool` unless the table says otherwise.

| Call | The answer | How it is found |
| --- | --- | --- |
| `cc.has_header("sys/epoll.h")` | the preprocessor finds the header | preprocesses `#include <sys/epoll.h>` |
| `cc.check_header("sys/epoll.h")` | the header can also be used | compiles that line |
| `cc.has_header_symbol("fcntl.h", "O_CLOEXEC")` | the header declares the symbol: a macro, a function, a variable or an enumerator | compiles a function that names the symbol, unless it is a macro |
| `cc.has_function("strlcpy")` | a program that takes the function's address links | links |
| `cc.has_type("struct timespec", includes = ["time.h"])` | the type exists | compiles `sizeof(<type>)` |
| `cc.has_member("struct stat", "st_mtim", includes = ["sys/stat.h"])` | the struct has the member | compiles `sizeof(((<type> *)0)-><member>)` |
| `cc.sizeof("long")` | an `int`: the size of the type in bytes, or -1 if the type doesn't compile | compiles, and reads the value from the object file |
| `cc.alignment("double")` | an `int`: the type's alignment, or -1 if the type doesn't compile | the same |
| `cc.endian()` | a `string`: `"little"` or `"big"`, the target's byte order | the same |
| `cc.compiles(source)` | the source compiles to an object | compiles |
| `cc.links(source)` | the source also links into a program | links |
| `cc.has_argument("-fno-plt")` | the compiler accepts the flag | compiles an empty source with it, with unknown options as errors |
| `cc.has_link_argument("-Wl,--as-needed")` | the linker accepts the flag | links an empty program with it, with linker warnings as errors |
| `cc.has_library("rt")` | the linker finds the library | links an empty program with `-lrt` |

Some of these deserve a closer look.

### has_header or check_header

`cc.has_header` only preprocesses, so it is the cheapest check and says
that the file is there. A few headers are there and still can't be
compiled alone, because they need another header first, or because they
fail on this target. `cc.check_header` compiles the header and is `false`
for those. When a header needs another one first, name it with
`includes`:

```jolt
let have_if = cc.check_header("net/if.h", includes = ["sys/socket.h"])
```

### has_function

`cc.has_function("strlcpy")` answers "do the libraries a program links
with have this function?". Without `includes` and `prefix`, the check
declares the function itself, as a `configure` script does, so the answer
doesn't depend on which header declares it.

With `includes` or `prefix`, those declare the function, and the answer
becomes "can a program written against these headers use it?":

```jolt
let have_strlcpy = cc.has_function("strlcpy", includes = ["string.h"])
```

That is the stricter question. On a C library that has the function but
declares it only when a feature macro is defined, the first form is
`true` and the second `false` until you add the macro to `defines`.

A function that exists only as a compiler builtin or only as a macro is
`false`: the check takes the function's address, which neither has.

To ask whether a **library** has a function, say which one with
`requires`; see [Named arguments](#named-arguments).

### sizeof, alignment and endian

These return values, not yes or no, and they are the values of the
configuration's target:

```jolt
task wire {
  use rule.cxx.library
  cxx.sources = ["wire.c"]
  cxx.defines = ["SIZEOF_LONG=${cc.sizeof("long")}"] + (cc.endian() == "big" ? ["WORDS_BIGENDIAN=1"] : [])
}
```

No program runs to find them. The check compiles a source whose object
file holds the value as bytes that Jolt reads back, which works the same
when the object is for another processor.

`cc.sizeof` and `cc.alignment` are -1 for a type that doesn't compile, as
in Meson, so a define such as `SIZEOF_INT128=-1` tells the sources that
the type is missing. A recipe itself can't compare with -1: the language
has no negative number literals and no `<`. To decide something in the
recipe, ask whether the type exists:

```jolt
cxx.defines = cc.has_type("__int128") ? ["HAVE_INT128=1", "SIZEOF_INT128=${cc.sizeof("__int128")}"] : []
```

### compiles and links

When no other function asks your question, write the source yourself:

```jolt
let have_tls = cc.compiles("static _Thread_local int x; int main(void) { return x; }")
```

`cc.compiles` stops at the object file; `cc.links` also links a program,
which is what you need when the question is about a library or a symbol.

A longer source reads better in a file. Give the file as a **path**
rather than a string: a string is always the source's text.

```jolt
task probe {
  let src: path = "checks/atomic.cpp"
  let atomics = cxx.links(src)
  ...
}
```

The file's content counts in the check's fingerprint, so editing it asks
the question again. A path that names no file in the workspace is an
error.

### has_argument and has_link_argument

Compilers differ in which options they know, and a compiler usually only
warns about an option it doesn't know. These checks make that an error,
so that the answer is reliable:

```jolt
cxx.flags = [for f in ["-fno-plt", "-fstack-clash-protection"] if cc.has_argument(f): f]
```

One case needs care with gcc: it accepts every `-Wno-<something>`
silently and only complains about it when another diagnostic appears. For
gcc, Jolt therefore tests `-Wno-<x>` by asking about `-W<x>`.

Flags are toolchain-specific, as `cxx.flags` are: with msvc you ask about
`/permissive-`, not about `-fno-plt`.

## Named arguments

Every check function takes these optional named arguments after its own:

| Argument | Type | What it does |
| --- | --- | --- |
| `includes` | `list<string>` | each gives a line `#include <name>` at the start of the check's source |
| `prefix` | `string` | text placed after those lines and before the check's own, for example `"#define _GNU_SOURCE"` |
| `defines` | `list<string>` | given to the compiler as `cxx.defines` are: `["_GNU_SOURCE", "N=1"]` |
| `flags` | `list<string>` | given to the compiler as `cxx.flags` are |
| `std` | a value of `cxx.c_std` for `cc`, of `cxx.std` for `cxx` | the language standard; by default that param's default |
| `requires` | a list of system libraries, each written `syslib.<name>` | the check compiles and links with them, as a task that requires them does |
| `ldflags` | `list<string>` | given to the linker; only for the checks that link: `has_function`, `links`, `has_link_argument`, `has_library` |

A named argument the function doesn't have, `ldflags` for a check that
doesn't link, a value of the wrong type and an entry of `requires` that
isn't a system library are errors that name the argument and where it is
written.

`requires` is how a check learns about a library that isn't part of the
toolchain. With the system library `z` declared as on
[System libraries](system-libraries.md):

```jolt
# rules/system.rules
syslib z { libs = ["z"] }
```

```jolt
task archive {
  use rule.cxx.library
  let zlib = cc.has_function("deflate", requires = [syslib.z])
  requires    = zlib ? [syslib.z] : []
  cxx.sources = ["archive.c"] + (zlib ? ["deflate.c"] : [])
  cxx.defines = zlib ? ["HAVE_ZLIB=1"] : []
}
```

`cc.has_function("deflate")` alone is `false`: the C library has no
`deflate`. With `requires = [syslib.z]` the check links with `-lz` and is
`true` where zlib is installed. The task then requires the library and
compiles its zlib code only in that case. A system library that
pkg-config describes (`pkg_config = "..."`) works the same way: the check
gets its compile flags and its libraries.

Only system libraries can be named. A check can't require one of your
tasks: it would have to wait for that task to build, and its answer would
no longer be about the toolchain.

## Where a check can be called

A check needs a configuration, because the answer depends on the
toolchain. It can therefore be called wherever an expression is evaluated
for one task: in a task's body with its `use`, `file`, `export` and
`switch` blocks, in the task bodies of a class or component, in a preset
that a task or its configuration applies, and in a rule's body and the
defaults of its params.

It can't be called in `jolt.workspace`, in a `config` block or in the
definition of a toolchain, a host program or a system library. There is
no task there, so no configuration to ask:

```
jolt.workspace:12:15: cc.has_header is a check, which needs the configuration of a task instance: a check is called in a task or in a rule, not here
```

A check's arguments are ordinary values and may come from other checks,
from params and from `config.*`. They can't hold placeholders such as
`${out}`, which only have a value inside a job.

## The results are ordinary values

Jolt derives nothing from a check's arguments. Where a `configure` script
defines `HAVE_SYS_EPOLL_H` for you, a recipe names the define itself, as
in Meson:

```jolt
cxx.defines = cc.has_function("strlcpy") ? ["HAVE_STRLCPY=1"] : []
requires    = cc.has_library("rt") ? [syslib.rt] : []
```

A result can be compared, be the condition of `? :` and of a
comprehension's `if`, be the subject of a `switch` and be inserted into a
string with `${...}`. It can decide a task's `requires`, the values of
its params, the rules it uses and the jobs they declare.

Projects with many checks usually want them in a header, `config.h`,
rather than on every compile's command line. `rule.cxx.config` writes
one from a map of names and values; see
[C and C++](cxx.md#a-configuration-header).

## When a check is asked again

A check job's fingerprint covers the function, the language, the
standard, every argument, the whole source it compiles and the
toolchain's identity: the compiler, its target, its default include
directories and the runtime files it links. For a check that names
libraries (`cc.has_library`, `requires`) it also covers each library's
file, or that there is none. It doesn't cover the task, the recipe or
where the call is written.

So the question is asked again exactly when the answer could differ: for
another compiler or another target, after the toolchain or its sysroot
changed, and after a library that the check names was installed, updated
or removed. Editing a recipe, renaming a task or moving the call asks
nothing again.

A task's [kept evaluation](../caching.md#kept-evaluations) records the
checks it read. While their fingerprints are what they were, the next
build uses the kept evaluation and doesn't even look the checks up.
`jolt build -vv` says when a check is the reason a task is evaluated
again:

```console
$ jolt build -vv net
kept: net@linux-amd64-gcc: evaluated because the check cc.has_header("sys/epoll.h") is another job: the toolchain, or what the check compiles and links with, changed
```

## When a check surprises you

A wrong answer is nearly always a check that failed for a reason other
than the one you asked about: a missing `includes` entry, a typo in a
type name, a feature macro that isn't defined. Two tools show what
happened.

`jolt inspect` lists the checks a task read, with their answers:

```console
$ jolt inspect net
...
Checks
  cc.has_header("sys/epoll.h") = true
...
```

And every check job that runs writes a log, as `configure` writes
`config.log`. It holds the source that was compiled, the command, what
the compiler and the linker printed, and the result. The logs of a build
are in `.jolt/log/<time of the build>/<configuration>/cxx.check/`:

```
check.c:
    #include <sys/kqueue.h>
command: /usr/bin/gcc -x c -std=c17 -O0 -E /jolt/tmp/check.c -o /jolt/tmp/check.i
output:
/jolt/tmp/check.c:1:10: fatal error: sys/kqueue.h: No such file or directory
    1 | #include <sys/kqueue.h>
      |          ^~~~~~~~~~~~~~
compilation terminated.
result: false
```

`/jolt/tmp` is the job's temporary directory in its sandbox: the source
file exists only while the job runs, which is why the log repeats it.

The log is also part of the check's artifact in the cache, so it can be
read for an answer that another machine computed.

### An answer of false is not a failure

A source that the compiler rejects, or a program that the linker rejects,
is the answer `false` (or -1 for a size). The build goes on, and what the
compiler printed stays in the log.

A check **fails** only when it couldn't be performed: the compiler can't
be started, it crashes or is killed, the sandbox can't be set up, or the
job is cancelled. Then there is no answer, nothing is cached, and the
build fails for each task that read the check, with an error that names
the task, the call and where it is written:

```
net/jolt.build:3:15: net@linux-amd64-gcc: the check cc.has_header("sys/epoll.h") has no result: its command was killed by signal 9
```

That distinction matters: a compiler that ran out of memory must not
leave "this header doesn't exist" in a cache that every machine shares.

## How checks run in a build

Checks are jobs of the build like compiles. They run in the sandbox, are
counted against the CPU limit (`-j`), and with `--remote` they run on a
worker.

Within one task, the calls whose arguments are all written out as
literals start together when the task's evaluation begins, and run in
parallel; the evaluation then reads each answer as it reaches the call.
That includes calls in a branch the evaluation doesn't take: such a check
costs a little compile time once, its answer is cached, and it counts
for nothing in the task. A call whose arguments are computed, for
example from another check's answer, starts when the evaluation reaches
it. Different tasks wait for their checks independently, and the same
check in two tasks is one job.

With a [toolchain that a task builds](configurations.md), a check waits
for that toolchain, as a compile does.

`jolt inspect` and `jolt generate` run the checks they need, as
`jolt build` does. `jolt list` evaluates no task, so it runs none.

## Checks in the editor

The language server evaluates tasks to report errors as you type (see
[Editor support](../editor.md)). It uses the answers the local cache has.
When an answer is missing, it runs the check in the background when you
open or save the file, on your machine only, and shows an information
diagnostic at the call until the answer arrives. It never contacts the
shared cache or a scheduler, and it doesn't build a toolchain task: a
check for a toolchain that hasn't been built yet waits for your next
build.

## Summary for a port

| In a `configure.ac` or `meson.build` | In a recipe |
| --- | --- |
| `AC_CHECK_HEADERS([sys/epoll.h])`, `cc.has_header('sys/epoll.h')` | `cc.has_header("sys/epoll.h")` |
| `AC_CHECK_FUNCS([strlcpy])`, `cc.has_function('strlcpy')` | `cc.has_function("strlcpy")` |
| `AC_CHECK_DECLS([O_CLOEXEC])`, `cc.has_header_symbol('fcntl.h', 'O_CLOEXEC')` | `cc.has_header_symbol("fcntl.h", "O_CLOEXEC")` |
| `AC_CHECK_TYPES`, `cc.has_type` | `cc.has_type("...", includes = [...])` |
| `AC_CHECK_MEMBERS([struct stat.st_mtim])`, `cc.has_member` | `cc.has_member("struct stat", "st_mtim", includes = ["sys/stat.h"])` |
| `AC_CHECK_SIZEOF([long])`, `cc.sizeof('long')` | `cc.sizeof("long")` |
| `AC_CHECK_ALIGNOF`, `cc.alignment` | `cc.alignment("double")` |
| `AC_C_BIGENDIAN`, `host_machine.endian()` | `cc.endian()` |
| `AC_COMPILE_IFELSE`, `cc.compiles` | `cc.compiles(source)` |
| `AC_LINK_IFELSE`, `cc.links` | `cc.links(source)` |
| `AX_CHECK_COMPILE_FLAG`, `cc.has_argument` | `cc.has_argument("-fno-plt")` |
| `AX_CHECK_LINK_FLAG`, `cc.has_link_argument` | `cc.has_link_argument("-Wl,--as-needed")` |
| `AC_CHECK_LIB([rt], ...)`, `cc.find_library('rt')` | `cc.has_library("rt")`, or `cc.has_function(..., requires = [syslib.rt])` |
| `AC_RUN_IFELSE`, `cc.run` | none: a check never runs a program, so that answers hold when cross-compiling |
