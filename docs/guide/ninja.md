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
a `depfile`, a compile counts the headers it read, so a header change
reruns only the compiles that include it.

## A generated build file

`ninja.file` may name another job's output, as a generator's:

```jolt
task gen {
  g = use rule.mygen          # its job writes out/build.ninja
  use rule.ninja { file = g.file }
}
```

The import job waits for the generator's job. The generated file may name
the workspace's sources by their absolute paths.

## What the import refuses

The import job fails, naming the edge's first output, for:

- an output that is a source file, or that is outside the build directory;
- an input that doesn't exist and that no edge outputs;
- an absolute path that isn't below the build directory, a workspace, the
  toolchain, a granted host program or `/bin/sh`;
- an edge with `dyndep`, which isn't supported yet.

A target that isn't in the file fails it too (with `ninja.opaque = true`,
evaluation, for a workspace file). Edges with `generator = 1`, which
regenerate the file, aren't imported; `restat` and `pool` are ignored.
