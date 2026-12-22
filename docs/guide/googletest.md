# googletest programs

This page shows how to run unit tests written with
[googletest](https://google.github.io/googletest/) as part of the build,
with the builtin rule `rule.googletest.run`. Building a test program and
running it are two things in Jolt:

- a test program is an ordinary C++ executable, built with
  `rule.cxx.executable` like any other ([C and C++](cxx.md));
- `rule.googletest.run` runs the programs that other tasks build, as a
  task of its own.

Running the tests as a task means that `jolt build` runs them, that a
failing test fails the build, that a run which succeeded is cached and
isn't repeated until something it depends on changes, and that every run
leaves a JUnit XML report for CI.

The page builds on [tasks, params and `requires`](../language/tasks.md)
and on [use blocks](../language/data-flow.md), the `{ ... }` after a
`use` line that set a rule's params for that rule only.

Example: `examples/cxx` in the Jolt repository runs a googletest program with a `filter` param bound in the request.

```jolt
# lib/jolt.build
task lib.tests {
  use rule.cxx.executable
  requires    = [lib, syslib.googletest]
  cxx.sources = glob("tests/*.cpp")
}

# tests/jolt.build
task unittests {
  param filter: string = "*"
  requires = [lib, lib.tests]
  use rule.googletest.run { filter = filter }
}
```

The first task, `lib.tests`, builds the test program:

- It compiles every `.cpp` file of `lib/tests` and links them into an
  executable.
- `requires = [lib, syslib.googletest]` makes it compile and link against
  the library under test, the task `lib`, and against googletest.
  `syslib.googletest` is a [system library](system-libraries.md): a
  library installed on the machine, which the workspace describes once in
  a `*.rules` file, as `syslib googletest { libs = ["gtest"] }`.

The second task, `unittests`, runs it:

- `requires = [lib, lib.tests]` lists the tasks whose programs to run.
- `param filter: string = "*"` declares a param of the task, and
  `{ filter = filter }` hands its value to the rule's param `filter`,
  googletest's `--gtest_filter`. [Choosing tests and options](#choosing-tests-and-options)
  says why the task declares it.

`jolt build unittests` builds what `unittests` requires and then runs the
program of each task in `requires` that has one. A program is found
through the task's `bin` [artifact](../language/artifacts.md), the named
output that `rule.cxx.executable` publishes with the linked program in
it. Here `lib.tests` has a program and is run; `lib`, a library, has
none and is not.

Each program runs in one job, of the kind `googletest.run`. Like every
job, it runs in the [sandbox](../rules/sandbox.md), where it sees only
what it declares. The program's whole `bin` artifact is staged there, so
the shared libraries beside the program are found.

A task can also run a program it builds itself, instead of the programs
of the tasks it requires. Assign the use line that links the program to a
name, which makes it a [result](../language/data-flow.md) whose fields
later use lines read, and set `program` from it:

```jolt
task selftest {
  exe = use rule.cxx.executable { sources = ["test.cpp"] }
  use rule.googletest.run { program = [exe.program] }
  requires = [syslib.googletest]
}
```

`exe.program` is the linked executable. The `googletest.run` job waits
for the link and leaves the report `selftest.xml`.

A task with no program to run, because it requires no task with a program
and doesn't set `program`, is an error. The rule provides `report`, its
report files, as a result for the task's later use lines.

## Choosing tests and options

The rule's params are googletest's command-line options, with
googletest's defaults: `googletest.filter`, `googletest.repeat`,
`googletest.shuffle`, `googletest.seed`, `googletest.brief`,
`googletest.disabled` and `googletest.fail_fast`. The
[reference](../reference/builtin-rules.md#rulegoogletestrun) says which
`--gtest_` option each one is. A recipe sets them in the use block, by
their short names:

```jolt
use rule.googletest.run {
  shuffle = true
  seed    = 42
  repeat  = 3
}
```

`googletest.repeat` must be at least 1 and `googletest.seed` between 0 and
99999; other values are errors.

The names with the prefix `googletest.` are the params' task-scope
addresses: the names by which a task sets them outside a use block, as
`googletest.shuffle = true` in the task's body.

The params can't be set on the command line directly: the command line
binds only the params a task declares itself. A task that offers one
there declares a param of its own and forwards it, as `unittests` does
with `filter` above. The param is then bound in the build request, after
the task's name and a colon:

```sh
jolt build unittests:filter='Parser*'
```

This runs only the tests whose names match `Parser*`. Without a binding,
`filter` is its default `"*"`, every test.

## Programs that run host programs

A test program runs in the sandbox with nothing of the machine but its
`bin` artifact. A test that runs another program, such as `sh`, would
find no `sh` there. The task has to grant it.

What a task can grant is a
[host program](../rules/tools-and-hosts.md#host-programs): a program
installed on the machine, which the workspace defines by name with a
`host` line in a `*.rules` file. The task grants it with
`use host.<name>` in the rule's use block:

```jolt
# build/rules/hosts.rules
host sh

# tests/jolt.build
task unittests {
  requires = [lib, lib.tests]
  use rule.googletest.run { use host.sh }
}
```

With the grant:

- the host programs are on the jobs' `PATH`;
- the directories their definitions list are readable;
- their identities are part of the jobs' fingerprints, so a run is
  repeated when the machine's `sh` is another program.

A name that isn't a host program defined in the workspace is an error
naming it and the use line. Without the grant, a test that runs `sh`
fails: `sh` isn't in its sandbox. All jobs that run a program get the
granted host programs, also with `googletest.parallel = true`
([below](#each-test-case-as-its-own-job)); the task's other rules don't.

## Reports and failures

The task's `report` artifact holds one JUnit XML report per program,
named `<task of the program>.xml`. Jolt places a requested task's
artifacts below `.jolt/out/<config>/<task>/`, where `<config>` is the
name of the [configuration](configurations.md) it was built in, so
`jolt build unittests` leaves
`.jolt/out/<config>/unittests/report/lib.tests.xml`.

A program that exits with a non-zero status fails its job. The job's line
in the build's output is followed by the program's output, and the
build's error names the task, the program's task and the tests that
failed, read from the report:

```text
unittests@linux-amd64-gcc googletest.run lib.tests.xml: a test of "lib.tests" failed: Parser.Nested
```

A program that ends without a report, for example because it crashed, is
reported with its exit status or signal: `the program of "lib.tests" wrote
no report: it was killed by SIGSEGV`.

## Caching

A test run is cached like a compile. Its
[fingerprint](../caching.md), the hash of everything that influences the
job's result, covers its program and the values of the `googletest.`
params. A run that succeeded with the same program and values is found in
the cache and doesn't run again. Changing a value, or the program, runs
it again; `jolt build --force` runs it regardless. A failed run isn't
stored in the cache, so it runs again in the next build.

## Each test case as its own job

By default a program runs all its tests in one job, one after the other.
With `googletest.parallel = true`, each test suite runs in a job of its
own. The suites then run side by side as CPUs allow, and on the cluster's
workers in a [distributed build](../remote-builds.md). Each suite's run
is also cached by itself.

```jolt
task unittests {
  param parallel: bool = false
  requires = [lib.tests]
  use rule.googletest.run { parallel = parallel }
}
```

```sh
jolt build unittests:parallel=true
```

As with `filter`, the task declares a param of its own and forwards it,
so that the request can turn it on.

For each program, the build then runs three kinds of jobs:

1. A `googletest.list` job runs the program with `--gtest_list_tests`
   and creates one `googletest.suite` job per test suite with at least
   one listed test case. A test case whose suite or name starts with
   `DISABLED_` is listed only with `googletest.disabled = true`.
2. Each `googletest.suite` job runs the program once with
   `--gtest_filter` set to exactly its suite's listed test cases, as
   `--gtest_filter=Parser.Empty:Parser.Nested`, so they run one after the
   other in that job.
3. A `googletest.report` job merges the suite jobs' reports into
   `<task of the program>.xml`, with a test count equal to the number of
   listed test cases. The `report` artifact has the same files as with
   one job per program.

A suite job is named by the program's task and the suite as googletest
prints it (with the prefix and `/<n>` of typed and parameterized suites):

```text
succeeded unittests:parallel=true@linux-amd64-gcc googletest.suite lib.tests Parser (0.9 s)
```

A filter still applies. A filter that matches no test case creates no
suite job, and the merged report holds no test case. A filter across
suites, as `*.Empty:*.Numbers`, gives each suite job only its matching
test cases.

### When a suite fails

A failed suite job names its suite and each failed test case. What
happens next differs from an ordinary failed job, so that one build
reports every failing suite:

- The program's other suite jobs still run, whatever the build's failure
  policy.
- The `googletest.report` job runs after them and merges the reports they
  wrote into the session artifact `junit`. A session artifact holds the
  outputs of the jobs that ran in this build, whether they succeeded or
  failed; it is placed in `.jolt/out/<config>/<task>/junit/` and never
  cached.
- The build then fails, and the `report` artifact isn't published.

With `googletest.fail_fast = true`, the first failed suite job cancels
the suite jobs that haven't started, and the report job still merges the
reports that exist. A failure of a job of another task, or an interrupt,
stops them all.

The rule gets this behavior from two fields that any job may set: the
suite jobs have `keep_going = !googletest.fail_fast` and the report job
`after_failure = true`. See
[Keep going past failures](../reference/language.md#keep_going-and-after_failure).

### What is cached

A listing is cached by the program, `googletest.filter` and
`googletest.disabled`. Each suite job is cached by the program, its
suite, its test cases, `googletest.repeat`, `googletest.brief` and
`googletest.disabled`. So when a build in which one test case failed is
repeated, only that test case's suite runs again.

### Options that don't combine with it

`googletest.shuffle` and a `googletest.seed` other than 0 are errors with
`googletest.parallel = true`: the suites run as separate jobs in no fixed
order. `googletest.fail_fast` is allowed, and passes no `--gtest_fail_fast`
to a suite job, which runs one suite: it stops the suite jobs instead.

### CPUs per job

Each job needs 1 CPU by default. A task changes that for a job kind with
a [`resources` block](../rules/resources.md) in its body, here for the
suite jobs:

```jolt
resources googletest.suite {
  cpus = 2
}
```
