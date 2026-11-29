# ADR-0018: Jolt assembles container images itself; RUN comes later, executed natively

- **Status:** accepted
- **Date:** 2026-11-29
- **Requirements:** DOCKER-001, DOCKER-002, DOCKER-003, SANDBOX-001
- **Supersedes:** ADR-0017

## Context

ADR-0017 chose buildah, run rootless inside the job's sandbox. Implementing
DOCKER-001 showed it can't work: the job's user namespace is created
unprivileged, so the kernel sets setgroups to deny for it and every
namespace nested in it. Rootless buildah fails at its own re-exec (it writes
"allow" to setgroups); run as root of a nested namespace it builds FROM and
COPY, but every RUN step fails because buildah always calls setgroups(), and
COPY --chown fails. Only a sandbox namespace with a uid range and setgroups
allowed (newuidmap/newgidmap and /etc/subuid) would let it work, which
changes SANDBOX-001, SANDBOX-002 and ADR-0008.

## Decision

Jolt assembles images itself, as it fetches and pushes them (DOCKER-002,
DOCKER-003): it executes a Dockerfile's FROM, COPY, ADD and configuration
instructions by writing OCI layers and configuration directly, with no
container runtime, daemon or command, reproducibly (sorted entries, zero
timestamps). RUN is not supported in this first step and is an error.

As a second step, Jolt will execute RUN natively in its own sandbox: the
base image's layers as the job's root through an overlay, the command run as
a sandboxed job, and the overlay's upper directory turned into the step's
layer. That needs a user namespace with a uid range and setgroups allowed,
and is decided in its own ADR revising ADR-0008, with its own requirement.

## Alternatives considered

- **buildah in the sandbox (ADR-0017):** doesn't work in Jolt's sandbox, as above.
- **A sandbox with a uid range now, so buildah works:** possible, but adds an
  external tool on every machine and widens the sandbox before RUN is
  needed; native RUN gives the same with no tool once the sandbox is widened.
- **The Docker daemon outside the sandbox:** not hermetic, and its socket is
  root-equivalent.
- **BuildKit, rootless:** needs the same uid range through rootlesskit.

## Consequences

- Images are built from base images and files other tasks build (programs,
  libraries, configuration); a Dockerfile with RUN doesn't build until native
  RUN arrives.
- No container tool is needed on machines or workers; image builds are jobs
  like any other, cached and distributable.
- This is wrong if most users' Dockerfiles need RUN before the second step
  lands; then native RUN has to come first.
