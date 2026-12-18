# No hidden inputs

Jolt caches every job's result under a fingerprint of its influences, and
may hand that result to anyone who shares the cache. That only works if
nothing influences a result without being in its fingerprint. The language
is built so that recipes can't have such hidden inputs:

- **No user-defined functions, no recursion, no `while`.** The only loops
  are `for each` over a list in a rule or a class and comprehensions over a list, so
  evaluation always finishes; see
  [Loops are bounded](expressions.md#loops-are-bounded).
- **No file reads except `glob`.** `glob`'s result is sorted, never follows
  symbolic links, and is an influence of every job of the task that called
  it: a new matching file changes their fingerprints.
- **No network, no clock, no random numbers.**
- **No environment variables.** A recipe can't read the environment; see
  below for how a job gets a variable.
- **The same everywhere.** The same recipe with the same parameters,
  configuration and glob results evaluates to the same result on Linux,
  macOS and Windows.

Configuration attributes are inputs too, and they are recorded:
[a task's jobs are fingerprinted with exactly the attributes it reads](switch.md#reads-decide-what-rebuilds).

What a job does when it runs is confined the same way, by the
[sandbox](../rules/sandbox.md): it reads only what it declares and has no
network, unless its rule grants it the
[network capability](../rules/writing-rules.md#capabilities).

## Environment variables

A job's environment holds only what the sandbox sets (such as `PATH`,
`HOME` and `TMPDIR`) plus the variables its task asks for. A task's `env`
list names variables of the client's environment to pass into its jobs:

```jolt
task lib {
  use rule.cxx.library
  env         = ["CC_LAUNCHER"]
  cxx.sources = glob("src/*.cpp")
}
```

Only the listed variables are passed, and their values are influences:
changing `CC_LAUNCHER` from `ccache` to `sccache` changes the fingerprints
of the jobs of `lib`. Any other variable of your shell, such as a secret,
never reaches a job.

The values are the client's, those of the `jolt` process that runs the
build:

- A job that runs on a worker in a [remote build](../remote-builds.md)
  gets the client's value, never the worker's, so it has the same
  fingerprint as on your machine.
- A listed variable that your environment doesn't set isn't set in the
  job either. Set to the empty string, it is passed empty, and that gives
  the jobs other fingerprints than leaving it unset.
- The list applies to every job of the task, whichever of its rules
  declares the job, and to no job of its dependencies; each task lists its
  own.
- The list can't name a variable the sandbox sets: `PATH`, `HOME`,
  `USERPROFILE`, `TMPDIR`, `TEMP`, `TMP`, `LANG`, `TZ`,
  `PYTHONDONTWRITEBYTECODE`, `USER`, `LOGNAME`, `SystemRoot` or
  `NUMBER_OF_PROCESSORS`. `env = ["PATH"]` is an error naming the
  variable and the line. A variable that the job's image sets in its
  `ENV` gets your value instead.
- When a dependency also exports a listed variable with `export env`, the
  export wins: `NAME = "..."` replaces your value, and `NAME += [...]`
  puts its entries before it.

Tasks can also give variables to the jobs of the tasks that require them
with `export env`; see
[Configurations and toolchains](../guide/configurations.md#environment-variables-from-a-task).

### Where a job's environment comes from

Everything in a job's environment comes from one of these, and nothing
else of your environment or a worker's reaches it:

| Source | Variables |
| --- | --- |
| The [sandbox](../rules/sandbox.md#environment) | `PATH`, `HOME`, `TMPDIR`, `TEMP`, `TMP`, `LANG`, `TZ`, `USER`, `LOGNAME` and the like; inside an [image](../guide/containers.md#running-jobs-inside-an-image), the image's `ENV` instead |
| The task's `env` list | The listed variables, with the client's values |
| `export env` of its dependencies and of its configuration's toolchain task | What they export; `PATH` entries come first |
| A Nix toolchain | Its Nix variables |
| The jobserver | `MAKEFLAGS`, for `make`, `ninja` and other jobserver clients |
| [Secrets](../rules/writing-rules.md#capabilities) its rule grants | `JOLT_SECRET_<NAME>` |
| A builtin rule, for its own jobs | What its guide documents, such as `JOLT_GENERATED_DIR` for cargo |

[Python jobs](../rules/python.md) are no exception: they get the same
environment, and their `python3` also ignores the `PYTHON*` variables.

Jolt itself still reads its own environment, but never while it evaluates
a recipe: it finds host programs, system libraries and toolchains on
`PATH` (through the build's Nix shell's variables when the workspace names
one), and fingerprints them by their files, not by the variables; and it
reads its own settings, such as proxies and the values of secrets, which
aren't part of any fingerprint.

A string can still name a variable for a command to expand in the job's
own environment: write `\${HOME}`, and the command gets the text `${HOME}`
([Evaluation time and job time](expressions.md#evaluation-time-and-job-time)).

Next: [Rules and jobs](../rules/writing-rules.md).
