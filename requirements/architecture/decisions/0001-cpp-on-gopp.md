# ADR-0001: Write Jolt in C++26 on go++, compiled with GCC 16

- **Status:** accepted
- **Date:** 2026-11-26
- **Requirements:** none yet; affects every capability

## Context

Jolt replaces legacy Jolt, whose Python implementation is too slow on the
client (see the Problem section in `../../product/vision.md`). go++
(`~/git/go++`) is a C++26 framework that provides Go's standard library and a
Go-style runtime: fibers scheduled M:N with work stealing, channels, `select`,
and `net/http` with HTTP/2 and TLS. It needs GCC 16 for static reflection
(P2996), which its json, binary, template and slog packages use. Clang and
MSVC don't implement P2996 yet.

## Decision

Jolt is written in C++26 on top of go++, and is compiled with GCC 16 for
every target OS and architecture.

The gcc, clang and msvc toolchains that Jolt *drives* in builds are a
separate matter; see the CXX capability.

## Alternatives considered

- **Go, as in the go-jolt prototype:** not chosen. The prototype is only a
  prototype, and the project is built on go++.
- **Compiling Jolt with clang and msvc as well:** not possible while go++
  depends on P2996, which only GCC 16 implements.

## Consequences

- Jolt inherits go++'s concurrency model: blocking code on cheap fibers.
- Windows builds of Jolt need GCC 16 targeting Windows (for example MinGW).
- New third-party libraries need their own ADR (see "go++ first" in
  `../principles.md`).
- Jolt's platform support is limited by go++'s (see ADR-0003).
