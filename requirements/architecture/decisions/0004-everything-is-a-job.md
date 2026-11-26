# ADR-0004: Everything is a job, and jobs can create jobs

- **Status:** accepted
- **Date:** 2026-11-26
- **Requirements:** none yet; ENGINE-INV-001

## Context

In legacy Jolt, finding recipes, parsing them, building the graph and looking
up artifacts all run serially on the client before the cluster receives any
work, and the graph stops at task boundaries. Outcomes O1, O2 and O3 in
`../../product/vision.md` need that work to be parallel and distributable,
and need compiles in different tasks to overlap.

## Decision

Every step of a build is a job: discovering recipes, parsing each recipe,
instantiating tasks, looking up artifacts, executing commands and publishing.
A job may produce an artifact, create new jobs, or both. A build is a stream
of jobs that grows as jobs run, not a graph computed up front.

## Alternatives considered

- **A static graph computed on the client before execution:** not chosen;
  this is legacy Jolt's design and the cause of the problems above.

## Consequences

- The cluster can start work before the full graph is known (O2).
- Compiles in dependent tasks can overlap, because they are just jobs (O3).
- Cycles can appear at runtime, so they must be detected when jobs are added
  (ENGINE-INV-001).
- Only some jobs produce artifacts; a job whose result is only new jobs has
  none.
