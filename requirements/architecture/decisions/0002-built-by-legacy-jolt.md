# ADR-0002: Build Jolt with legacy Jolt until it can build itself

- **Status:** accepted
- **Date:** 2026-11-26
- **Requirements:** none yet

## Context

Jolt needs GCC 16 and go++'s dependencies (Boost.Context, liburing, OpenSSL,
zlib and others). go++ is already built with legacy Jolt through `build.jolt`,
which fetches and builds that toolchain and those dependencies, so the host
compiler doesn't matter.

## Decision

Jolt is built from source with legacy Jolt, through `build.jolt` at the
repository root. Building Jolt with Jolt itself (self-hosting) is a later
release, once it can build go++.

## Alternatives considered

- **CMake or Meson:** not chosen; they would redo the toolchain and
  dependency provisioning that legacy Jolt already handles for go++.
- **Self-hosting from the start:** not possible before Jolt can build go++.

## Consequences

- Building Jolt requires legacy Jolt to be installed.
- No other build system is added to the repository.
  Note (2026-12-25): ADR-0026 adds CMake builds of go++ and Jolt beside
  this build, for those who have neither Jolt. They are part of no gate,
  and this decision stands: legacy Jolt builds Jolt for the gates.
- A later ADR replaces this one when Jolt becomes self-hosting.
