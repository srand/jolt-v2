# Staging and packaging

Once the programs and libraries are built, a project usually has to put
them somewhere: a release directory with `bin/` and `etc/`, an SDK, a
tarball to upload, the build context of a container image. This page
shows the builtin rules that do that, and one that describes what went
into the result:

- `rule.tree` assembles a directory, such as a release's layout, an SDK or
  an image's build context, from workspace files, other tasks' programs
  and libraries, and what earlier rules of the same task produced;
- `rule.archive` packs a directory into a tar, tar.gz, tar.zst or zip
  archive whose bytes are the same on every machine;
- `rule.sbom` writes a software bill of materials of a task and
  everything it requires.

In another build system this is a script that runs `cp`, `tar` or `zip`.
Here Jolt performs the work itself, without running a command. The jobs
therefore need no host program (a program installed on the machine) and
no toolchain, give the same result on every machine, and are cached and
fingerprinted like any other job: a tree or an archive is made again only
when something it holds changes.

The page builds on [tasks and `requires`](../language/tasks.md), on
[use blocks](../language/data-flow.md), the `{ ... }` after a `use` line
that set a rule's params for that rule only, and on
[named artifacts](../language/artifacts.md), the outputs a task publishes
for the tasks that require it.

Reference: [rule.tree](../reference/builtin-rules.md#ruletree) and
[rule.archive](../reference/builtin-rules.md#rulearchive).

## Laying out a release

Say a task `app` links a program, and a release of it is a directory
with the program in `bin/`, a configuration file in `etc/` and the
documentation in `share/doc`. A task in `release/jolt.build` describes
that layout:

```jolt
# release/jolt.build
task app.release {
  requires = [app]
  use rule.tree {
    files = {
      "bin/app" = app.bin.program,
      "etc/app.conf" = "app.conf",
      "share/doc" = "docs",
    }
  }
}
```

`files` is a map. Each key is a path in the tree, and its value is the
source placed there:

- `"bin/app" = app.bin.program` places the program of the task `app`.
  `app.bin.program` reads the field `program` of `app`'s artifact `bin`,
  which is the linked executable. A task may read the artifacts only of
  tasks it requires, hence `requires = [app]`.
- `"etc/app.conf" = "app.conf"` places a workspace file. A plain string
  is a path relative to the recipe's directory, so this is
  `release/app.conf`.
- `"share/doc" = "docs"` places the workspace directory `release/docs`
  with everything below it.

`jolt build app.release` runs one job of the kind `tree`, shown in the
build's output as `app.release tree`. It waits for `app`'s link and then
copies the sources. The task publishes the result as its `tree` artifact,
which tasks that require `app.release` read as `app.release.tree.dir`.

### Other sources

A source may also be:

- a path below a dependency's directory, as
  `sdk.download.dir / "include"`, the directory `include` of what the
  task `sdk` downloaded;
- the result of an earlier use line of the same task, as `src.dir` of
  `src = use rule.http.get` ([Packing a release](#packing-a-release)
  shows results).

The key `"."` places a directory's contents at the root of the tree.

Files keep their executable flag and symbolic links their targets; a link
that leads outside the tree, or to nothing in it, fails the job.

### When the tree is built again

The tree job runs again only when a source changes: a file's content or
executable flag, a file added below a directory source, or a key. A tree
of workspace files doesn't depend on the
[configuration](configurations.md), the named target (OS, architecture,
toolchain) a task is built for, so it is built once for every
configuration.

### Conflicts and empty directories

Two sources that place files at the same path are an error naming the
path and both keys.

A workspace directory's empty directories aren't placed. The reason is
that Jolt tracks a workspace directory as the set of its files: a
directory's inputs are its files. An empty directory in a tree comes from
an artifact or a job's output.

## Packing a release

To ship the layout as one file, pack it with `rule.archive`. One task can
do both steps. For that, the first rule has to hand its directory to the
second, which is what a result is for: assign the use line to a name, and
the later use lines of the task read what the rule provides as fields of
that name ([How values reach rules](../language/data-flow.md)).

```jolt
task app.release {
  requires = [app]
  t = use rule.tree {
    files = {
      "bin/app" = app.bin.program,
      "etc/app.conf" = "app.conf",
    }
  }
  use rule.archive { dir = t.dir }
}
```

- `t = use rule.tree { ... }` lays out the tree and makes it the result
  `t`. `rule.tree` provides one field, `dir`, the tree's directory.
- `use rule.archive { dir = t.dir }` packs that directory.

A tree assigned to a name is only a result of the task. Unlike the
unassigned `use rule.tree` of the previous section, it publishes no
`tree` artifact of its own: the task's output is the archive.

The `archive` job waits for the tree job and writes `app.release.tar.gz`.
The task publishes it as its `dist` artifact, which a task that requires
`app.release` reads as `app.release.dist.file`.

Two params choose the file:

- `format` picks `tar`, `tar.gz` (the default), `tar.zst` or `zip`;
- `name` is the file's name without its extension, by default the task's
  name.

```jolt
task rootfs.zip {
  requires = [rootfs]
  use rule.archive {
    dir    = rootfs.tree.dir
    format = "zip"
    name   = "rootfs"
  }
}
```

This task packs the tree that another task, `rootfs`, publishes, into
`rootfs.zip`. `dir` may also be a workspace directory, whose files are
packed without its empty directories.

### The same archive on every machine

`tar` and `zip` record each file's modification time, owner and
permissions, so two machines that pack the same files normally get
different archives. `rule.archive` writes every entry with fixed
metadata (time 0, owner 0, mode 0755 or 0644 by the executable flag), in
path order. The same tree therefore gives the same archive, and the same
digest, on every machine, and changing a file's timestamp doesn't pack
the archive again.

## An image's build context

A container image built with `rule.oci.build`
([Container images](containers.md)) copies files from its build context,
by default the recipe's directory. A program that another task links
isn't in that directory. Lay out the context with `rule.tree` on an
earlier use line, and the image's `COPY` reads the program from there:

```jolt
task app.image {
  requires = [busybox, app]
  t = use rule.tree {
    files = {
      "Dockerfile" = "Dockerfile",
      "bin/app" = app.bin.program,
    }
  }
  use rule.oci.build { context = t.dir  source = "Dockerfile" }
}
```

with `app/Dockerfile`:

```dockerfile
FROM busybox:1.36
COPY bin/app /usr/bin/app
```

- The tree holds the Dockerfile and, as `bin/app`, the program of the
  task `app`.
- `context = t.dir` makes the tree the directory that `COPY` reads, so
  `COPY bin/app /usr/bin/app` copies the linked program into the image.
- `source = "Dockerfile"` is still the workspace's `app/Dockerfile`:
  `source` takes a workspace path only.
- `busybox` is the task that provides the base image the `FROM` line
  names.

The `oci.build` job waits for the tree job, and a change to `app`'s
program builds the tree and the image again. See
[Container images](containers.md).

## A bill of materials

A software bill of materials (SBOM) is a machine-readable list of what a
piece of software consists of and was built from. Jolt knows this from
the build itself, so `rule.sbom` writes it out for a task and everything
it requires, in CycloneDX 1.6 (the default) or SPDX 2.3 JSON. The document
lists:

- each task instance (a task with its params bound), with a version that
  changes when one of its jobs does;
- each download, git checkout, Go module, crate, image and system
  library, by its package URL and hash;
- the toolchains that build them.

It compiles nothing, and its document is the same on every machine, so
it is cached like any artifact.

Jolt scans no files for licenses, so a download has none in the document
until its task declares one. Declare a third-party task's license, and its license files, with `rule.sbom.license` in that
task:

```
task zlib_src {
  src = use rule.http.get {
    url    = "https://zlib.net/zlib-1.3.1.tar.gz"
    sha256 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
    strip  = 1
  }
  use rule.sbom.license {
    license = "Zlib"
    files   = { "LICENSE" = src.dir / "LICENSE" }
  }
}

task app.sbom {
  requires = [app]
  use rule.sbom
}
```

- `zlib_src` downloads zlib ([Downloads](downloads.md)) as the result
  `src`, and declares that it is under the license `Zlib`, an SPDX
  license expression, with the file `LICENSE` of the downloaded tree as
  its license file.
- `app.sbom` requires `app` and uses `rule.sbom`: its document covers
  `app` and everything `app` requires, directly or not, `zlib_src` among
  them if `app` is built from it.

`jolt build app.sbom` leaves `app.sbom.cdx.json` and a copy of each
license file under `licenses/`. See
[rule.sbom](../reference/builtin-rules.md#rulesbom).
