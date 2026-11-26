# Users and stakeholders

## Developer

- **Who:** Engineer who builds the codebase locally with `jolt build`.
- **Goal:** Fast incremental builds, reusing results that colleagues and CI
  have already built.
- **Constraints:** Works on Linux, macOS or Windows (amd64 and arm64), with
  gcc, clang or msvc toolchains, out of the box.

## Recipe author

- **Who:** Engineer who writes and maintains `jolt.build` files for their own
  projects. Often the same person as the Developer, but with different needs.
- **Goal:** Describe builds in a clear DSL, get good error messages, and be
  able to inspect why a job's hash changed.
- **Constraints:** <!-- OPEN -->

## CI pipeline

- **Who:** Non-interactive build run by a CI system.
- **Goal:** Reproducible builds that populate the shared cache.
- **Constraints:** Needs stable exit codes and machine-readable results; no
  interactive prompts. Runs on Linux, macOS or Windows (amd64 and arm64).

## Cluster operator

- **Who:** Person who deploys and runs the scheduler, workers and cache, for
  example on Docker or Kubernetes.
- **Goal:** A build cluster that is secure, has enough capacity and can be
  observed.
- **Constraints:** Runs the scheduler and cache server on Linux (amd64 and
  arm64), as containers. Runs workers on Linux, macOS and Windows (amd64 and
  arm64), because each job needs a worker on the OS of its toolchain (for
  example msvc on Windows).

## Builtin maintainer

- **Who:** Maintainer of the rule libraries shipped with Jolt (for example
  `builtin:c++/clang`, `builtin:c++/protobuf`), the successor to legacy Jolt's
  packages.
- **Goal:** Reusable, well-tested rules that recipe authors can inherit.
- **Constraints:** <!-- OPEN -->

## Not users

- End users of the software that Jolt builds.
- People who only browse build results. A dashboard is a separate project
  (see jolt-dashboard).
