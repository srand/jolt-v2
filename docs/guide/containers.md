# Container images

This page shows how to pull, build and push container images as part of
the build, and how to run a build's jobs inside an image. Use it when
your project ships an image, or when you want the tools of a build or a
test to come from an image instead of from each machine.

Jolt builds images itself, without Docker, a daemon or any container
runtime. That has three consequences worth knowing before the details:

- an image is built wherever Jolt runs, in CI containers and on workers
  included, with no Docker to install or start;
- an image is an output of a task like any other: it is cached, shared
  through the [shared cache](../shared-cache.md), and built again only
  when something it is made of changes;
- the same inputs give an image with the same digest on every machine.

There are three builtin rules:

- `rule.oci.pull` fetches an image pinned by its digest and publishes it
  as an OCI image archive;
- `rule.oci.build` assembles an image from a Dockerfile, on base images
  that other tasks pull or build, and files of the workspace;
- `rule.oci.push` uploads the images of the tasks a task requires.

Jolt itself talks to registries, with the OCI distribution API over
HTTPS. The jobs of a build normally have no network; the only ones that
can get it here are a Dockerfile's `RUN` steps, when the task grants it
([RUN steps](#run-steps)).

The page builds on [tasks and `requires`](../language/tasks.md), on
[use blocks](../language/data-flow.md), the `{ ... }` after a `use` line
that set a rule's params for that rule only, and on
[named artifacts](../language/artifacts.md), the outputs a task publishes
for the tasks that require it. Each of the three rules works with one
artifact, named `image`; [The image artifact](#the-image-artifact) lists
its fields.

Example: `examples/oci` in the Jolt repository pulls, builds and pushes an image, and runs a program inside it.

## Pulling an image

A base image such as busybox comes from a registry. A task pulls it once,
and the other tasks of the workspace use what it pulled:

```jolt
task busybox {
  use rule.oci.pull {
    image  = "docker.io/library/busybox"
    digest = "sha256:7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c"
    name   = "busybox:1.36"
  }
}
```

- `image` is the repository, with its registry.
- `digest` pins the content. A tag such as `1.36` can be moved to another
  image; a digest names one image for good, so every build gets the same
  base. It is the digest of an image manifest or of an image index, the
  list of one image per platform that many public images are published
  as.
- `name` is the name by which Dockerfiles of other tasks refer to the
  image in `FROM`. Without it, the name is `image`.

`jolt build busybox` runs one job of the kind `oci.pull`:

1. It fetches the manifest or index that `digest` names and checks that
   its digest is `digest`.
2. For an index it picks the image of `platform`. By default that is the
   `<os>/<arch>` of the task's [configuration](configurations.md), the
   named target a task is built for, such as `linux/amd64`.
3. It fetches the image's config and layers, checking each one's digest.

The image artifact holds the archive `busybox.oci.tar`, which holds the
image of that one platform.

The pull is cached like any artifact. Its
[fingerprint](../caching.md), the hash of everything that influences the
job's result, covers `image`, `digest` and `platform`, not `name`. A
later build, or another machine with the shared cache, therefore sends
no request to the registry.

The job fails, and publishes nothing, when:

- the registry can't be reached or answers with an error;
- it serves content with another digest (the error names both);
- an index has no image for the platform (the error lists the platforms
  it has);
- a config or layer has another digest than its manifest says.

`image` must name its registry (`docker.io/library/busybox`, not
`busybox`) and `digest` must be `sha256:` followed by 64 lower-case
hexadecimal characters; anything else is an error where the task sets it.

## Building an image from a Dockerfile

`rule.oci.build` builds an image from a Dockerfile. By default it reads
the file `Dockerfile` beside the recipe, and the recipe's directory is
the build context, the directory that `COPY` and `ADD` read from:

```jolt
task app.image {
  requires = [busybox, app]
  use rule.oci.build {
    tags = ["registry.example/app:1.0"]
  }
}
```

with `Dockerfile` next to the recipe:

```dockerfile
FROM busybox:1.36
COPY hello.sh /hello.sh
CMD ["/hello.sh"]
```

- `requires = [busybox, app]` names the tasks whose outputs the build
  uses. `busybox` is the task of the previous section.
- `FROM busybox:1.36` names the image that `busybox` pulled, by the
  `name` it gave it. This is the main difference from Docker: `FROM`
  never pulls. A base image is always the output of a task, so it is
  pinned and cached.
- `COPY hello.sh /hello.sh` copies the workspace file `hello.sh` beside
  the recipe into the image.
- `tags` are the image's tags, by default the task's name. A tag names
  where the image is pushed, if a task pushes it
  ([Pushing images](#pushing-images)).

Jolt reads the Dockerfile and writes the image's layers and configuration
directly. Each `COPY` and `ADD` adds one layer whose entries are sorted by
path, owned by 0:0 unless `--chown` says otherwise, with every time 0, and
the image's config has time 0 too. That is why the same inputs give an
image of the same digest on any machine. The image artifact holds the
archive `app.image.oci.tar`, tagged with `tags`.

Jolt reads Dockerfiles with a parser of its own, which accepts the stable
Dockerfile syntax as Docker's Dockerfile reference documents it. The
instructions, and where they differ from Docker:

| Instruction | What it does |
| --- | --- |
| `FROM` | `scratch`, an earlier stage (`AS <name>`), an image a task in `requires` provides (the `name` of a `rule.oci.pull` image or a tag of a `rule.oci.build` image), or the `name` of an image a `rule.oci.pull` on an earlier use line of the same task pulls. Nothing is pulled. |
| `COPY`, `ADD` | Files and directories of the context (`oci.context`, by default the recipe's directory), or of an earlier stage with `COPY --from=<stage>`; `--chown` with numbers, or with user and group names of the stage's `/etc/passwd` and `/etc/group`; `--chmod=<octal>`; `--link`, `--parents` and `--exclude=<pattern>` with Docker's meaning. `ADD` also unpacks a local tar archive (plain or gzip). A destination that the stage already has as a directory, or as a link to one, receives the sources with or without a trailing `/`, as in Docker. |
| `ADD <url>` | An `http` or `https` URL needs `--checksum=sha256:<64 lower-case hexadecimal characters>`, and a git repository a full 40-character commit id after `#`: Jolt fetches the file or the commit itself, as `rule.http.get` and `rule.git` do ([Downloads](downloads.md)), and checks it. Without the pin it is an error naming the Dockerfile and its line. |
| `RUN` | Runs a command in the image being built; see [RUN steps](#run-steps). |
| `ENV`, `ARG`, `LABEL`, `WORKDIR`, `USER`, `ENTRYPOINT`, `CMD`, `EXPOSE`, `VOLUME`, `STOPSIGNAL`, `HEALTHCHECK`, `SHELL`, `MAINTAINER`, `ONBUILD` | Set the image's configuration. `ARG`s take `oci.buildargs`. |

An instruction, flag or option outside the stable syntax is an error
naming the Dockerfile, its line and what isn't supported.

A `.dockerignore` file applies as in Docker: `<Dockerfile>.dockerignore`
next to the Dockerfile if it exists, else `.dockerignore` at the
context's root. The files it excludes aren't inputs of any job, so
editing one builds nothing again.

Where you can, prefer files that other tasks build over compiling in the
image: copy a program another task links, rather than building it in a
`RUN` step. The program's task is then cached and distributed compile by
compile, and other tasks can use it too.

A `FROM` that names an image no task in `requires` provides, and that the
task doesn't pull on an earlier use line, is an error naming the
Dockerfile's line, before anything runs.

### Pulling and building in one task

A task can pull its base image itself, instead of requiring a task that
does. Put the pull on a use line before the build's:

```jolt
task app.image {
  base = use rule.oci.pull {
    image  = "docker.io/library/busybox"
    digest = "sha256:7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c"
    name   = "busybox:1.36"
  }
  use rule.oci.build {
    tags = ["registry.example/app:1.0"]
  }
}
```

The `FROM busybox:1.36` of the Dockerfile names the pulled image: the
build's job waits for the pull's and reads its archive, and pulls
nothing. The task's image artifact is the built image, without the pulled
image's `name`.

`base = use ...` assigns the pull to a name, which makes it a
[result](../language/data-flow.md): the later use lines of the task read
what the rule provides as fields of that name. `rule.oci.pull` provides
the image's `archive`, `name`, `digest` and `platform`, so they are
`base.name` and so on.

The assignment is optional, and the rest of this section says what
happens without it. You need it only for tasks with several pulls.

- Without a result, what the pull provides goes into task scope, the
  task's values outside use blocks, as `oci.archive`, `oci.name`,
  `oci.digest` and `oci.platform`. A later `rule.oci.build` receives them
  there: it then builds for the pulled image's platform.
- A pull's own `name`, `digest` and `platform` come only from its use
  block, never from task scope. So two unassigned pulls in one task each
  pull the image their own block names, for their own platform.
- A task has one image artifact, which the second pull's image replaces.
  The first pull's job runs only if a job that runs reads its image, as a
  `rule.oci.build` between the two does.

A task that pulls an image and builds one publishes the built image,
whichever use line comes first. Two pulls of one task under one name, or
two dependencies that publish images under the same name, are errors
naming both: a `FROM` naming it would be ambiguous.

### A context from another job

The Dockerfile and the context don't follow the same rules:

- `oci.source`, the Dockerfile, takes a workspace path only.
- `oci.context` may also be a directory of a direct dependency's
  artifact, or one that a job of the same task produces, such as the
  `dir` of `t = use rule.tree`. The `oci.build` jobs then wait for that
  job and read the context from its output, and their fingerprint covers
  that job's fingerprint and the context's path within its output.

This is how a program that another task links gets into an image: a
layout that differs from the workspace's is assembled with `rule.tree`.
See [Staging and packaging](packaging.md#an-images-build-context).

### Stages

A Dockerfile with several `FROM` lines has several stages. Jolt builds
them as separate jobs:

- Each stage that the target stage (`oci.target`, by default the last)
  needs gets an `oci.build` job of its own, named by the stage's name or
  position, such as `app.image oci.build docs`.
- A stage's job waits only for the stages it names in `FROM` and
  `COPY --from`. Independent stages are therefore built in parallel, and
  a stage whose inputs didn't change is found in the cache while the
  others are built again.
- A stage the target doesn't need gets no job.

### RUN steps

A `RUN` instruction runs a command in the image being built, such as a
package manager that installs what the image needs. Each `RUN` step is a
job of its own, of the kind `oci.run`, named after its stage and its line
in the Dockerfile. The stage's `oci.build` job waits for the stage's
`oci.run` jobs and assembles the image from the layers of the base
image, of the `COPY` and `ADD` instructions and of the `RUN` steps, in
the Dockerfile's order.

**What a step sees.** The command runs in Jolt's
[sandbox](../rules/sandbox.md), with the stage's file system as it is
before the step as its root, writable. What the command adds, changes and
removes becomes the step's layer. The command is run with the `SHELL` in
effect (by default `/bin/sh -c`), or as the exec form's arguments, in the
`WORKDIR` in effect and as the `USER` in effect, or else as root. Its
environment is the image's `ENV`, the `ARG` values, `HOME` and
`SOURCE_DATE_EPOCH=0`; nothing of the machine's environment reaches it.

**Network.** A step has no network unless the task grants the
[network capability](../rules/writing-rules.md#capabilities) to the rule:

```jolt
task tools.image {
  requires = [debian]
  use rule.oci.build { use caps.network }
}
```

Then every `RUN` step of the task has network, except a step written
`RUN --network=none`. `RUN --network=host` is an error. What the network
serves to a step is not part of its fingerprint: a step that downloads
"the latest" of something is cached with what it got. The step's layer is
written with sorted entries and every time 0, so a command that writes
the same files gives the same layer digest; whether it does write the
same files every time is up to the command.

**Mounts.** `RUN --mount` supports Docker's types `bind`, `tmpfs`,
`secret` and `cache`, and none of them becomes part of the step's layer.
A `secret` mount reads a [secret](../rules/sandbox.md) that the task
grants to the rule; a `cache` mount is a directory kept between builds
in the local cache directory. `--mount=type=ssh` is an error.

**Caching.** A step's fingerprint covers the platform, the base image's
digest, the instructions of the stage before the step with the files
they read, the step's own text and flags, the `ARG` and `ENV` values in
effect, the inputs of its bind mounts and the capabilities it gets.
Changing an instruction, or a file it reads, runs that step's job and the
stage's later `RUN` steps again; the earlier ones are found in the cache.

**Failures.** A command that exits with a non-zero status fails its job,
naming the job, the Dockerfile and its line, and the status; its output
is shown as for any job.

**What the machine needs.** A `RUN` step runs as the image's users, which
Jolt maps onto a range of user ids of your own. A machine therefore runs
`oci.run` jobs only when `newuidmap` and `newgidmap` are on its `PATH`
and `/etc/subuid` and `/etc/subgid` give the user at least 65536 ids
each. Jolt's [install script](../getting-started.md#install-jolt) installs
the two programs. Otherwise the job fails, naming what is missing. In a
[distributed build](../remote-builds.md), the scheduler places these jobs
only on workers that can run them. A Dockerfile without `RUN` needs none
of this.

A step for another platform than the machine's runs on a worker of that
platform, or on a machine whose kernel has an emulator for it, such as
qemu-user, registered with binfmt_misc with the `F` flag. Without either,
the job fails, naming the platform.

### Other settings

- `oci.source`: the Dockerfile's path, or its text if it has a newline.
- `oci.platform`: the image's platform, by default the configuration's
  `<os>/<arch>`.
- `oci.platforms`: a list of platforms, such as
  `["linux/amd64", "linux/arm64"]`. The task then builds the image once
  per platform, with separate jobs that run in parallel, and publishes
  one archive that holds an image index with one image per platform.
  Each `FROM` needs a base image for each platform: a `rule.oci.pull`
  with the same `platforms`, for example. Setting both `oci.platform` and
  `oci.platforms`, and `oci.extract = true` with `oci.platforms`, are
  errors.
- `oci.labels` and `oci.annotations`: added to the image's configuration
  and manifest.
- `oci.squash = true`: the layers that the target stage adds on top of
  its base image are merged into one; the base image's layers stay as
  they are.
- `oci.compression`: `gz`, `bz2`, `xz`, `zst` or `lz4` compresses the
  whole archive with gzip, bzip2, xz, zstd or lz4 (LZ4 frames); the
  archive is then `<task>.oci.tar.<compression>`, for example
  `app.oci.tar.zst`, which the `zstd` tool decompresses.
- `oci.extract = true`: the artifact holds the image's root file system,
  `rootfs/`, instead of an archive. Use it when another task needs the
  image's files rather than the image. Its empty directories stay, empty,
  and its symbolic links stay links.

The Dockerfile sees Docker's automatic platform arguments: `TARGETPLATFORM`,
`TARGETOS`, `TARGETARCH` and `TARGETVARIANT` of the platform being built,
and `BUILDPLATFORM`, `BUILDOS`, `BUILDARCH` and `BUILDVARIANT` of the
task's configuration, never of the machine that runs the job.

Symbolic links in the build context are copied as links, with their
targets, and never followed.

The job's fingerprint covers the Dockerfile, the path, content and mode
of each file its `COPY` and `ADD` read, the params and the base images.
Editing one of them builds the image again; nothing else does.

#### Links in an extracted root file system

With `oci.extract = true`, the root file system is written into
`rootfs/` of the artifact, not at `/`. Links are treated so that they
still work there and can't lead out of it:

- A link with an absolute target is rewritten as the relative target
  that names the same path counted from `rootfs/`:
  `bin/sh -> /bin/busybox` becomes `bin/sh -> busybox`, and
  `lib -> /usr/lib` becomes `lib -> usr/lib`.
- Every link must then name a file or directory of `rootfs/`, or the job
  fails, naming the link.
- Hard links become copies.

The layers are applied within `rootfs/`, as a container runtime applies
them:

- A layer entry, a whiteout or a hard link's target below a symbolic
  link that an earlier entry or layer made goes through the link when the
  link names a directory inside `rootfs/`: `lib/x.so` after
  `lib -> usr/lib` lands in `usr/lib/x.so`, and `lib` stays a link.
- An absolute target counts from `rootfs/`, never from the machine's
  root.
- A link on the way that leads outside `rootfs/` (`../../outside`, or a
  chain of links or `..` that climbs out) or names nothing (including a
  cycle of links) fails the job, naming the job, the layer's digest, the
  entry and the link; nothing is written or removed outside `rootfs/`.
- A directory entry replaces a link at its path.

The same applies to the stages that `COPY --from` reads, whose links keep
their targets as the layers give them.

## Pushing images

Building an image leaves it in the cache and in `.jolt/out`. To get it
into a registry, a task pushes it:

```jolt
task app.push {
  requires = [app.image]
  use rule.oci.push
}
```

`jolt build app.push` builds `app.image` if it has to, and then, for each
image artifact of the tasks in `requires`, runs one job of the kind
`oci.push`. The job uploads the blobs the registry doesn't have yet, then
the manifest, under each reference. The references are the image's tags,
here `registry.example/app:1.0`, or `refs` if the task sets them:

```jolt
task busybox.mirror {
  requires = [busybox]
  use rule.oci.push {
    refs = ["registry.example/mirror/busybox:1.36"]
  }
}
```

A pulled image has no tags, so pushing one, as here, needs `refs`.

A push is the one kind of job here that isn't cached. Its purpose is its
effect on the registry, not an output, so a push job is never looked up
in a cache and publishes nothing: it runs in every build that requests
its task, after the image it pushes, even when that image was found in
the cache. So request a push task only when you mean to push. The job's
line names each reference and the image's digest:

```text
succeeded app.push@linux-amd64-gcc oci.push app.oci.tar registry.example/app:1.0@sha256:3f1c... (0.4 s)
```

### Building and pushing in one task

A task pushes an image it builds itself by giving `archive` the result
of its build:

```jolt
task app.release {
  requires = [busybox]
  img = use rule.oci.build { tags = ["registry.example/app:2.0"] }
  use rule.oci.push { archive = [img.archive] }
}
```

`img.archive` is the archive the build's job writes, and the push job
waits for it. Without a result it works too: after an unassigned
`rule.oci.build` or `rule.oci.pull` of the same task, `archive` defaults
to the task's own image, not to the images of the tasks it requires:

```jolt
task app.release {
  requires = [busybox]
  use rule.oci.build { tags = ["registry.example/app:2.0"] }
  use rule.oci.push
}
```

A task that uses `rule.oci.push` with no image to push, because it
requires no task with an image artifact, doesn't set `archive` and pulls
or builds no image of its own before the push, is an error, as is a ref
that isn't `<registry>/<repository>:<tag>`.

With `--remote`, which runs a build's jobs on a cluster
([Remote builds](../remote-builds.md)), push jobs run on the client, your
machine, with its credentials.

## Credentials

Requests are anonymous until a registry asks for authentication. Then
Jolt uses the registry's entry in the Docker config file of the machine
that runs the job: `$DOCKER_CONFIG/config.json`, or else
`~/.docker/config.json`. An entry's `auth` (base64 of `user:password`) or
`identitytoken` is used; credential helpers (`credsStore`, `credHelpers`)
aren't run. `docker login` writes such an entry when no credential helper
is configured.

Credentials never appear in fingerprints, logs, artifacts or Jolt's
output. A registry that refuses them fails the job with an error naming
the reference.

## The image artifact

A task that pulls or builds an image publishes it as its artifact
`image`. Its fields are what other tasks and rules read:

| Field | Holds |
| --- | --- |
| `archive` | `[<task>.oci.tar]`: the OCI image archive |
| `digest` | `[<task>.digest]`: a file holding the digest of the image manifest in the archive |
| `name` | `rule.oci.pull` only: the name Dockerfiles use, `name` or else `image` |
| `tags` | `rule.oci.build` only: the image's tags |
| `rootfs` | `rule.oci.build` with `oci.extract = true`, instead of `archive`: `[rootfs/]` |
| `platform` | the image's platform |
| `platforms` | with `platforms`, instead of `platform`: the platforms of the index |

After a build, a requested task's image is in
`.jolt/out/<config>/<task>/image/`: for `app.image` in the configuration
`linux-amd64-gcc`, `.jolt/out/linux-amd64-gcc/app.image/image/` holds
`app.image.oci.tar` and `app.image.digest`.

`archive` and `digest` are lists of one path, so that a rule reads the
archives of every required task as `deps.image.archive`. The digest of
the image manifest is a file because, for an index, it is known only once
the job has run.

## Running jobs inside an image

So far an image was something a build produces. An image can also be
where a build runs. A [configuration](configurations.md) can run its
jobs with an image's root file system as `/`, so that the tools a test or
a build needs come from the image on every machine and worker, with
nothing installed on them. This is the equivalent of running a CI job in
a container, except that the image is pinned by the workspace and each
job is still cached on its own.

Name the task that publishes the image with `root` in the configuration:

```jolt
# jolt.workspace
config py-env {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  root      = task py.env
}
```

```jolt
# images/jolt.build
task py.env {
  use rule.oci.pull {
    image  = "docker.io/library/python"
    digest = "sha256:..."
  }
}
```

```jolt
# tests/jolt.build
task test {
  use config.py-env
  requires = [app@linux-amd64-gcc]
  use rule.py.test
}
```

- The configuration `py-env` in `jolt.workspace` is like any other, plus
  `root = task py.env`: its jobs run inside the image that the task
  `py.env` publishes.
- `py.env` pulls the official Python image, pinned by its digest.
- `test` pins its configuration with `use config.py-env`, so it is built
  in `py-env` whatever configuration the build was requested in. Its
  rule, here a rule `py.test` that the workspace defines, runs its
  commands inside the image.
- `requires = [app@linux-amd64-gcc]` requires `app` in another
  configuration, so `app` is built outside the image
  ([below](#what-runs-outside-the-image)).

### The root task

The root task is built in the builtin configuration `host`, or in the
configuration that `@<config>` names after it, `root = task
py.env@linux-amd64-gcc`; never inside the image itself.

Its image must be for the configuration's execution platform, the OS and
architecture its jobs run on. A root task that publishes an image index
gives the index's image for that platform. The image must be published
as an OCI image archive: an image built with `oci.extract = true`,
published as `rootfs/`, can't be a root; drop `extract` to make it one.

### What a job sees

Every job of a task instance in the configuration that runs a command
then runs inside the image:

- **The image is `/`, read-only.** Jolt unpacks its layers itself, once
  per image digest, into the [local cache](../caching.md), checking each
  layer's digest.
- **The job's own files are mounted on top.** The job's inputs, the
  dependency artifacts it reads, `${out}` (its output directory) and its
  temp and home directories are mounted at their usual paths; the temp
  directory is `/tmp`. Nothing else of the machine is visible. The job
  sees the image's own `/etc/passwd` and `/etc/group`, as the image has
  them.
- **The environment starts from the image's.** It starts from the image's
  `ENV`, its `PATH` included, then gets `HOME`, `TMPDIR` and `USER` as
  every job does, and the variables the recipe declares and its
  dependencies export. `LANG` and `TZ` come from the image's `ENV`; only
  when it sets none are they `C.UTF-8` and `UTC`.

The unpacked image is managed like the rest of the local cache:

- It counts toward the cache's size limit and is evicted, least recently
  used first, like an artifact, but never while a job runs in it, in
  this build or another.
- `jolt clean` without a request removes it, except one that a running
  job uses, which it keeps and names.
- `jolt clean <request>` removes no image, which serves every job of its
  digest.
- A job that needs it again unpacks it again.

### Tools come from the image

Outside an image, Jolt finds compilers and other programs on the
machine. In an image configuration it finds them inside the image
instead: host programs (`${host.python3}`, and the `python3` of a
`python { ... }` job), system libraries and the configuration's
toolchains are found on the image's `PATH` and its compiler's library
directories.

- C/C++: the kind's drivers on the image's `PATH`, or a toolchain
  definition's drivers (`cxx = "/usr/bin/g++-13"`), which are paths inside
  the image. Its `version` is checked against the image's compiler.
- go: `go` on the image's `PATH`, asked inside the image for its `GOROOT`
  and version (`go env GOROOT GOVERSION`).
- rust: `rustc` and `cargo` on the image's `PATH` (for rustup's proxies,
  those of the sysroot), `rustc` asked inside the image for its version,
  host and sysroot. The sysroot must have the target's standard library,
  `lib/rustlib/<target>/lib`.
- A system library with `pkgconfig = "<module>"`: Jolt's own pkg-config
  reads the image's `.pc` files, searching the image's `PKG_CONFIG_PATH`
  (from its `ENV`), the `pkgconfig/` directories of the image's compiler's
  library directories and `<prefix>/share/pkgconfig` for their prefixes,
  then pkg-config's default directories `/usr/local/lib/<target>/pkgconfig`,
  `/usr/local/lib/pkgconfig`, `/usr/local/share/pkgconfig`,
  `/usr/lib/<target>/pkgconfig`, `/usr/lib64/pkgconfig`,
  `/usr/lib/pkgconfig` and `/usr/share/pkgconfig`, where `<target>` is
  the compiler's, as `x86_64-linux-gnu`. The paths its flags give are
  paths inside the image. The machine's pkg-config is never run.

Their identities in fingerprints differ from those of tools on a
machine. Normally Jolt hashes a tool's files. Here the image's digest
already pins them, so their identities are the image's digest and their
paths inside it, with a toolchain's version (and go's `GOROOT`, rust's
sysroot and host); Jolt doesn't hash their contents, nor a go toolchain's
`GOROOT` or a rust toolchain's sysroot. Every such job's fingerprint
includes the image's digest: another image runs the jobs again, and the
same image gives the same fingerprints on every machine.

### What runs outside the image

A task of another configuration that the test requires, such as `app`
above, is built outside the image, in its own configuration, and the job
reads its program like any dependency's artifact. A program that runs
inside the image must work there: link it statically, or build it in the
image's configuration.

Jobs that Jolt runs itself, without a command in a sandbox, run as Jolt
on the machine, as in any configuration, not in the image. These are
downloads with `rule.http.get` and `rule.git`, patches, the fetches of Go
modules and Rust crates, `oci.pull`, `oci.build` and `oci.push`, the
import jobs of CMake and Meson, and the jobs that merge test reports.

### On a cluster

With `--remote`, a job that runs in an image needs no toolchain of the
workers: the scheduler places it by its execution platform only, and the
worker fetches the image from the shared cache and unpacks it as the
client would. The
client sends the paths of the C/C++ drivers it found inside the image with
the job, so the worker runs the same drivers whatever a toolchain
definition names; go and rust are found on the image's `PATH` there as on
the client. A worker given a job in an image that uses a C/C++ toolchain
but whose description names none, as a client of another Jolt version
sends it, fails the job, naming it and the image's digest: clients and
workers of different Jolt versions aren't supported together.

### Errors

A root task that publishes no image, an image for another platform than
the configuration's, and root tasks that need each other's images are
errors:

```
test@py-env: the configuration "py-env" has root = task app, but the task "app" publishes no image: a root task publishes an image artifact, as rule.oci.pull and rule.oci.build do
test@py-env: the configuration "py-env" runs its jobs on linux/amd64, but the image of its root task "py.env" is for linux/arm64
jolt.workspace:5:3: the root tasks of the configurations form a cycle: "a", whose root task is built in "b", whose root task is built in "a"; a root task is built outside the configurations whose jobs run in its image
```
