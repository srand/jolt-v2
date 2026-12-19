# Jolt's image

Jolt's releases include a container image, which runs any of Jolt's
commands. It is built from this repository with Jolt itself: the recipes
are in `deploy/jolt.build`.

## The container image

```sh
docker run --rm ghcr.io/srand/jolt:1.2.0 --help
```

`ghcr.io/srand/jolt:<version>` is an image index for linux/amd64 (arm64
follows when Jolt builds for it). Its only program is the static jolt
binary, `/usr/bin/jolt`, which is also its entrypoint, so the arguments of
`docker run` are those of `jolt`. It holds nothing else but:

| Path | What |
| --- | --- |
| `/etc/ssl/certs/ca-certificates.crt` | the CA certificates jolt trusts for HTTPS downloads and registries: the Mozilla bundle of nixpkgs' `cacert`, at the version shell.nix pins |
| `/etc/jolt` | the directory of the configuration files, owned by 65532 |
| `/var/lib/jolt` | the directory of the servers' state, owned by 65532 |

It runs as user and group 65532, with no shell, no package manager and no
other user. It exposes 9090 (the shared cache) and 9091 (the scheduler),
and declares no volume and no health check: mount the configuration file
and the state's directory, and check a server with `jolt scheduler check`
or `jolt cache check`.

```sh
docker run -d -v /srv/jolt/etc:/etc/jolt:ro -v /srv/jolt/state:/var/lib/jolt \
    -p 9091:9091 ghcr.io/srand/jolt:1.2.0 scheduler --config /etc/jolt/scheduler.conf
```

Its labels name its version, its source repository, the commit it was built
from (`org.opencontainers.image.revision`) and its license. Building the
same commit twice gives the same digest.

### Building it

```sh
jolt build jolt.image:revision=$(git rev-parse HEAD)
jolt build jolt.image:version=1.2.0,revision=$(git rev-parse HEAD)
```

`jolt.image` builds the image with rule.oci.build, without a container
runtime: its context holds jolt.cli's binary, the CA bundle of
`jolt.ca_bundle` and the directories of `deploy/image/base.tar` and
`deploy/image/state.tar` (`deploy/image/Dockerfile`). Its OCI layout
archive is in `.jolt/out/linux-amd64-gcc/jolt.image+.../`. `revision` is
the commit, which the request names because a recipe can't read it;
`version` is Jolt's version (`JoltVersion` of `src/cli/scheduler.hpp`).

`jolt.ca_bundle` copies the file that `JOLT_CA_BUNDLE` names, which
shell.nix sets to nixpkgs' `cacert` bundle: build the image inside
nix-shell, or from a terminal with Nix on PATH (jolt.workspace names
shell.nix). A newer bundle comes with a newer nixpkgs pin.

### Releasing it

```sh
jolt build jolt.image.release:version=1.2.0,revision=$(git rev-parse HEAD)
```

pushes the image to `ghcr.io/srand/jolt:1.2.0` and under no other tag (no
`latest`), with the credentials of the Docker config file
(`~/.docker/config.json` or `$DOCKER_CONFIG`; `docker login ghcr.io`
writes them).
