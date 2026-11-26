# ADR-0005: Cache hits are jobs, and staging is a job state

- **Status:** accepted
- **Date:** 2026-11-26
- **Requirements:** none yet; CACHE-INV-001

## Context

Under ADR-0004, artifact lookup is itself a job. A job also needs its inputs
and dependency artifacts on the worker that will run it before any command
starts.

## Decision

- A cache hit is not a job state. A lookup job that hits creates a job that
  fetches the artifact to the client, or no job if the artifact isn't needed
  locally, instead of a job that executes the task.
- Fetching a job's inputs onto its worker is the `staging` job state, between
  `ready` and `running`, not separate fetch jobs. If staging fails for
  infrastructure reasons, the job returns to `ready`.

The full lifecycle is in `../../domain/README.md`.

## Alternatives considered

- **A `cached` job state:** not chosen; it would make lookups part of every
  job instead of parallel, distributable jobs of their own (O1).
- **Separate fetch jobs onto workers:** not chosen; they would need
  worker-affinity scheduling to land inputs on the machine that runs the job.

## Consequences

- One generic job lifecycle for all kinds of jobs.
- Queue time, staging time and run time can be measured separately.
- Staging failures can be retried without failing the build.
