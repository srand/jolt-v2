# ADR-0017: Build container images with buildah inside the job's sandbox

- **Status:** superseded by ADR-0018
- **Date:** 2026-11-29
- **Requirements:** DOCKER-001, DOCKER-002, DOCKER-003, SANDBOX-001, DSL-015

## Context

Legacy Jolt's DockerImage class runs `docker build` against the Docker
daemon. The daemon reads the build context and pulls base images outside any
sandbox, with network access, and access to its socket is root-equivalent.
Jolt's jobs run sandboxed (SANDBOX-001): they read only declared inputs and
dependency artifacts and have no network beyond a private loopback, so that
a job's fingerprint covers everything that shapes its output. The user chose
to build images inside the sandbox with a daemonless builder, with base
images pinned by digest and fetched by Jolt (DOCKER-002), and to keep push as
a job that Jolt performs (DOCKER-003).

## Decision

rule.docker.build runs `buildah build` as a builtin host program (DSL-015) in
the job's sandbox: rootless, without a daemon, with chroot isolation, the vfs
storage driver in the job's temp directory, no network, and base images
loaded from the OCI archives of the task's dependencies instead of pulled.
Image timestamps are set to 0 so that equal inputs give the same digest.
Jolt itself, not a job's command, talks to registries (DOCKER-002,
DOCKER-003), as it does for rule.http.get (DOWNLOAD-001).

## Alternatives considered

- **The Docker daemon, exempted from the sandbox:** works where Docker is
  installed, but the daemon reads and networks outside the sandbox, so a
  cached artifact may not match what its inputs would build today.
- **BuildKit, daemonless (buildctl-daemonless.sh):** closest to docker build
  and fastest, but starts a rootless buildkitd per build and needs
  rootlesskit and more host setup on every machine and worker.
- **Kaniko:** designed to run as root inside a container, not rootless in a
  user namespace.

## Consequences

- Machines and workers that build images need buildah installed; it is
  resolved like any host program, through the build's Nix environment where
  there is one (DIST-005).
- Jolt's sandbox maps one uid. Images whose layers own files by several uids
  need buildah's --ignore-chown-errors or a uid range in the sandbox's user
  namespace; if neither gives correct images, this decision is wrong.
- RUN steps have no network: a Dockerfile that installs packages from the
  internet doesn't build. Packages come from base images or the context.
- This is wrong if buildah can't run rootless in Jolt's sandbox on the
  supported distributions, or if images built this way differ from what
  `docker build` produces for the same Dockerfile in ways users rely on.
