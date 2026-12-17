# tidy: checking C++ sources with clang-tidy

`rule.cxx.tidy` runs clang-tidy on a task's C and C++ sources, one
`cxx.tidy` job per source, with the same `cxx.*` settings as
`rule.cxx.library` or `rule.cxx.executable` in the same task: the same
sources, include paths, defines, flags and standard (CXX-010). clang-tidy
comes from the configuration's toolchain: here the gcc toolchain finds it on
PATH, as it finds gcc. A toolchain definition can name one instead
(`toolchain gcc16 : gcc { clang_tidy = "/opt/llvm/bin/clang-tidy" }`,
DSL-023), and a toolchain task can export one (`clang_tidy` in its
`export toolchain`, DSL-016).

- `.clang-tidy` turns on the bugprone and performance checks and the
  static analyzer (`clang-analyzer-*`, which finds, for example, an
  uninitialized variable returned) for the whole workspace. Compiler
  warnings (`clang-diagnostic-*`) are reported only for the warnings the
  compile flags enable: add `-Wall` to `cxx.flags` for those, as
  rule.cxx.tidy doesn't read `cxx.warnings`.
- `stats` is a library compiled and checked with the same settings.
- `report` is an executable checked with `report/.clang-tidy`. That nearest
  file inherits the root's checks (`InheritParentConfig`) and adds
  `modernize-use-nullptr`.
- `legacy` has a `bugprone-integer-division` warning. Every diagnostic
  fails its job, so `jolt build legacy` fails.
- `legacy.relaxed` checks the same source with that check turned off by
  `cxx.checks`, which clang-tidy applies after the `.clang-tidy` files'
  checks.

```sh
cd examples/tidy
jolt build                                    # stats and report, compiled and checked
.jolt/out/linux-amd64-gcc/report/bin/report   # mean: 4.00
jolt build legacy                             # fails, naming legacy/average.cpp
jolt build legacy.relaxed                     # succeeds
```

The checks don't wait for the compiles:

```
succeeded stats@linux-amd64-gcc cxx.tidy stats/src/stats.cpp.tidy (0.2 s)
succeeded stats@linux-amd64-gcc cxx.compile src/stats.cpp.o (0.3 s)
succeeded stats@linux-amd64-gcc cxx.archive libstats.a (0.0 s)
succeeded report@linux-amd64-gcc cxx.tidy report/main.cpp.tidy (0.4 s)
succeeded report@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded report@linux-amd64-gcc cxx.link report (0.1 s)
build succeeded in 0.9 s
```

A failed check is followed by clang-tidy's output, and the build's error
names the source and the number of diagnostics:

```
failed legacy@linux-amd64-gcc cxx.tidy legacy/average.cpp.tidy (0.1 s)
.../examples/tidy/legacy/average.cpp:6:20: warning: result of integer division used in a floating point context; possible loss of precision [bugprone-integer-division]
    6 |   double average = total / count;
      |                    ^
legacy@linux-amd64-gcc cxx.tidy legacy/average.cpp.tidy: clang-tidy reported 1 diagnostic for legacy/average.cpp
```

A clean source's check is cached. Each task exports a `tidy` artifact with
one empty file per checked source
(`.jolt/out/linux-amd64-gcc/report/tidy/report/main.cpp.tidy`), so a
second `jolt build` runs nothing. A failed check isn't cached, so it runs
again until its diagnostics are fixed. Editing a `.clang-tidy` file, a
source or a header it includes, or changing `cxx.checks` runs the affected
checks again. Jolt never applies clang-tidy's fixes.
