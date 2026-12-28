# No hidden inputs

Every page so far relied on one promise: when Jolt says a result is
already in the cache, that result is the one a fresh build would produce.
Jolt caches every job's result under a fingerprint of its influences, and
may hand that result to anyone who shares the cache. The promise holds
only if nothing influences a result without being in its fingerprint. An
input that isn't is a **hidden input**, and this page is about how Jolt
keeps them out: what a recipe can't do, what a job can't see, and the one
door through which a value of your environment reaches a job. It builds on
[Classes and components](classes.md), and it is the last page of the
tutorial.

!!! note "The example"
    This page starts from `examples/tutorial/classes/` in the Jolt
    repository and leaves the workspace as `examples/tutorial/hermetic/`.
    `hello --version` also prints the date the program was built, and the
    task `hello` passes one environment variable, `SOURCE_DATE_EPOCH`, to
    its jobs so that the date can be pinned. That changes
    `hello/jolt.build` and `hello/main.cpp`.

## What a recipe can't do

The language is built so that recipes can't have hidden inputs:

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

You have met most of these on the way. The sources of `greet` are a
`glob`, and a new file in `greet/src/` changes what is built. The variant
that `hello` reads from its configuration is recorded:
[a task's jobs are fingerprinted with exactly the attributes it reads](switch.md#reads-decide-what-rebuilds).
Nothing else from outside the recipes gets in.

What a job does when it runs is confined the same way, by the
[sandbox](../rules/sandbox.md): it reads only the files it declares and
has no network, unless its rule grants it the
[network capability](../rules/writing-rules.md#capabilities). And its
environment variables are not those of your shell.

## What the page adds

A program that tells when it was built is a classic way to break a cache.
In C and C++ the macro `__DATE__` is the date of the compile. Add it to
the version line:

**`hello/main.cpp`** (part)

```cpp
        std::cout << "hello (" << HELLO_VARIANT << "), with greet " << greet::Version() << ", built " << __DATE__ << "\n";
```

The date is an input of the compile that no recipe mentions: the compiler
reads the machine's clock. Jolt can't see that. It would compile
`main.cpp` today, cache the result, and hand out a program that says
"built today" for as long as nothing else changes. The recipe language
has no clock, but a compiler has one.

Compilers have an answer to this: when the environment variable
`SOURCE_DATE_EPOCH` is set, GCC and Clang use its value, in seconds since
1970, as the time of the build. A build that sets it gets the same
program whenever it runs. But a job doesn't see your shell's environment,
so the task has to ask for the variable. In the task `hello`, add an `env`
line after `cxx.sources`:

**`hello/jolt.build`** (part)

```jolt
  cxx.sources = ["main.cpp"]
  env         = ["SOURCE_DATE_EPOCH"]
```

Build with the variable set to one day after the start of 1970, and ask
the program:

```console
$ SOURCE_DATE_EPOCH=86400 jolt build hello
succeeded index . (0.0 s)
succeeded toolchain.discover linux-amd64-gcc (0.3 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.8 s
$ .jolt/out/linux-amd64-gcc/hello/bin/hello --version
hello (debug), with greet 1.2.0, built Jan  2 1970
```

Now change the value to two days and build again:

```console
$ SOURCE_DATE_EPOCH=172800 jolt build hello
succeeded index . (0.0 s)
succeeded toolchain.discover linux-amd64-gcc (0.3 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.8 s
$ .jolt/out/linux-amd64-gcc/hello/bin/hello --version
hello (debug), with greet 1.2.0, built Jan  3 1970
```

The compile ran again (and Jolt looked for the toolchain again),
although no file changed: the variable's value is
an influence of the jobs of `hello`. And with the first value again, the
first result comes back from the cache without a compile:

```console
$ SOURCE_DATE_EPOCH=86400 jolt build hello
succeeded index . (0.0 s)
$ .jolt/out/linux-amd64-gcc/hello/bin/hello --version
hello (debug), with greet 1.2.0, built Jan  2 1970
```

The input is no longer hidden. It has a name in the recipe, its value is
in the fingerprints, and a project would set it in its CI and release
scripts, for example to the time of the commit being built.

Only `hello`'s jobs were affected. `greet`, `text` and `banner` don't
list the variable, so their jobs neither see it nor depend on it.

## Environment variables

A job's environment holds only what the sandbox sets (such as `PATH`,
`HOME` and `TMPDIR`) plus the variables its task asks for. A task's `env`
list names variables of the client's environment to pass into its jobs.
(The **client** is the `jolt` program you run, as opposed to the workers
of a build cluster.)

Only the listed variables are passed, and their values are influences, as
you just saw. Any other variable of your shell, such as a secret, never
reaches a job. Another common use is a variable that a tool reads; this
task, which isn't part of the tutorial workspace, passes one:

```jolt
task lib {
  use rule.cxx.library
  env         = ["CC_LAUNCHER"]
  cxx.sources = glob("src/*.cpp")
}
```

Changing `CC_LAUNCHER` from `ccache` to `sccache` changes the fingerprints
of the jobs of `lib`.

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
  `PYTHONDONTWRITEBYTECODE`, `USER`, `LOGNAME`, `SystemRoot`,
  `NUMBER_OF_PROCESSORS` or `LOCALAPPDATA`. `env = ["PATH"]` is an error naming the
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

## Where to go from here

That was the language. The example workspace now uses every part of it,
and `examples/tutorial/hermetic/` is its final state.

- [Rules and jobs](../rules/writing-rules.md) shows the other side: how
  to write a rule of your own, the thing a task uses.
- The [guides](../guide/cxx.md) go deep on one kind of build each: C and
  C++, Rust, Go, Python, containers and more.
- [Caching](../caching.md), [the shared cache](../shared-cache.md) and
  [remote builds](../remote-builds.md) explain how results are shared
  between machines.
- The [reference](../reference/language.md) has every construct of the
  language in one place.

Next: [Rules and jobs](../rules/writing-rules.md).
