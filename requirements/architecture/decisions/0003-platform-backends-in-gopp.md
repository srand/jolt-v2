# ADR-0003: macOS and Windows backends live in go++, not in Jolt

- **Status:** accepted
- **Date:** 2026-11-26
- **Requirements:** none yet; affects CLI, EXEC, SANDBOX and DIST

## Context

The Jolt client and workers must run on Linux, macOS and Windows, on amd64 and
arm64. The scheduler and shared cache run on Linux only. go++ is currently
Linux x86-64 only (epoll, io_uring), and its own instructions forbid
non-Linux backends for now.

## Decision

The macOS and Windows backends (and arm64 support) that the client and
workers need are built in the go++ project. Porting go++ is out of scope for
Jolt. A missing backend is a blocker in go++, and Jolt doesn't add platform
shims to work around it.

## Alternatives considered

- **Platform shims inside Jolt:** not chosen; they would duplicate go++'s
  runtime and drift from it.
- **Linux-only first release:** not chosen; all three operating systems are
  required out of the box.

## Consequences

- Jolt's first release depends on go++ delivering macOS, Windows and arm64
  support.
- The scheduler and shared cache can use go++'s Linux backends as they are.
- OS-specific code that is truly Jolt's own (for example the sandbox) still
  lives in Jolt.
