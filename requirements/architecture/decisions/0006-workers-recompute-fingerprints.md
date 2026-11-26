# ADR-0006: Workers recompute fingerprints before publishing

- **Status:** accepted
- **Date:** 2026-11-26
- **Requirements:** none yet; IDENT-INV-001, CACHE-INV-001, CACHE-INV-004

## Context

Developer clients have read-only tokens for the shared cache by default,
because the machine that builds an artifact also computes its fingerprint,
and the cache can't detect a false one. But any client can send jobs to the
cluster, and workers have read+write tokens. If workers trusted the client's
fingerprint, a developer could publish poisoned artifacts through a worker.

## Decision

Before publishing an artifact, a worker recomputes the job's fingerprint from
what it actually staged in the sandbox (commands, input contents, dependency
fingerprints, toolchain identity and target), and publishes only under that
fingerprint. If it differs from the fingerprint the client sent, the job
fails with an error naming the influences that differ, and nothing is
published.

## Alternatives considered

- **Trust the client's fingerprint:** not chosen; it defeats read-only
  developer tokens.
- **Only CI may send jobs to the cluster:** not chosen; developers need
  distributed builds too (O2).

## Consequences

- Together with sandboxing, the shared cache only holds artifacts whose key a
  worker vouched for.
- Fingerprinting must be deterministic and identical on the client and on
  workers, across operating systems.
- Workers pay the cost of hashing what they stage.
