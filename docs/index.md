# Jolt

Jolt is a build tool for large, multi-language codebases, with C and C++
first. You describe what to build in **recipes**, files named `jolt.build`
written in a small domain-specific language. Jolt turns them into a stream
of **jobs**: one job per compile, per link, per download, per code
generator run. Every job that runs a command runs in a sandbox, and every
result is cached under a **fingerprint** of everything that influenced it,
so nothing is built twice.

A recipe looks like this:

```jolt
task hello {
  use rule.cxx.executable
  requires    = [greet]
  cxx.sources = ["main.cpp"]
}
```

It defines a **task** named `hello`. The task uses a **rule**, a reusable
description of how to build one kind of thing; `rule.cxx.executable` knows
how to compile and link a C or C++ program. The task tells the rule which
sources to compile, and says that it requires another task, the library
`greet`. Then you ask for it by name:

```sh
jolt build hello
```

Jolt builds `greet`, then `hello`, and the next time builds only what
changed since. You don't need to know more than this to start:
[Getting started](getting-started.md) takes it from here, one step at a
time.

## Why Jolt is built this way

- **Recipes are data, not programs.** The language has no user-defined
  functions, no unbounded loops and no access to the clock, the network or
  the environment. Recipes evaluate fast, the same way on every machine, and
  Jolt can hash them without running anything.
- **Everything is a job.** Finding recipes, parsing them, evaluating tasks,
  looking up the cache and running compilers are all jobs. A compile of an
  application starts as soon as the headers it needs are available, without
  waiting for the libraries it links to finish.
- **Jobs are sandboxed.** A job can read only what it declares, write only
  its own output directory, and has no network. A job that breaks these
  rules fails, so a cached result can be trusted.
- **Results are cached by fingerprint.** A job whose influences haven't
  changed is never run again, in this workspace, in another checkout, or
  for anyone else who shares the cache.

## Concepts at a glance

The documentation uses these words throughout. The tutorial introduces
each of them where it is first needed, so there is no need to learn the
table by heart; come back to it when a word is unclear.

| Term | Meaning |
| --- | --- |
| workspace | The directory tree marked by a `jolt.workspace` file at its root. |
| recipe | A file named exactly `jolt.build`, at most one per directory. |
| task | A named, parameterizable unit of work defined in a recipe, such as a library or an executable. |
| task instance | A task with all of its parameters bound, in one configuration. This is what gets built. |
| rule | Reusable recipe logic, such as `rule.cxx.library`, that a task uses. A rule never runs by itself. |
| job | One unit of execution, such as one compile. Rules declare jobs. |
| artifact | The cached output of a job, keyed by its fingerprint. |
| named artifact | One of the artifacts a task publishes, such as `headers`, `archive` or `bin`. |
| configuration | A named set of attributes (OS, architecture, toolchain, ...) in `jolt.workspace`. |
| preset | A named group of values that several tasks apply with `use preset.<name>`. |
| class, component | A class is a reusable set of task definitions; a component applies classes to stamp out tasks. |
| host program | A program installed on the machine, such as `python3`, that a rule's jobs may run. |
| toolchain | A compiler suite: gcc, clang or msvc. |

## Where to go next

If you are new to Jolt, read the first two in order. Together they are
the **tutorial**: it builds one small example workspace, a library and a
program that greets you, and every page adds one feature of Jolt to it.
You can type along, or look at the finished state of each page in
`examples/tutorial/` in the Jolt repository.

- [Getting started](getting-started.md) creates the example, builds it and
  tours the `jolt` commands.
- The [language tutorial](language/files-and-syntax.md) continues with the
  same example, from the syntax of a recipe up to classes that generate
  tasks.

The rest can be read in any order, when you need it:

- [Writing rules](rules/writing-rules.md) shows how to teach Jolt a new
  kind of job, such as a code generator.
- The [builtin rules guide](guide/cxx.md) has a page for each kind of
  build that Jolt knows: C and C++, CMake projects, Rust, Go, Python,
  containers, downloads and more.
- [Caching and fingerprints](caching.md), [The shared cache](shared-cache.md) and
  [Remote builds](remote-builds.md) explain how results are reused, shared
  between machines, and built on a cluster.
- [Setting up a cluster](cluster.md) gets a team a build cluster with two
  commands, and [Setting up a cluster by hand](cluster-by-hand/index.md)
  shows how to run its shared cache, scheduler and workers yourself.
- [Third-party packages (joltpkgs)](joltpkgs.md) shows how to use libraries
  such as fmt, zlib and OpenSSL without writing recipes for them.
- The [reference](reference/builtin-rules.md) lists every builtin rule
  param, workspace setting, keyword, function and command-line option.
- `examples/` in the Jolt repository holds a runnable workspace for each
  area; its `README.md` lists them.

## Status of this documentation

This documentation describes the behavior that Jolt's approved
requirements specify, and leaves out what isn't implemented yet. There are
releases of the `jolt` client for Linux and Windows on x86-64 and for macOS
on Apple silicon; [Getting started](getting-started.md#install-jolt) shows
how to install one. Linux is the most complete. What differs on macOS and
Windows is under [Other platforms](rules/sandbox.md#other-platforms).
