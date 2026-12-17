# catch2: a test framework Jolt doesn't know, in shards

Jolt has builtin rules for googletest, Go, Rust and pytest. This example
runs Catch2 tests with a workspace rule instead, `rule.catch2.test` in
`rules/catch2.rules`, and shows the two job fields that give such a rule
what the builtin test rules have (ENGINE-018):

- Each Catch2 program runs in shards, one job per shard, with Catch2's own
  `--shard-count` and `--shard-index`, in declaration order (`--order
  decl`) so that the shards are disjoint; each writes a JUnit report. The
  shard jobs have `keep_going = !fail_fast`: when one fails, the other
  shards of the task still run, whatever the build's failure policy.
- A merge job has `after_failure = true`: it runs once every shard has
  ended, succeeded, failed or been cancelled, and merges the reports that
  exist into `merged.xml`, with inline Python (`run = python { ... }`).
  After a failure it gets the failed shards' reports from the session
  artifact `junit`, which the rule exports, runs without a cache lookup,
  and its report goes only into `junit`: the build leaves every shard's
  report and the merged one in `.jolt/out/<config>/<task>/junit/`
  (ENGINE-016).
- With `catch2.fail_fast = true`, the shard jobs have `keep_going =
  false`: the first failed shard cancels the shards that haven't started,
  and the merge still runs with the reports that exist.
- When every shard passes, the merge is an ordinary job: cached, and its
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
- `unittests` runs `tests` in 3 shards; `unittests.fail_fast` sets
  `catch2.fail_fast = true`; `unittests.passing` runs `tests.passing`.
  `default` requires `unittests.passing`.

```sh
cd examples/catch2
jolt build unittests                   # fails: one shard fails, all run, the merge runs after them
ls .jolt/out/linux-amd64-gcc/unittests/junit/
jolt build -j 1 unittests.fail_fast    # fails: the shards after the failed one are cancelled
jolt build                             # unittests.passing: passes
jolt build                             # again: every job is found in the cache
```

A workspace rule can't create jobs while the build runs (ADR-0004), so it
splits the tests statically: `catch2.shards` (1 to 8, by default 3) shards
per program, not one job per test case.
