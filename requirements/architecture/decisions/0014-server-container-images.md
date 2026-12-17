# ADR-0014: Assemble the server container images with legacy Jolt from the static jolt binary

- **Status:** superseded by ADR-0024
- **Date:** 2026-11-28
- **Requirements:** DIST-004, CACHE-003

## Context

The scheduler (DIST-004) and the shared cache (CACHE-003) run on Linux as
containers, for amd64 and arm64 (principles.md). Both requirements ship an
OCI image, but neither says how it is produced. ADR-0002 makes legacy Jolt,
through `build.jolt`, the only build system of the repository, and forbids
adding another. The jolt binary is a single executable that already contains
both servers (`jolt scheduler`, `jolt cache serve`); `build.jolt` links
libstdc++ and libgcc statically. Legacy Jolt has docker and podman plugins.

## Decision

A legacy Jolt task in `build.jolt` assembles each server's OCI image, per
architecture, from the statically linked jolt binary and a minimal base
image; the image's entrypoint is the server's command (`jolt scheduler`,
`jolt cache serve`). No Dockerfile-driven build outside `build.jolt` and no
other image builder is added to the repository.

## Alternatives considered

- **A Dockerfile built with `docker build` by hand or in CI:** not chosen; it
  would be a second way to build Jolt beside `build.jolt` (ADR-0002), and
  would rebuild the binary in another environment than the gates check.
- **A dynamically linked binary on a distribution base image:** not chosen;
  the image would carry a distribution's packages and their updates, and the
  binary would depend on the base image's library versions.
- **Building the images with the new Jolt:** not yet possible; Jolt isn't
  self-hosting (ADR-0002). A later ADR can move the task once it is.

## Consequences

- The jolt binary must link statically as far as its dependencies allow
  (OpenSSL, zlib, liburing and glibc's limits on static linking need to be
  checked); whatever stays dynamic must be provided by the base image.
- Building an image needs docker or podman on the machine that runs
  legacy Jolt.
- Images for arm64 need an arm64 jolt binary, which waits for go++'s arm64
  support (ADR-0003).
- The same task produces the shared cache's image (CACHE-003), so both
  servers are packaged the same way.
