# Ninja build files

Some projects come with a `build.ninja` written by hand, or with a
generator (gn, a configure script) that writes one. Jolt builds such a file
with the builtin rule `rule.ninja`, without CMake or Meson. This page
shows how, which files the build's commands can read, and which build
files Jolt refuses. For a CMake or Meson project, use
[rule.cmake](cmake.md) or [rule.meson](meson.md) instead, which generate
the Ninja file themselves.

The page builds on [C and C++](cxx.md), which explains the terms used
here: a **task** is a named unit of work in a `jolt.build` file, a
**rule** is the build logic a task applies with `use rule.<name>`, a
**job** is one unit of work that Jolt schedules, runs and caches, and a
task's **artifacts** are what it publishes.

A Ninja file is a list of **edges**: build steps, each with a command,
the files it reads and the files it writes. Like rule.cmake and
rule.meson, the rule can run them in two ways, and its param
`ninja.opaque` chooses how:

- **`ninja.opaque = false`**, the default, reads the file and runs **one
  job per edge** that the targets need, each cached and scheduled on its
  own.
- **`ninja.opaque = true`** runs **one `ninja` job** over the whole file.

All params start with `ninja.`; see the
[reference](../reference/builtin-rules.md#ruleninja).

## Building a handwritten build.ninja

```ninja
# hello/build.ninja
rule cc
  command = cc -MD -MF $out.d -c $in -o $out
  deps = gcc
  depfile = $out.d
rule link
  command = cc $in -o $out
build main.o: cc main.c
build util.o: cc util.c
build hello: link main.o util.o
```

```jolt
task hello {
  r = use rule.ninja
  export bin { program = r.out / "hello" }
}
```

The build file compiles two C sources and links them into `hello`. The
recipe beside it, `hello/jolt.build`, needs no param: `ninja.file`
defaults to `build.ninja` in the recipe's directory.

`jolt build hello` first runs a `ninja.import` job, which reads the file
and runs no command, and then the jobs `ninja.edge main.o`,
`ninja.edge util.o` and `ninja.edge hello`, one per edge.

- **The build directory.** The file's directory is the **build
  directory**: Ninja's relative paths are relative to it. Its files that
  no edge outputs are the sources. The edges' outputs are written in
  their jobs' output directories, never into the workspace.
- **The artifacts.** The task's `files` artifact lists the targets'
  outputs. The targets are those `ninja.targets` names, or else Ninja's
  default targets. `files` is a plain list of files; for a task that
  other tasks should be able to use as a program or a library, export a
  typed artifact too. That is what the recipe's two lines do:
  `r = use rule.ninja` assigns the rule's result to `r`, whose `out` is
  the build directory's outputs, and the `export bin` line publishes the
  output `hello` as the `program` of the task's `bin` artifact.
  `r.out / "<path>"` names any output this way.
- **The programs commands may run.** The edges run in the
  [sandbox](../rules/sandbox.md), where a command finds only the programs
  it was given. `cc` in the file above is the compiler of the
  configuration's toolchain: commands find the toolchain's programs on
  `PATH`, and `CC`, `CXX` and `AR` name its drivers and archiver. A
  command that runs anything else doesn't find the program and fails; in
  an audit ([`jolt build --audit`](../rules/sandbox.md#audits)) its
  job fails with the sandbox's error naming the program.
  Grant a [host program](../rules/tools-and-hosts.md#host-programs), a
  program installed on the machine that the workspace defines by name,
  with `use rule.ninja { use host.python3 }`; commands find it on `PATH`
  too. Add environment variables with `ninja.env = { "NAME" = "value" }`.

A changed source reruns only the edges that read it. For compiles, the
headers count too, if the edge reports them. An edge does that with
`deps = gcc` and a `depfile`, as in the file above, or with `deps = msvc`
(the `/showIncludes` lines of its output, which aren't shown, with
Ninja's `msvc_deps_prefix`). Such a compile counts the headers it read,
so a header change reruns only the compiles that include it. This covers
headers below the build directory, elsewhere in its workspace through
`../`, and in dependencies' artifacts.

### Which headers a compile can read

A Ninja file doesn't list the headers its compiles include, so Jolt must
decide which files to make readable for them. A compile can read the
headers of the directory tree that the build file's paths reach. That
tree is the nearest directory that holds the build directory and every
path its edges name, in their files or their commands, through `../` or
by an absolute path into the same workspace (or artifact, for a
[generated build file](#a-generated-build-file)).

- When no path leaves the build directory, the tree is the build
  directory itself.
- For `project/build/build.ninja` compiling `../src/a.c`, or compiling
  with `-I../inc`, the tree is `project/`. So `#include "../inc/x.h"` in
  `a.c` finds `project/inc/x.h` though no edge names it.
- A build file that names `/<workspace>/lib/a.c` and
  `-I/<workspace>/lib/include` reaches the whole workspace.

A header outside the tree isn't there for the compile. To reach it, name
a path near it in an edge, or put the build directory where its paths
reach it.

In a [remote build](../remote-builds.md), a worker of the cluster gets
the tree's files with the job. A build file that names workspace files by
absolute paths builds only on the client's machine for now, as those
paths are the client's.

### cl's options and Windows paths

Jolt checks every absolute path an edge names (see
[What the import refuses](#what-the-import-refuses)). The options of
msvc's `cl` start with `/` and so look like absolute paths; they are told
apart as follows.

On an edge with `deps = msvc`, and on every edge when the configuration's
execution platform is Windows, a word such as `/c`, `/Fo$out`, `/I` or
`/showIncludes` that names no existing file or directory is an option,
not an absolute path, so cl's options may be written either way. A path
after an option, as in `/I/opt/include`, is still checked. When the
execution platform is Windows, absolute paths are those with a drive
letter (`C:\`) and `\\server\share` paths.
A known limitation: `\\server\share` paths are always outside what jobs
may read for now, even on a share that holds the workspace, so the import
fails for them.

### Commands on Windows

On Windows, Ninja starts an edge's command itself, without a shell, and
Jolt does the same: a command's first word must be a program, and `&&`,
`>` or `|` in it are passed to that program as they are. A command that
needs a shell says so, as with Ninja itself: `cmd /c echo hello > $out`.
On Linux and macOS commands run with `/bin/sh -c`.

## Paths outside the build directory

Build files often keep their sources outside the build directory and
name them with `../`. That works. A relative path that leaves the build
directory, such as `../src/a.c` from `build/build.ninja`, is read from
where the build directory is: in the workspace for a workspace file, or
in the artifact that holds a generated one, as many levels up as the file
goes.

Jobs see that workspace or artifact at a fixed path below `/jolt/ninja`,
with the build directory at its place in it (`/jolt/ninja/build`). So a
`../` path names the same file in a job as on disk, and an edge's
fingerprint (the hash its result is cached under) is the same in every
checkout. The import fails for a `../` path that leaves the workspace or
the artifact.

## A generated build file

The build file needn't be in the workspace. `ninja.file` may name another
job's output, such as the file a generator writes when the build runs:

```jolt
task gen {
  g = use rule.mygen          # its job writes out/build.ninja
  use rule.ninja { file = g.file }
}
```

Here `rule.mygen` stands for a rule of the workspace (see
[Rules and jobs](../rules/writing-rules.md)) whose job runs the generator
and which provides the generated file as `file`. The first `use` line is
assigned to the result `g`, and the use block of `rule.ninja` reads
`g.file`.

The import job waits for the generator's job. Generators tend to write
absolute paths, and the generated file may name:

- the workspace's sources by their absolute paths;
- the files of the task's dependencies' artifacts by the paths where the
  generator saw them staged, below `/jolt/deps` (as `${hdr}` gives a
  rule's param `hdr: path = deps.vh.hdr`). A job that reads one reads it
  from that artifact and waits for the job that produced it.

## What the import refuses

Not every edge can become a job. The import job fails, naming the edge's first output, for:

- an output that is a source file, or that is outside the build directory;
- an input that doesn't exist and that no edge outputs;
- an absolute path that isn't below the build directory, a workspace, a
  dependency's staged artifact, the toolchain, a granted host program or
  `/bin/sh`, and a `../` path that leaves the workspace or the artifact
  the build directory is in;
- an edge with `dyndep`, which isn't supported yet.

A target that isn't in the file fails the import too. With
`ninja.opaque = true`, evaluation fails instead for a workspace file,
before any job runs; a generated file can only be read once it exists.

With `ninja.opaque = true`, the import job still runs first, and is
shown, to read the file. The one `ninja` job then runs `ninja` on 4 CPUs,
which a `resources ninja { cpus = ... }` block in the task changes (see
[Resources](../rules/resources.md)).

Edges with `generator = 1`, which regenerate the file, aren't imported;
`restat` and `pool` are ignored.
