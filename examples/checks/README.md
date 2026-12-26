# checks: asking the toolchain what it offers

A **check** is a question that a recipe asks the toolchain while a task
is evaluated: is this header there, does the C library have this
function, how large is this type, does the compiler know this flag
(DSL-044, CXX-019). It is what a `configure` script does with
`AC_CHECK_HEADERS`, and what Meson does with `cc.has_header(...)`. In a
recipe a check is a function call that gives an ordinary value, and Jolt
answers it with a small job that compiles a few lines. The job's answer
is cached like any job's output, so each question is asked once per
toolchain and not once per build.

This workspace uses every check function once, in three tasks that each
do something with the answers:

- `platform` is a C library that adapts to the target. Its recipe asks
  14 questions with `cc.<name>(...)`, the checks that compile as C, and
  `rule.cxx.config` writes the answers into `config.h` (CXX-020), which
  `platform.c` includes and tests with `#ifdef` and `#if`.

  | Check | The question |
  | --- | --- |
  | `cc.has_header("sys/epoll.h")` | does the preprocessor find the header? |
  | `cc.check_header("net/if.h", includes = ["sys/socket.h"])` | can the header be compiled, after the header it needs? |
  | `cc.has_function("strlcpy", includes = ["string.h"], defines = feature)` | can a program written against that header call the function? |
  | `cc.has_function("arc4random")` | does the C library have the function at all? |
  | `cc.has_header_symbol("fcntl.h", "O_CLOEXEC", defines = feature)` | does the header declare the name, here a macro? |
  | `cc.has_type("__int128")` | does the type exist? |
  | `cc.has_member("struct stat", "st_mtim", includes = ["sys/stat.h"], defines = feature)` | does the struct have the member? |
  | `cc.compiles(tls)` | does a source of our own compile? `tls` is the path `checks/tls.c` |
  | `cc.sizeof("long")`, `cc.alignment("max_align_t", ...)` | the size and the alignment of a type, as numbers |
  | `cc.endian()` | the byte order, `"little"` or `"big"` |

- `pack` is a C library with an optional dependency. `cc.has_library("z")`
  asks whether the linker finds zlib, and two checks with
  `requires = [syslib.z]` compile and link with the system library `z` of
  `rules/system.rules` (DSL-018), as a task that requires it does. Where
  all three are true the task requires `syslib.z` and compiles
  `deflate.c`; elsewhere it requires nothing and compiles `store.c`.

- `report` is a C++ program that prints what the two libraries were
  built with. Its checks are `cxx.<name>(...)`, which compile as C++:
  - `cxx.compiles(expected, std = "c++23")` asks whether `std::expected`
    compiles as C++23. The answer sets the task's `cxx.std` and a define.
  - `cxx.has_argument(f)` and `cxx.has_link_argument(f)` in a list
    comprehension keep the compiler and linker flags that the toolchain
    accepts. The last flag of each list is one that no toolchain knows.
  - `cxx.links(atomic)` asks whether a program with 64-bit atomics links
    without `libatomic`. Where it doesn't, the task requires
    `syslib.atomic`.

`feature` in `platform/jolt.build` is the list `["_GNU_SOURCE"]`. A
check's compile gets the toolchain and what the call names, and nothing
of the task: not its `cxx.defines`, its flags or its include directories.
That is what lets every task share one answer. So a check that asks
about a name which the C library declares only with a feature macro
names the macro itself, with `defines`, and the library is compiled with
the same list. Without it, `cc.has_header_symbol("fcntl.h", "O_CLOEXEC")`
is `false` with glibc, whose `fcntl.h` hides the macro from strict C17.

`jolt.workspace` names the directory of the rules files (`rules =
"rules"`): without that line, `syslib.z` is an unknown system library.

## Build it

```sh
cd examples/checks
jolt build                                   # builds default, which requires report
.jolt/out/linux-amd64-gcc/report/bin/report
```

The first build runs each check in a job of its own, of the kind
`cxx.check`. A check's line names the call, with its arguments, and the
answer after `=` (the order of the lines varies):

```text
succeeded index . (0.0 s)
succeeded toolchain.discover linux-amd64-gcc (0.2 s)
succeeded report@linux-amd64-gcc cxx.check cxx.compiles(report/checks/expected.cpp, std = "c++23") = true (0.1 s)
succeeded report@linux-amd64-gcc cxx.check cxx.links(report/checks/atomic.cpp) = true (0.1 s)
succeeded platform@linux-amd64-gcc cxx.check cc.sizeof("long") = 8 (0.0 s)
succeeded platform@linux-amd64-gcc cxx.check cc.has_header("sys/epoll.h") = true (0.0 s)
succeeded platform@linux-amd64-gcc cxx.check cc.sizeof("wchar_t", includes = ["stddef.h"]) = 4 (0.0 s)
succeeded platform@linux-amd64-gcc cxx.check cc.check_header("net/if.h", includes = ["sys/socket.h"]) = true (0.0 s)
succeeded platform@linux-amd64-gcc cxx.check cc.endian() = little (0.0 s)
succeeded pack@linux-amd64-gcc cxx.check cc.has_library("z") = true (0.0 s)
succeeded pack@linux-amd64-gcc cxx.check cc.has_header("zlib.h", requires = [syslib.z]) = true (0.0 s)
succeeded platform@linux-amd64-gcc cxx.check cc.has_header("sys/event.h") = false (0.0 s)
succeeded platform@linux-amd64-gcc cxx.check cc.has_type("__int128") = true (0.0 s)
succeeded platform@linux-amd64-gcc cxx.check cc.has_member("struct stat", "st_mtim", includes = ["sys/stat.h"], defines = ["_GNU_SOURCE"]) = true (0.0 s)
succeeded platform@linux-amd64-gcc cxx.check cc.has_header_symbol("fcntl.h", "O_CLOEXEC", defines = ["_GNU_SOURCE"]) = true (0.0 s)
succeeded platform@linux-amd64-gcc cxx.check cc.has_function("arc4random") = false (0.1 s)
succeeded platform@linux-amd64-gcc cxx.check cc.alignment("max_align_t", includes = ["stddef.h"]) = 16 (0.0 s)
succeeded pack@linux-amd64-gcc cxx.check cc.has_function("deflate", requires = [syslib.z]) = true (0.1 s)
succeeded platform@linux-amd64-gcc cxx.check cc.has_function("strlcpy", includes = ["string.h"], defines = ["_GNU_SOURCE"]) = true (0.1 s)
succeeded platform@linux-amd64-gcc cxx.check cc.has_function("pipe2", includes = ["unistd.h"], defines = ["_GNU_SOURCE"]) = true (0.1 s)
succeeded platform@linux-amd64-gcc cxx.check cc.compiles(platform/checks/tls.c) = true (0.0 s)
succeeded report@linux-amd64-gcc cxx.check cxx.has_argument("-fstack-protector-strong") = true (0.0 s)
succeeded report@linux-amd64-gcc cxx.check cxx.has_argument("-fstack-clash-protection") = true (0.0 s)
succeeded report@linux-amd64-gcc cxx.check cxx.has_argument("-fno-such-option") = false (0.0 s)
succeeded report@linux-amd64-gcc cxx.check cxx.has_link_argument("-Wl,--as-needed") = true (0.1 s)
succeeded report@linux-amd64-gcc cxx.check cxx.has_link_argument("-Wl,--gc-sections") = true (0.1 s)
succeeded report@linux-amd64-gcc cxx.check cxx.has_link_argument("-Wl,--no-such-option") = false (0.0 s)
succeeded platform@linux-amd64-gcc cxx.config config.h (0.0 s)
succeeded platform@linux-amd64-gcc cxx.compile platform.c.o (0.1 s)
succeeded pack@linux-amd64-gcc cxx.compile deflate.c.o (0.0 s)
succeeded pack@linux-amd64-gcc cxx.compile pack.c.o (0.0 s)
succeeded report@linux-amd64-gcc cxx.compile main.cpp.o (0.2 s)
succeeded pack@linux-amd64-gcc cxx.archive libpack.a (0.0 s)
succeeded platform@linux-amd64-gcc cxx.archive libplatform.a (0.0 s)
succeeded report@linux-amd64-gcc cxx.link report (0.1 s)
build succeeded in 1.5 s
```

Three things to see in it:

- `cc.endian()` is in the recipe twice, and is one job: the same call
  with the same arguments is the same question.
- The answers are those of the toolchain that the build used, here the
  GCC 16 of the repository's Nix shell, which compiles for the C library
  musl. musl has no `arc4random`; with glibc 2.36 or later the same
  recipe gets `true`. No check runs a program, so the answers are also
  the target's when a build cross-compiles.
- An answer of `false` is an answer, not a failure: the job succeeded,
  and the build went on with `store.c` or without the flag.

The answers decide what the rest of the build does. `pack` compiled
`deflate.c`, and the program was compiled and linked with the flags that
passed:

```text
$ jolt inspect -vv report
...
      command      ${toolchain.cxx} -x c++ -std=c++23 -Og -g -Wall -Wextra -DHAVE_STD_EXPECTED=1 -Iplatform/include -Ipack/include ... -fstack-protector-strong -fstack-clash-protection -c report/main.cpp -o ${out}/main.cpp.o
...
      command      ${toolchain.cxx} ... -o ${out}/report main.cpp.o -Wl,--start-group libplatform.a libpack.a -lz -Wl,--end-group -Wl,--as-needed -Wl,--gc-sections
```

The header that `rule.cxx.config` wrote for `platform` holds one line per
name, sorted. The entries of `defines` are defined or not, those of
`defines01` are 0 or 1, those of `values` are written as they are and
those of `strings` as C string literals:

```c
/* Generated by Jolt (rule.cxx.config). Do not edit. */

#pragma once

#define ALIGNOF_MAX_ALIGN_T 16
#undef HAVE_ARC4RANDOM
#define HAVE_INT128 1
#define HAVE_NET_IF_H
#define HAVE_O_CLOEXEC 1
#define HAVE_PIPE2
#define HAVE_STRLCPY
#define HAVE_STRUCT_STAT_ST_MTIM 1
#define HAVE_SYS_EPOLL_H
#undef HAVE_SYS_EVENT_H
#define HAVE_THREAD_LOCAL 1
#define PLATFORM_BYTE_ORDER "little"
#define SIZEOF_LONG 8
#define SIZEOF_WCHAR_T 4
#define WORDS_BIGENDIAN 0
```

And the program prints what it was built with:

```text
$ .jolt/out/linux-amd64-gcc/report/bin/report
net/if.h               yes
pipe2                  yes
arc4random             no
O_CLOEXEC              yes
__int128               yes
struct stat.st_mtim    yes
_Thread_local          yes
byte order             little
sizeof(long)           8 (long is 64 bits)
sizeof(wchar_t)        4
alignof(max_align_t)   16
poller                 epoll
platform_copy          "truncat" of 14 characters
pack                   deflate (zlib 1.3.2), saves 43%
language               C++23 with std::expected: half(42) = 21
15 lines
```

## The second build asks nothing

A second `jolt build` prints nothing: every job is in the cache, the
check jobs too. A check's fingerprint covers the call, its arguments, the
source it compiles and the toolchain, and nothing of the task or the
recipe. Moving a call to another task, or renaming the task, asks nothing
again; another compiler, another target or an updated zlib does.

Things to try:

- Add `HAVE_SYS_INOTIFY_H = cc.has_header("sys/inotify.h"),` to `defines`
  in `platform/jolt.build`. The next build runs that one check and what
  follows from the changed header; the other answers come from the
  cache:

  ```text
  succeeded index . (0.0 s)
  succeeded platform@linux-amd64-gcc cxx.check cc.has_header("sys/inotify.h") = true (0.1 s)
  succeeded platform@linux-amd64-gcc cxx.config config.h (0.0 s)
  succeeded platform@linux-amd64-gcc cxx.compile platform.c.o (0.1 s)
  succeeded platform@linux-amd64-gcc cxx.archive libplatform.a (0.0 s)
  succeeded report@linux-amd64-gcc cxx.link report (0.0 s)
  build succeeded in 0.2 s
  ```

- Edit `platform/checks/tls.c`, for example by adding a comment. The
  file's content is part of the fingerprint of `cc.compiles(tls)`, so
  that check runs again. Its answer is still `true`, so the header is
  the same and nothing else runs.
- Change `libs = ["z"]` to `libs = ["zz"]` in `rules/system.rules`, a
  library that doesn't exist. `cc.has_library("z")` is the same question
  as before and stays cached. The two checks that name the system
  library are other questions now, and a program that calls `deflate` no
  longer links:

  ```text
  succeeded index . (0.0 s)
  succeeded pack@linux-amd64-gcc cxx.check cc.has_header("zlib.h", requires = [syslib.z]) = true (0.0 s)
  succeeded pack@linux-amd64-gcc cxx.check cc.has_function("deflate", requires = [syslib.z]) = false (0.1 s)
  succeeded pack@linux-amd64-gcc cxx.compile store.c.o (0.0 s)
  succeeded pack@linux-amd64-gcc cxx.archive libpack.a (0.0 s)
  succeeded report@linux-amd64-gcc cxx.link report (0.0 s)
  build succeeded in 0.2 s
  ```

  `pack` is built without zlib, and the program prints
  `pack                   stored, saves 0%`.

## Looking at the answers

`jolt inspect` lists the checks whose answers a task's evaluation read
(DSL-044 rule 10):

```text
$ jolt inspect pack
...
Dependencies
  syslib.z

System libraries
  z (z)

Checks
  cc.has_library("z") = true
  cc.has_header("zlib.h", requires = [syslib.z]) = true
  cc.has_function("deflate", requires = [syslib.z]) = true
...
```

When an answer surprises you, read the check's log. Every check job that
runs writes one, as `configure` writes `config.log`: the source that was
compiled, the command, what the compiler and the linker printed, and the
result. The logs of a build are in
`.jolt/log/<time of the build>/linux-amd64-gcc/cxx.check/`, one file per
check, named by a hash:

```text
$ grep -l arc4random .jolt/log/*/linux-amd64-gcc/cxx.check/*.log
.jolt/log/20261226T134827Z/linux-amd64-gcc/cxx.check/6c717ce105f9dbeb.log
$ cat .jolt/log/20261226T134827Z/linux-amd64-gcc/cxx.check/6c717ce105f9dbeb.log
check.c:
    #ifdef __cplusplus
    extern "C"
    #endif
    char arc4random(void);
    int main(void) {
      char (*volatile f)(void) = arc4random;
      return f != 0 ? 0 : 1;
    }
command: /nix/store/...-gcc-wrapper-16.2.0/bin/gcc -x c -std=c17 -O0 /jolt/tmp/check.c -o /jolt/tmp/check
output:
/nix/store/...-binutils-2.46/bin/ld.bfd: /jolt/tmp/cckPiIBK.o: in function `main':
check.c:(.text+0x7): undefined reference to `arc4random'
collect2: error: ld returned 1 exit status
result: false
```

`cc.has_function("arc4random")` has neither `includes` nor `prefix`, so
the check declares the function itself and the linker decides: the answer
is about the library, whichever header declares the function. The checks
for `strlcpy` and `pipe2` name a header, so those are compiled against
its declaration, with the feature macro that `platform.c` is compiled
with too.

`/jolt/tmp` is the job's temporary directory in its sandbox. The source
file exists only while the job runs, which is why the log repeats it.

## Where the pieces are

| File | What it holds |
| --- | --- |
| `jolt.workspace` | one gcc configuration, and `rules = "rules"` |
| `rules/system.rules` | the system libraries `z` and `atomic` |
| `platform/jolt.build` | 14 `cc.*` checks into `rule.cxx.config`, and the library that compiles with the header |
| `platform/checks/tls.c` | the source of a `cc.compiles` check |
| `platform/platform.c` | the code that tests the macros of `config.h` |
| `pack/jolt.build` | `cc.has_library`, checks with `requires`, and a `requires` and sources that follow from them |
| `report/jolt.build` | `cxx.compiles` with `std`, `cxx.has_argument`, `cxx.has_link_argument`, `cxx.links` |
| `report/checks/` | the sources of the two checks that are files |

The guide page [Checks](../../docs/guide/checks.md) explains every check
function and its named arguments, where a check can be called and how
checks run in a build; [C and C++](../../docs/guide/cxx.md#a-configuration-header)
explains `rule.cxx.config`.
