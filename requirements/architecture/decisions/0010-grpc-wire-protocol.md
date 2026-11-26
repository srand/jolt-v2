# ADR-0010: gRPC on go++ as the wire protocol between Jolt components

- **Status:** accepted
- **Date:** 2026-11-26
- **Requirements:** DIST-001, CACHE-002, ENGINE-004, ENGINE-006,
  IDENT-002; SEC-INV-001, CACHE-INV-004

## Context

The client, scheduler, workers and shared cache exchange:

- **a stream of jobs and their results:** jobs are sent while the build is
  still being discovered (DIST-001, O2), and results come back while it
  runs;
- **job output while jobs run** (ENGINE-006);
- **lookups, holds and their renewals** (CACHE-002);
- **include records** (IDENT-002);
- **uploads and downloads of artifacts and workspace objects**, up to
  10 GB each (principles.md, scale candidates).

Every connection uses TLS and token authentication (SEC-INV-001).
principles.md left the protocol open: "go++ has no gRPC or protobuf; decide
by ADR (HTTP/2 with JSON or binary encoding on go++, or a gRPC library)."

Facts:

- **The owner has chosen gRPC.**
- **go++'s `net/http` speaks HTTP/2,** negotiated with ALPN over TLS, and
  supports response trailers, which gRPC needs for its status.
- **go++ ports non-standard Go libraries under `x/`**, as separate libraries
  (`gopp/x/jose`, `gopp/x/oauth2`, `gopp/x/oidc`). In Go, gRPC
  (`google.golang.org/grpc`) and protobuf (`google.golang.org/protobuf`) are
  such libraries.
- **The gRPC C++ library has its own event loop and threads,** and pulls in
  Abseil and protobuf's C++ runtime. Inside go++, its blocking calls would
  block go++'s OS threads instead of parking fibers.
- **A go++ port of fstree exists as a draft** (go++ `stash@{0}`,
  `examples/fstree/`). It covers the Merkle tree, the size and mtime index,
  ignore rules, and BLAKE3 from the official C library (ADR-0009), but has
  only fstree's HTTP remote.

## Decision

All traffic between the client, scheduler, workers and shared cache is gRPC:
HTTP/2 over TLS with protobuf messages. It is implemented as go++ ports of
grpc-go and protobuf-go, under go++'s `x/` (`gopp/x/grpc`,
`gopp/x/protobuf`), on go++'s `net/http` and `crypto/tls`. Jolt doesn't use
the gRPC C++ library.

Detail:

- **Services and streams.** Each service has its own `.proto` file in
  `requirements/contracts/`, which is the contract for that interface
  (verification kind `contract`), with a comment listing the requirements
  it serves. Long-lived exchanges are bidirectional streams: a build's jobs
  and results, a worker's assignments, and job output. Lookups and holds are
  unary calls, batched. Artifacts and workspace objects are transferred in
  chunks.
- **Authentication.** Tokens travel as `authorization: Bearer` metadata, only
  over TLS. Every call is authenticated before it is handled
  (SEC-INV-001).
- **Message types.** They are generated from the `.proto` files at build time
  by a protoc plugin that emits go++ types, as `protoc-gen-go` does for Go.
  protoc itself is a build tool fetched by legacy Jolt's `build.jolt`
  (ADR-0002), not a run-time dependency.
- **The workspace object store** (DIST-001) uses fstree's model and the go++
  fstree draft as its starting point, with its remote replaced by a gRPC
  service of the shared cache.

## Alternatives considered

- **The gRPC C++ library with protobuf's C++ runtime:** not chosen. It
  brings a second concurrency runtime next to go++'s, and blocking calls
  would stall go++'s threads. It's also large (Abseil, protobuf, its own
  TLS integration) and would need GCC 16 builds of all of it for MinGW and
  macOS.
- **HTTP/2 with JSON on go++'s `net/http`:** no new libraries and readable
  traffic. Not chosen: the owner chose gRPC, and it would mean inventing
  conventions for streaming, status, cancellation and deadlines that gRPC
  already defines. Messages would also be larger.
- **A custom binary protocol over go++'s `encoding/binary`:** smallest, but
  every tool and test would have to learn it. Not chosen.
- **Bazel REAPI:** ruled out in the vision.
- **gRPC and protobuf inside Jolt instead of go++ `x/`:** possible, but go++
  is where Go libraries are ported, and other go++ users would benefit. As
  with ADR-0003, the work is done in the go++ project.

## Consequences

- **Jolt's network features depend on two new go++ ports,** `gopp/x/grpc`
  and `gopp/x/protobuf`, and on their running on the macOS and Windows
  backends that go++ still has to provide (ADR-0003).
- **Only the subset Jolt uses needs porting:** unary and streaming calls,
  metadata, deadlines, cancellation, status codes, keepalives and TLS.
  Load-balancing policies, xDS, name resolvers beyond DNS, and reflection
  aren't needed.
- **protoc becomes a build tool** of Jolt, and the protoc plugin for go++ is
  new work. Generated code is not checked in.
- **Wire compatibility:** none with legacy Jolt's scheduler, workers or
  cache, as the vision requires, even though legacy Jolt also uses gRPC.
  Jolt's `.proto` packages use their own names.
- **Contracts:** CACHE-002 and DIST-001 gain `contract` verification once
  their `.proto` files exist. principles.md's open question on the wire
  protocol is closed by this ADR.
- **How we'd know it's wrong:** go++'s HTTP/2 can't sustain the scheduler's
  dispatch rate (the scale targets are still open) or 10 GB transfers. The
  fallback would be the gRPC C++ library behind a thread boundary, in a new
  ADR.
