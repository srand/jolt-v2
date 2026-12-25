# Perl and CPAN modules

This page is about the Perl that runs inside your build: scripts that a
rule of yours runs with perl, and the autotools programs, which are
written in Perl. Read it when such a script needs CPAN modules, or when
you want every machine to run the same version of perl.

Jolt has no rule that "builds" Perl code. Instead, a configuration names
a **perl toolchain**: one interpreter, and a set of pure-Perl CPAN
distributions pinned by their hashes.

- Jobs that run perl then run that interpreter, with those modules on
  `@INC`, perl's module search path. Those jobs are the ones whose command
  holds `${toolchain.perl}`, and rule.autotools's autoreconf.
- Jolt fetches the distributions itself and checks them against their
  hashes. No job gets network access, and no `cpan` client runs.

The page uses these terms, which the tutorial introduces:

- A **rule** is reusable build logic that tasks apply. It declares
  **jobs**: the units that Jolt schedules, runs and caches
  ([Rules and jobs](../rules/writing-rules.md)).
- Each job runs in a **sandbox**, where it can read only its declared
  inputs, its dependencies' results and its toolchain, and has no network
  ([The sandbox](../rules/sandbox.md)).
- A job's **fingerprint** is a hash of everything that influences its
  result. A job whose fingerprint is already in the cache isn't run: its
  cached result is used instead
  ([Caching and fingerprints](../caching.md)).
- A **configuration** is a named set of attributes in `jolt.workspace`
  that says what to build for: the OS, the architecture and the
  **toolchains** its jobs run
  ([Configurations and toolchains](configurations.md)).
- An **evaluation error** is an error Jolt finds when it evaluates the
  recipes, before any job runs.

## A perl toolchain in the configuration

The builtin toolchain `perl` is the interpreter installed on the machine:
the `perl` on `PATH`, with its symbolic links followed. In a workspace
with a [Nix shell](configurations.md), it is the `perl` on the shell's
`PATH`. It has no modules beyond perl's core library.

To require a version or to add modules, define a toolchain based on it,
in a `*.rules` file of the workspace's rules directory, the directory
that `jolt.workspace` names with `rules`. Then name it in the
configuration's `toolchain` list, next to its C/C++ one:

```jolt
# rules/toolchains.rules
toolchain perl538 : perl {
  version = "5.38"
  modules = "cpan.lock"
}
```

```jolt
# jolt.workspace
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "perl538"]
}
```

`perl538` is the builtin `perl` with two additions: its version must be
5.38, and it has the modules that the file `rules/cpan.lock` pins.
[The modules file](#the-modules-file) below describes that file.

`version` is compared with the interpreter's `$^V` without its `v`, as
for any toolchain: it must be equal to it, or a prefix of it that ends
before a dot. `"5.38"` matches 5.38.2 but not 5.3.8. A `perl` of another
version fails the build before it starts.

You don't have to name a perl toolchain. A configuration that names none
uses the builtin `perl` for its jobs that use perl, without modules and
without a version to match.

### What the jobs see of the interpreter

The interpreter has an **identity**, which the fingerprint of every job
that uses it covers, so that those jobs run again when the interpreter
changes. The identity is:

- its version;
- the content of its executable;
- the content of its core library directories: its `Config`'s `privlib`
  and `archlib`, and the directory of its `Config.pm` when that is
  neither, as with Debian's `perl-base`;
- the content of the `libperl` it loads.

For an interpreter in the Nix store, the identity is the names of its
store paths instead.

What isn't part of the identity, jobs can't read:

- The interpreter's vendor and site directories (`vendorlib`,
  `vendorarch`, `sitelib`, `sitearch`). Modules installed on the machine,
  with the system's package manager or with `cpan`, are therefore not
  visible to jobs. A module a job needs must be in the modules file.
- The machine's `PERL5LIB`, `PERLLIB` and `PERL5OPT`.

One exception: a Nix perl built with `perl.withPackages` has its modules
in its closure, which jobs read.

A configuration with an image root (`root = task ...`), whose jobs run
inside a container image
([Running jobs inside an image](containers.md#running-jobs-inside-an-image)),
can't name a perl toolchain. Jobs that use perl there run the image's
`perl`.

## The modules file

`modules` names a file of CPAN distributions, relative to the `*.rules`
file. A distribution is the archive that a CPAN author uploads, and it
holds one or more modules. Each entry of the file is the archive's path
below `authors/id/` on a CPAN mirror, and its sha256:

```text
# rules/cpan.lock
E/ET/ETHER/Try-Tiny-0.31.tar.gz --hash=sha256:3300d31d8a4075b26d8f46ce864a1d913e0e8467ceeba6655d5d2b2e206c11be
```

The path pins the distribution's exact version, and the hash pins its
content, so every machine installs the same files.

Comments and blank lines are allowed. Each of these is an evaluation
error naming the file, the line and the entry:

- an entry without a hash, or with a malformed one;
- a path not of the form
  `<letter>/<two letters>/<author>/<archive>.tar.gz`;
- two entries of one distribution;
- any other line.

### How the modules are installed

For each configuration whose perl toolchain sets `modules`, Jolt runs two
jobs. They belong to the toolchain, not to a task, and are named by the
toolchain and the configuration:

- `perl538@linux-amd64 perl.fetch` fetches each archive from the mirror,
  at `<mirror>/authors/id/<path>`, and checks its sha256.
    - The mirror is the `CPAN_MIRROR` of the environment of the `jolt`
      process you run, or `https://cpan.metacpan.org` if that is unset.
      It must be an `https://` URL.
    - When the job runs on a worker, a machine of a build cluster, the
      worker fetches from that mirror, not from its own.
- `perl538@linux-amd64 perl.lib` builds the library. It runs the
  toolchain's interpreter in its sandbox, without network, to unpack the
  archives and copy the `.pm` and `.pod` files below each one's `lib/`
  into one library directory. No code of the distributions runs: no
  `Makefile.PL`.

Because no code of a distribution runs, only pure-Perl distributions can
be installed. The `perl.lib` job fails for:

- a distribution with XS code (a `.xs` file), which would have to be
  compiled;
- a distribution that declares `dynamic_config` true in its `META.json`,
  which means it must run code to know what it needs;
- a module that a distribution requires at runtime (`META.json`'s
  `prereqs` `runtime` `requires`) and that neither the interpreter's core
  library nor another entry provides. Pin the distribution that provides
  it too.

Both jobs are found in the cache while the interpreter and the modules
file are unchanged, so the archives are normally fetched once. Two
configurations with different modules files get libraries of their own.

Jobs that use the toolchain read the library at a fixed path, the same on
every machine. It is on `@INC` (through `PERL5LIB`) ahead of the core
library.

## Running perl in a rule

A rule's job uses the toolchain when its command holds the placeholder
`${toolchain.perl}`, which stands for the interpreter's path as the job
sees it:

```jolt
rule gen {
  param script: path
  job {
    inputs  = [script]
    outputs = ["out.txt"]
    run     = ["${toolchain.perl}", script, "${out}/out.txt"]
  }
}
```

This rule has one param, the script to run. Its job declares the script
as its input and `out.txt` as its output, and runs the toolchain's perl
on the script, with the output file's path as the script's argument
(`${out}` is the job's output directory). The script can `use` any module
of the modules file. [Rules and jobs](../rules/writing-rules.md) explains
how to write a rule like this one.

rule.autotools uses the toolchain too. When a project has no `configure`
script, its configure job runs autoreconf, autoconf, autoheader, autom4te,
aclocal and automake, which are Perl programs, with the toolchain's perl
([autotools](autotools.md)).

## A perl from a task

The interpreter doesn't have to be installed on the machine: a task of
your workspace can build or unpack it. The toolchain's definition then
sets `task = <task>` instead of a version, and takes the interpreter from
the task's `export toolchain` block, as for C/C++ and python toolchains
([A toolchain from a task](configurations.md#a-toolchain-from-a-task)):

```jolt
toolchain perlbuilt : perl { task = perl.build }
```

```jolt
task perl.build {
  use rule.whatever_builds_perl
  export toolchain {
    kind = "perl"
    perl = "install/bin/perl"
  }
}
```

In the export block, `kind` says which kind of toolchain the task
provides, and `perl` names the interpreter, relative to the outputs of
the task's jobs. (`rule.whatever_builds_perl` stands for a rule of your
own.)

The perl must be built relocatable (`-Duserelocatableinc`):

- Its core library directories, the `privlib` and `archlib` of its
  `Config`, must be in the same output as the interpreter. The jobs that
  use it see only that output, at whatever path it is staged.
- Each job that uses it first runs it in its own sandbox, before its
  commands, to ask for those two directories. A directory outside the
  toolchain's output fails the job, with an error naming the task and the
  directory.

A program a task built never runs outside a sandbox.

The identity of such a toolchain is its kind and the fingerprints of the
jobs that produce it.

## With --remote

`jolt build --remote` runs the jobs on the workers of a build cluster
([Remote builds](../remote-builds.md)). Workers report the `perl` on
their `PATH` as a toolchain of kind `perl`, and the scheduler, which
assigns jobs to workers, chooses one identity per configuration, as for
go, rust and python ([workers](../cluster-by-hand/workers.md)). Jobs that use perl go
only to workers that report it.
