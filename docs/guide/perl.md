# Perl and CPAN modules

A configuration can name a perl toolchain: one interpreter, and a set of
pure-Perl CPAN distributions pinned by their hashes. Jobs that run
`${toolchain.perl}`, and rule.autotools's autoreconf, then run that
interpreter, with those modules on `@INC`. The distributions are fetched
by Jolt itself and checked against their hashes; no job gets network
access.

## A perl toolchain in the configuration

The builtin toolchain `perl` is the `perl` on `PATH` (in a workspace with
a [Nix shell](configurations.md), the shell's `PATH`), with its symbolic
links followed. Define one with a version and a modules file in a
`*.rules` file of the rules directory, and name it in the configuration's
toolchain list next to its C/C++ one:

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

`version` matches the interpreter's `$^V` without its `v` as for any
toolchain: `"5.38"` matches 5.38.2 but not 5.3.8. A `perl` of another
version fails the build before it starts. A configuration that names no
perl toolchain uses the builtin `perl` for its jobs that use perl, without
modules and without a version to match.

The interpreter's identity, which the fingerprint of every job that uses
it covers, is its version and the content of its executable, of its core
library directories (its `Config`'s `privlib` and `archlib`, and the
directory of its `Config.pm` when that is neither, as Debian's
`perl-base`) and of the `libperl` it loads; for an interpreter in the Nix
store, the names of its store paths. Its vendor and site directories
(`vendorlib`, `vendorarch`, `sitelib`, `sitearch`) aren't part of it, and
jobs can't read them: modules installed on the machine aren't visible.
Neither are the machine's `PERL5LIB`, `PERLLIB` and `PERL5OPT`. A Nix perl
built with `perl.withPackages` has its modules in its closure, which jobs
read.

A configuration with an image root (`root = task ...`) can't name a perl
toolchain: jobs that use perl there run the image's `perl`.

## The modules file

`modules` names a file of CPAN distributions, relative to the `*.rules`
file. Each entry is the archive's path below `authors/id/` on a CPAN
mirror and its sha256:

```text
# rules/cpan.lock
E/ET/ETHER/Try-Tiny-0.31.tar.gz --hash=sha256:3300d31d8a4075b26d8f46ce864a1d913e0e8467ceeba6655d5d2b2e206c11be
```

Comments and blank lines are allowed. An entry without a hash or with a
malformed one, a path not of the form
`<letter>/<two letters>/<author>/<archive>.tar.gz`, two entries of one
distribution, or any other line is an evaluation error naming the file,
the line and the entry.

For each configuration whose perl toolchain sets modules, Jolt runs two
jobs, named by the toolchain and the configuration:

- `perl538@linux-amd64 perl.fetch` fetches each archive from the mirror,
  `<mirror>/authors/id/<path>`, and checks its sha256. The mirror is the
  `CPAN_MIRROR` of the `jolt` process, `https://cpan.metacpan.org` if it
  is unset; it must be an `https://` URL. A worker that runs the job
  fetches from that mirror, not its own.
- `perl538@linux-amd64 perl.lib` runs the toolchain's interpreter in its
  sandbox, without network, to unpack the archives and copy the `.pm` and
  `.pod` files below each one's `lib/` into one library directory. No code
  of the distributions runs (no `Makefile.PL`). A distribution with XS
  code (a `.xs` file) or that declares `dynamic_config` true in its
  `META.json` fails the job: only pure-Perl distributions are installed.
  So does a module a distribution requires at runtime (`META.json`'s
  `prereqs` `runtime` `requires`) that neither the interpreter's core
  library nor another entry provides; pin it too.

Both are found in the cache while the interpreter and the modules file are
unchanged; two configurations with different modules files get libraries
of their own. Jobs that use the toolchain read the library at a fixed
path, the same on every machine, on `@INC` (through `PERL5LIB`) ahead of
the core library.

## Running perl in a rule

A rule's job uses the toolchain when its command holds `${toolchain.perl}`,
the interpreter's path as the job sees it:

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

rule.autotools's configure job runs autoreconf, autoconf, autoheader,
autom4te, aclocal and automake with the toolchain's perl when the project
has no `configure` ([autotools](autotools.md)).

## A perl from a task

`task = <task>` instead of a version takes the interpreter from a task's
export toolchain, as for C/C++ and python toolchains:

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

`perl` is relative to the outputs of the task's jobs, and its core
library directories, the `privlib` and `archlib` of its `Config`, must be
in the same output: the jobs that use it see only that, wherever it is
staged, so the perl must be built relocatable (`-Duserelocatableinc`).
Each job that uses it first runs it in its own sandbox, before its
commands, to ask for those two directories; one outside the toolchain's
output fails the job with an error naming the task and the directory. A
program a task built never runs outside a sandbox. The toolchain's
identity is its kind and the fingerprints of the jobs that produce it.

## With --remote

Workers report the `perl` on their `PATH` as a toolchain of kind `perl`,
and the scheduler chooses one identity per configuration, as for go, rust
and python ([workers](../workers.md)). Jobs that use perl go only to
workers that report it.
