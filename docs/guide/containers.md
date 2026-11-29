# Container images

Jobs have no network, so a build can't pull images from a registry while
a command runs. Jolt itself talks to registries, with the OCI distribution
API over HTTPS, in two builtin rules:

- `rule.docker.pull` fetches an image pinned by its digest and publishes it
  as an OCI image archive;
- `rule.docker.push` uploads the images of the tasks a task requires.

Building images from a Dockerfile isn't available yet.

## Pulling an image

```jolt
task busybox {
  use rule.docker.pull {
    image  = "docker.io/library/busybox"
    digest = "sha256:7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c"
    name   = "busybox:1.36"
  }
}
```

One `docker.pull` job fetches the manifest or index that `digest` names
and checks that its digest is `digest`. For an index it picks the image of
`platform` (by default the configuration's `<os>/<arch>`, such as
`linux/amd64`), then fetches the image's config and layers, checking each
one's digest. The image artifact holds the archive `busybox.oci.tar`, which
holds the image of that one platform.

The pull is cached like any artifact. Its fingerprint covers `image`,
`digest` and `platform`, not `name`, so a later build, or another machine
with the shared cache, sends no request to the registry.

The job fails, and publishes nothing, when the registry can't be reached
or answers with an error, when it serves content with another digest (the
error names both), when an index has no image for the platform (the error
lists the platforms it has), or when a config or layer has another digest
than its manifest says.

`image` must name its registry (`docker.io/library/busybox`, not
`busybox`) and `digest` must be `sha256:` followed by 64 lower-case
hexadecimal characters; anything else is an error where the task sets it.

## Pushing images

```jolt
task app.push {
  requires = [app.image]
  use rule.docker.push
}
```

For each image artifact of the tasks in `requires`, one `docker.push` job
uploads the blobs the registry doesn't have yet, then the manifest, under
each reference: the image's tags, or `refs` if the task sets them:

```jolt
task busybox.mirror {
  requires = [busybox]
  use rule.docker.push {
    refs = ["registry.example/mirror/busybox:1.36"]
  }
}
```

A push job is never looked up in a cache and publishes nothing: it runs in
every build that requests its task, after the image it pushes, even when
that image was found in the cache. Its line names each reference and the
image's digest:

```text
succeeded app.push@linux-amd64-gcc docker.push app.oci.tar registry.example/app:1.0@sha256:3f1c... (0.4 s)
```

A pulled image has no tags, so pushing one needs `refs`. A task that uses
`rule.docker.push` and requires no task with an image artifact is an
error, as is a ref that isn't `<registry>/<repository>:<tag>`.

With `--remote`, push jobs run on the client.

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

| Field | Holds |
| --- | --- |
| `archive` | `[<task>.oci.tar]`: the OCI image archive |
| `digest` | `[<task>.digest]`: a file holding the digest of the image manifest in the archive |
| `name` | `rule.docker.pull` only: the name Dockerfiles use, `name` or else `image` |
| `platform` | `rule.docker.pull` only: the image's platform |

`archive` and `digest` are lists of one path, so that a rule reads the
archives of every required task as `deps.image.archive`. The digest of
the image manifest is a file because, for an index, it is known only once
the job has run.
