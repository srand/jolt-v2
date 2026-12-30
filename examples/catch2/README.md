# catch2: a test framework Jolt doesn't know, one job per suite

Jolt has builtin rules for googletest, Go, Rust and pytest. This example
runs Catch2 tests with a workspace rule instead, `rule.catch2.test` in
`rules/catch2.rules`, and shows what gives such a rule what the builtin
test rules have: one job per suite, created from a listing (DSL-031), and
the two job fields `keep_going` and `after_failure` (ENGINE-018):

- A listing job runs each Catch2 program with `--list-tests` and writes
  one file per suite into `<program>.suites/`, the names of the suite's
  test cases; a suite is a test case's first tag, such as `[math]`. The
  rule's `for each s in outputs("${p.name}.suites/*.txt")` declares one job
  per suite file once the listing has run or was found in the cache: it
  runs the program on the suite's test cases with Catch2's `--input-file`
  and writes a JUnit report. Each suite is cached on its own: when only one
  suite's test cases change, only its job runs again.
- The suite jobs have `keep_going = !fail_fast`: when one fails, the other
  suites of the task still run, whatever the build's failure policy.
- A merge job has `after_failure = true`: it runs once every suite has
  ended, succeeded, failed or been cancelled, and merges the reports that
  exist into `merged.xml`, with inline Python (`run = python { ... }`).
  After a failure it gets the failed suites' reports from the session
  artifact `junit`, which the rule exports, runs without a cache lookup,
  and its report goes only into `junit`: the build leaves every suite's
  report and the merged one in `.jolt/out/<config>/<task>/junit/`
  (ENGINE-016).
- With `catch2.fail_fast = true`, the suite jobs have `keep_going =
  false`: the first failed suite cancels the suites that haven't started,
  and the merge still runs with the reports that exist.
- When every suite passes, the merge is an ordinary job: cached, and its
  report is also the artifact `report`.

The tasks:

- `catch2_src` checks out Catch2 v3.16.1 with `rule.git`, pinned by the
  full commit id of the tag, with `git.sparse = ["extras"]`: only the
  amalgamated sources `catch_amalgamated.hpp` and `catch_amalgamated.cpp`,
  which hold all of Catch2 and its default `main` (DOWNLOAD-002; it needs
  the network once).
- `tests` compiles `tests/tests.cpp` with the amalgamated source; one of
  its six test cases fails on purpose. `tests.passing` is the same program
  built with `ALL_PASS`, where every test case passes.
- `unittests` runs `tests` one suite per job; `unittests.fail_fast` sets
  `catch2.fail_fast = true`; `unittests.passing` runs `tests.passing`.
  `default` requires `unittests.passing`.

```sh
cd examples/catch2
jolt build unittests                   # fails: one suite fails, all run, the merge runs after them
ls .jolt/out/linux-amd64-gcc/unittests/junit/
jolt build -j 1 unittests.fail_fast    # fails: the suites after the failed one are cancelled
jolt                                   # unittests.passing: passes
jolt                                   # again: every job is found in the cache
```

The listing job's files are the only thing the build learns while it
runs: the jobs of the suites are declared by the rule, and checked,
fingerprinted and cached as any other job (ADR-0004).
