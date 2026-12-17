# coverage: code coverage of the tests, as an HTML report

Code coverage (COVERAGE-001) is a property of a configuration: the
configuration `linux-amd64-gcc-cov` (`jolt.workspace`) is
`linux-amd64-gcc` plus `use preset.coverage`, and the preset `coverage`
(`jolt.build`, DSL-027) sets `cxx.coverage`, `go.coverage` and
`rust.coverage` to `true` for every task built in it, with
`cxx.optimize = "none"` and `coverage.exclude`, the files the reports
leave out (the C++ tests themselves). The recipes of the tasks don't
mention coverage. Both configurations build C++ with gcc, Go with the go
on `PATH` and Rust with the rustc on `PATH` for musl
(`rules/toolchains.rules`); in the Nix shell of this repository, whose
rustc has the `llvm-tools` component that Rust coverage needs.

- `cxx/` holds the C++ code. `calc` is a static library
  (`rule.cxx.library`), `calc.tests` its googletest program, and
  `unittests.cxx` runs it with `rule.googletest.run` (CXX-007). The tests
  call 3 of the 4 functions of `cxx/src/calc.cpp`: none calls `power`, none
  divides by zero (so the `throw` doesn't run), and none clamps a value
  above the upper bound (so one branch of that `if` isn't taken).
- In `linux-amd64-gcc-cov`, `calc` and `calc.tests` are compiled and
  linked with gcc's `--coverage`, `unittests.cxx` runs the program through
  Jolt's coverage helper, which converts the data it writes with the
  toolchain's `gcov`, and a `coverage.report` job writes the task's
  `coverage` artifact: the merged data under `data/` and the HTML report
  under `html/`.
- `go/` holds a Go module with the packages `calc` and `cmd/calc`, and
  `unittests.go` runs its tests with `rule.go.test` (GO-002). Only
  `cmd/calc` has tests: with `-coverpkg=./...` they measure `calc` too,
  which they call, but not its division by zero nor `Power`.
- `rust/` holds a Cargo workspace with the package `calc`, and
  `unittests.rust` runs its tests with `rule.rust.test` (RUST-002). They
  call `add` and `divide`, but neither divide by zero nor call `power`.
- In `linux-amd64-gcc-cov`, `unittests.go` runs `go test -cover
  -covermode=count -coverpkg=./...` and converts the profile with `go
  tool cover`; `unittests.rust` builds the tests with `-C
  instrument-coverage` and converts their profiles with the toolchain's
  `llvm-profdata` and `llvm-cov`. Each publishes its own `coverage`
  artifact. Go and Rust have no branches in the report (`–`).
- `coverage` (`jolt.build`) uses `rule.coverage.report`: it merges the
  `coverage` artifacts of the test tasks it requires, `unittests.cxx`,
  `unittests.go` and `unittests.rust`, into one report.
- In `linux-amd64-gcc`, nothing is instrumented: `unittests.cxx` only runs
  the tests, and `coverage` is an error, as no test task has coverage to
  merge.

```sh
cd examples/coverage
jolt build unittests.cxx@linux-amd64-gcc-cov   # the test task's own report
jolt build coverage@linux-amd64-gcc-cov        # the three test tasks and the merged report
xdg-open .jolt/out/linux-amd64-gcc-cov/coverage/coverage/html/index.html
```

```text
$ jolt build unittests.cxx@linux-amd64-gcc-cov
succeeded calc@linux-amd64-gcc-cov cxx.compile src/calc.cpp.o (0.3 s)
succeeded calc.tests@linux-amd64-gcc-cov cxx.compile tests/calc_test.cpp.o (1.1 s)
succeeded calc@linux-amd64-gcc-cov cxx.archive libcalc.a (0.0 s)
succeeded calc.tests@linux-amd64-gcc-cov cxx.link calc.tests (0.1 s)
succeeded unittests.cxx@linux-amd64-gcc-cov googletest.run calc.tests.xml (0.0 s)
Running main() from /build/source/googletest/src/gtest_main.cc
[==========] Running 3 tests from 1 test suite.
...
[  PASSED  ] 3 tests.
succeeded unittests.cxx@linux-amd64-gcc-cov coverage.report data/ (0.0 s)
build succeeded in 1.5 s
```

The reports land in the `coverage` artifact of each requested task:

- `.jolt/out/linux-amd64-gcc-cov/unittests.cxx/coverage/html/index.html`
- `.jolt/out/linux-amd64-gcc-cov/unittests.go/coverage/html/index.html`
- `.jolt/out/linux-amd64-gcc-cov/unittests.rust/coverage/html/index.html`
- `.jolt/out/linux-amd64-gcc-cov/coverage/coverage/html/index.html`

(`jolt build coverage@linux-amd64-gcc-cov` publishes only the merged one;
request the test tasks too for theirs.)

`index.html` has a row of totals and a row per file, with the lines,
functions and branches covered, their total and the percentage (truncated
to one decimal):

| File | Lines | | | Functions | | | Branches | | |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Total | 9 | 13 | 69.2 % | 3 | 4 | 75.0 % | 4 | 9 | 44.4 % |
| cxx/src/calc.cpp | 9 | 13 | 69.2 % | 3 | 4 | 75.0 % | 4 | 9 | 44.4 % |

That is the report of `unittests.cxx`. The merged report of `coverage`
has the rows of all three test tasks, each as in the test task's own
report, and their totals:

| File | Lines | | | Functions | | | Branches | | |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Total | 29 | 48 | 60.4 % | 10 | 14 | 71.4 % | 4 | 9 | 44.4 % |
| cxx/src/calc.cpp | 9 | 13 | 69.2 % | 3 | 4 | 75.0 % | 4 | 9 | 44.4 % |
| go/calc/calc.go | 3 | 8 | 37.5 % | 2 | 3 | 66.6 % | – | – | – |
| go/cmd/calc/main.go | 3 | 5 | 60.0 % | 1 | 2 | 50.0 % | – | – | – |
| rust/calc/src/lib.rs | 14 | 22 | 63.6 % | 4 | 5 | 80.0 % | – | – | – |

`go/calc/calc.go` has no tests of its own, but is measured by those of
`cmd/calc`: `Add` and `Divide` ran, `Power` (0 calls) didn't, nor did the
division by zero. `go/cmd/calc/main_test.go` isn't listed: Go's profiles
hold no test files. `rust/calc/src/lib.rs` counts its test functions
(`calc::tests::adds`, `calc::tests::divides`) too, as they are in the
file; `calc::power` has 0 calls.

`cxx/tests/calc_test.cpp` isn't listed: `coverage.exclude` leaves out
`cxx/tests/**`. Neither are the headers of gcc and googletest, which are
outside the workspace. A click on `cxx/src/calc.cpp` opens
`html/files/cxx/src/calc.cpp.html`: each line with its hit count, the lines
of `power` with 0 and marked as not covered, the line
`if (v > hi) return hi;` marked `1/2` for its branches, the line of the
`throw` `1/3` (gcc's branches, without those only for exceptions), and the
functions with their call counts (`power(int, int)`: 0).

A second build finds every job in the cache, and the report's files are
byte-identical: they hold no time, host or user.

Without the preset, `rule.coverage.report` has nothing to merge:

```text
$ jolt build coverage@linux-amd64-gcc
jolt.build:18:3: the task "coverage" uses rule.coverage.report, but none of the tasks it requires has a coverage artifact in the configuration "linux-amd64-gcc": coverage is collected where a preset of the configuration sets cxx.coverage, go.coverage or rust.coverage to true
build failed: 29 succeeded, 1 failed, 0 cancelled
```
