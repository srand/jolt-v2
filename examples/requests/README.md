# requests: build requests, task params, jolt inspect and a workspace rule

A build request is

```text
<task>[:<param>=<value>[,<param>=<value>...]][@<config>][:<output>]
```

(DSL-004, ENGINE-010). This workspace has two configurations, `debug`
(the default) and `release`, which differ in an attribute of their own,
`optimize`, that the tasks pass to `cxx.optimize`.

- `greeter` is an executable with two params (DSL-004): `greeting`, a
  string compiled into the program as a define, and `shout`, a bool that a
  `switch` turns into the define `SHOUT` (DSL-013). The comment lines above
  the task and each param are their documentation.
- `counter` is an executable without params.
- `smoke` requires `greeter { shout = true }`, binding a param in the
  `requires` entry (DSL-007), and `counter`. It uses `rule.smoke`, a rule
  of the workspace (`rules/smoke.rules`, DSL-008) whose param `programs`
  defaults to `deps.bin.program`: the programs of the `bin` artifacts of
  the task's dependencies. The default is evaluated once the task's
  dependencies are known (DSL-008 rule 37). Its one job runs each program
  with the host program `sh` (DSL-015) and keeps what they print in the
  artifact `smoke`.

```text
$ cd examples/requests
$ jolt build
succeeded counter@debug cxx.compile counter.cpp.o (0.3 s)
succeeded greeter:greeting=Hello,shout=true@debug cxx.compile greeter.cpp.o (0.4 s)
succeeded counter@debug cxx.link counter (0.1 s)
succeeded greeter:greeting=Hello,shout=true@debug cxx.link greeter (0.1 s)
succeeded smoke@debug job smoke.txt (0.0 s)
build succeeded in 2.0 s
$ cat .jolt/out/debug/smoke/smoke/smoke.txt
HELLO, JOLT!
1 2 3
```

## Params, a quoted value and a configuration

A value ends at `,`, `@` or `:` unless it is quoted with `'` or `"` inside
the request; quote the whole request for the shell too:

```text
$ jolt build "greeter:greeting='Hi, there',shout=true@release"
succeeded greeter:greeting='Hi, there',shout=true@release cxx.compile greeter.cpp.o (0.4 s)
succeeded greeter:greeting='Hi, there',shout=true@release cxx.link greeter (0.0 s)
build succeeded in 1.2 s
$ ".jolt/out/release/greeter+greeting=Hi, there+shout=true/bin/greeter"
HI, THERE, JOLT!
```

Params bound to values other than their defaults name the output
directory, `greeter+greeting=Hi, there+shout=true`.

## One job

A part after the last `:` without `=` names an output: the build runs only
the job that declares it, and the jobs it reads from (ENGINE-010):

```text
$ jolt build greeter:greeter.cpp.o
succeeded greeter:greeting=Hello,shout=false@debug cxx.compile greeter.cpp.o (0.3 s)
build succeeded in 0.9 s
```

A single-job request prints its job's line even when the job is in the
cache, as `found in the cache: greeter:greeting=Hello,shout=false@debug cxx.compile greeter.cpp.o`,
and places nothing in `.jolt/out`.

## jolt inspect and jolt list

`jolt list` prints `counter`, `default`, `greeter` and `smoke`.
`jolt inspect` takes the same requests and shows a task instance without
building anything (ENGINE-009): its documentation, params with their
bound values, configuration reads, dependencies, the value of each rule
param and where it comes from, and its artifacts. `-v` adds its jobs,
`-vv` each job's command and fingerprint. The jobs that a list job creates
when it runs, such as googletest's suites, are shown once its result is in
the local cache: see [cxx](../cxx/README.md#each-test-suite-in-a-job-of-its-own-and-jolt-inspect--v).

```text
$ jolt inspect "greeter:greeting='Hi, there',shout=true@release"
greeter  (jolt.build line 4)
  Prints a greeting. Its parameters are bound on the command line, as in
  jolt build "greeter:greeting='Hi, there',shout=true", or by a requires
  entry.

Parameters
  greeting: string = Hello    Hi, there
      The greeting's first words.
  shout: bool = false    true
      Print it in upper case.

Instance
  greeter:greeting='Hi, there',shout=true@release

Configuration
  release
  reads optimize = speed

Dependencies
  none

Rules
  cxx.executable
    cxx.sources = [greeter.cpp]  from the task "greeter" at jolt.build line 10
    ...
    cxx.defines = [GREETING="Hi, there", SHOUT]  from the task "greeter" at jolt.build line 14, and other contributions
    ...
    cxx.optimize = speed  from the task "greeter" at jolt.build line 12
    ...

Artifacts
  bin
    files = []
    program = [greeter (from greeter:greeting='Hi, there',shout=true@release/cxx.executable#1)]
```

`jolt inspect smoke` shows the default of the workspace rule's param, read
from the dependencies:

```text
Dependencies
  greeter:greeting=Hello,shout=true@debug
  counter@debug

Rules
  smoke
    smoke.programs = [greeter (from greeter:greeting=Hello,shout=true@debug/cxx.executable#1), counter (from counter@debug/cxx.executable#1)]  from the param's default at rules/smoke.rules line 9
```
