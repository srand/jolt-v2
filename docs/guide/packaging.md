# Staging and packaging

Two builtin rules lay out and pack files without a job that runs `cp`,
`tar` or `zip`:

- `rule.tree` assembles a directory, such as a release's layout, an SDK or
  an image's build context, from workspace files, other tasks' programs
  and libraries, and what earlier rules of the same task produced;
- `rule.archive` packs a directory into a tar, tar.gz, tar.zst or zip
  archive whose bytes are the same on every machine.

Jolt performs both jobs itself, so they need no host program or
toolchain, and they are cached and fingerprinted like any other job.
Reference: [rule.tree](../reference/builtin-rules.md#ruletree) and
[rule.archive](../reference/builtin-rules.md#rulearchive).

## Laying out a release

```jolt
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

Each key of `files` is a path in the tree, and its value the source placed
there: here the program of the task `app`, which the task requires, the
workspace file `release/app.conf` and the workspace directory
`release/docs` with everything below it. One `tree` job, shown as
`app.release tree`, waits for `app`'s link and then copies the sources;
the task publishes the tree as its `tree` artifact, which tasks that
require `app.release` read as `app.release.tree.dir`.

A source may also be a path below a dependency's directory, as
`sdk.download.dir / "include"`, or the result of an earlier use line of
the task, as `src.dir` of `src = use rule.http.get`. The key `"."` places
a directory's contents at the root of the tree. Files keep their
executable flag and symbolic links their targets; a link that leads
outside the tree, or to nothing in it, fails the job.

The tree job runs again only when a source changes: a file's content or
executable flag, a file added below a directory source, or a key. A tree
of workspace files doesn't depend on the configuration, so it is built
once for every configuration.

Two sources that place files at the same path are an error naming the
path and both keys. A workspace directory's empty directories aren't
placed, since a directory's inputs are its files; an empty directory
comes from an artifact or a job's output.

## Packing a release

A tree assigned to a name is a result of the task, which later use lines
read; it publishes no artifact of its own:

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

The `archive` job waits for the tree and writes `app.release.tar.gz`,
which the task publishes as its `dist` artifact (`app.release.dist.file`
in a task that requires it). `format` picks `tar`, `tar.gz` (the default),
`tar.zst` or `zip`, and `name` the file's name without its extension,
the task's name by default:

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

Every entry is written with fixed metadata (time 0, owner 0, mode 0755 or
0644 by the executable flag), in path order, so the same tree gives the
same archive, and the same digest, on every machine. Changing a file's
timestamp doesn't pack the archive again. `dir` may also be a workspace
directory, whose files are packed without its empty directories.

## An image's build context

`rule.oci.build` reads its build context from a tree that an earlier use
line lays out, so the image's `COPY` reads a program another task links:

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

The `oci.build` job waits for the tree job, and a change to `app`'s
program builds the tree and the image again. `source` is still the
workspace's `app/Dockerfile`. See [Container images](containers.md).

## A bill of materials

`rule.sbom` writes a software bill of materials of a task and everything
it requires, in CycloneDX 1.6 (the default) or SPDX 2.3 JSON: each task
instance with a version that changes when one of its jobs does, each
download, git checkout, Go module, crate, image and system library by its
package URL and hash, and the toolchains that build them. It compiles
nothing, and its document is the same on every machine, so it is cached
like any artifact. Declare a third-party task's license, and its license
files, with `rule.sbom.license`:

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

`jolt build app.sbom` leaves `app.sbom.cdx.json` and a copy of each
license file under `licenses/`. See
[rule.sbom](../reference/builtin-rules.md#rulesbom).
