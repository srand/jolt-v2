# ADR-0013: License Jolt under the GPLv3

- **Status:** accepted
- **Date:** 2026-11-28
- **Requirements:** CACHE-002, CACHE-003, SEC-001, DIST-001, DIST-002, DIST-003; constrains every dependency (principles.md)

## Context

- principles.md licensed Jolt under the GPLv2, the same as legacy Jolt, and
  the repository had no license file.
- ADR-0010 makes all traffic between the client, scheduler, workers and
  shared cache gRPC over TLS, through go++'s x/ ports of grpc-go and
  protobuf-go. go++'s `x/grpc` is a port of grpc-go and is Apache-2.0
  (third_party/go++/x/README.md); `x/protobuf` is BSD-3-Clause.
- The Apache-2.0 is incompatible with the GPLv2 (ADR-0009 already notes
  this for BLAKE3, which Jolt takes under CC0). It is compatible with the
  GPLv3: the FSF lists it as GPLv3-compatible, and Apache-2.0 code may be
  combined into a GPLv3 work.
- Jolt doesn't run legacy Jolt's code or recipes (vision.md, out of scope),
  so Jolt's license doesn't have to match legacy Jolt's.

## Decision

Jolt is licensed under the GNU General Public License, version 3 (GPLv3),
with the license text in LICENSE at the repository root. Third-party code it
uses must be GPLv3-compatible, and keeps its own notices: the BSD notices of
ported Go sources, and the Apache-2.0 notices of go++'s x/grpc.

## Alternatives considered

- **Keep the GPLv2 and drop x/grpc:** an RPC layer of Jolt's own on go++'s
  HTTP/2 with protobuf messages (x/protobuf is BSD). It reverses ADR-0010 and
  adds a protocol to design, implement and keep interoperable, for no gain to
  users.
- **"GPLv2 or later":** combined with Apache-2.0 code the result can only be
  distributed under the GPLv3 anyway, so it adds ambiguity without a benefit.
- **Ask for x/grpc under a GPLv2-compatible license:** not possible, since
  x/grpc is a derivative of grpc-go, which is Apache-2.0.

## Consequences

- ADR-0010 can be implemented as written: the shared cache (CACHE-002,
  CACHE-003), the scheduler and workers (DIST-001 to DIST-004) and tokens
  (SEC-001) use x/grpc.
- Every new dependency is checked for GPLv3 compatibility (Apache-2.0, BSD,
  MIT, LGPL and CC0 are; GPLv2-only and proprietary code isn't).
- Contributions to Jolt are under the GPLv3.
- Wrong if a dependency Jolt needs turns out to be GPLv2-only; none is known.
- Still open, as before: go++ has no license file of its own (principles.md).
