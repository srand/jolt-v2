# Ninja build files

Some projects come with a `build.ninja` written by hand, or with a
generator (gn, a configure script) that writes one. Jolt builds such a file
with the builtin rule `rule.ninja`, without CMake or Meson. Like
[rule.cmake](cmake.md) and [rule.meson](meson.md), its param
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

`jolt build hello` runs the jobs `ninja.edge main.o`, `ninja.edge util.o`
and `ninja.edge hello`. The file's directory is the **build directory**:
Ninja's relative paths are relative to it, its files that no edge outputs
are the sources, and the edges' outputs are written in their jobs' output
directories, never into the workspace. The `files` artifact lists the
targets' outputs (`ninja.targets`, or Ninja's default targets);
`r.out / "<path>"` names an output for a typed artifact.

`cc` is the configuration's toolchain: commands find its programs and the
host programs the task grants on `PATH`, and `CC`, `CXX` and `AR` name
its drivers and archiver. A command that runs anything else fails its job
with the sandbox's error. Grant a program with
`use rule.ninja { use host.python3 }`; add variables with
`ninja.env = { "NAME" = "value" }`.

A changed source reruns only the edges that read it. With `deps = gcc` and
a `depfile`, or `deps = msvc` (the `/showIncludes` lines of its output,
which aren't shown, with Ninja's `msvc_deps_prefix`), a compile counts the
headers it read, so a header change reruns only the compiles that include
it: headers below the build directory, elsewhere in its workspace through
`../`, and in dependencies' artifacts.

A compile can read the headers of the directory tree that the build file's
paths reach: the nearest directory that holds the build directory and every
path its edges name, in their files or their commands, through `../` or by
an absolute path into the same workspace (or artifact, for a generated
build file). For `project/build/build.ninja` compiling `../src/a.c`, or
compiling with `-I../inc`, that is `project/`, so `#include "../inc/x.h"`
in `a.c` finds `project/inc/x.h` though no edge names it; a build file that
names `/<workspace>/lib/a.c` and `-I/<workspace>/lib/include` reaches the
whole workspace. A worker of a cluster gets the tree's files with the
job; a build file that names workspace files by absolute paths builds
only on the client's machine for now, as those paths are the client's. A header outside the tree isn't
there: name a path near it in an edge, or put the build directory where its
paths reach it. When no path leaves the build directory, the tree is the
build directory itself.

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

## Paths outside the build directory

A relative path that leaves the build directory, such as `../src/a.c`
from `build/build.ninja`, is read from where the build directory is: in
the workspace for a workspace file, or in the artifact that holds a
generated one, as many levels up as the file goes. Jobs see that
workspace or artifact at a fixed path below `/jolt/ninja`, with the build
directory at its place in it (`/jolt/ninja/build`), so a `../` path names
the same file in a job as on disk, and an edge's fingerprint is the same
in every checkout. The import fails for a `../` path that leaves the
workspace or the artifact.

## A generated build file

`ninja.file` may name another job's output, as a generator's:

```jolt
task gen {
  g = use rule.mygen          # its job writes out/build.ninja
  use rule.ninja { file = g.file }
}
```

The import job waits for the generator's job. The generated file may name
the workspace's sources by their absolute paths, and the files of the
task's dependencies' artifacts by the paths where the generator saw them
staged, below `/jolt/deps` (as `${hdr}` gives a param
`hdr: path = deps.vh.hdr`): a job that reads one reads it from that
artifact and waits for the job that produced it.

## What the import refuses

The import job fails, naming the edge's first output, for:

- an output that is a source file, or that is outside the build directory;
- an input that doesn't exist and that no edge outputs;
- an absolute path that isn't below the build directory, a workspace, a
  dependency's staged artifact, the toolchain, a granted host program or
  `/bin/sh`, and a `../` path that leaves the workspace or the artifact
  the build directory is in;
- an edge with `dyndep`, which isn't supported yet.

A target that isn't in the file fails it too (with `ninja.opaque = true`,
evaluation fails instead for a workspace file; a generated file can only
be read once it exists). With `ninja.opaque = true`, the import job still
runs first, and is shown, to read the file. Edges with `generator = 1`, which
regenerate the file, aren't imported; `restat` and `pool` are ignored.
