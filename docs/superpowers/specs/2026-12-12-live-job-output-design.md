# Live job output and --mute: design

Governing requirement: ENGINE-006 (back to draft; new rules 29, 30 and 31,
rules 7, 14 and 28 adjusted, scenarios S41 to S48).

## Intent

A long job such as a cmake configure, an install or an opaque job prints
nothing until it finishes, so the build looks hung. The user wants to see,
locally and for jobs on workers, that every running job is making progress,
as legacy Jolt showed it, and a `--mute` flag, as legacy Jolt had, that
hides a job's output unless it fails.

## Goals, non-goals, anti-goals

- Goal: a running job's latest output is visible on a terminal while it runs.
- Goal: a long job is visibly alive in a CI log or an editor's compile buffer.
- Goal: `-m`/`--mute` prints a job's output only when it fails.
- Anti-goal: one job's output interleaved with another's. Editors such as
  Emacs parse compiler errors from the build's output, and prefixed or
  interleaved lines break that (the user's reason for rejecting A).
- Non-goal: changing the job log files, jolt.log or stored output.

## Approaches

- A. Stream every line, prefixed with the job's name (legacy Jolt). Fully
  live, but parallel jobs interleave and editors can't parse errors. Rejected.
- B. One job streams at a time, the others print in blocks when they finish.
  Delays output arbitrarily. Rejected.
- C. Stream only jobs running longer than a few seconds, prefixed. Two
  behaviours, and the same interleaving as A. Rejected.
- D (chosen). On a terminal, a live tail: one in-place line per running job
  with its latest output line, above the transfer and status lines; the full
  output is printed as one block when the job finishes, as today. When stdout
  isn't a terminal, output stays in blocks, and a "running <job> (<time>)"
  line every 30 s shows a long job is alive.

## Decided

- D on a terminal (user). No prefixed streaming anywhere (user, for Emacs).
- `--mute` as in legacy Jolt: only failed jobs' output is printed (user).

## Proposed by Claude (open questions in ENGINE-006)

- Output line format `<job name>: <last line>`, at most 4 lines, then
  "and <n> more running jobs"; carriage returns, escape codes and control
  characters removed; cut to the terminal's width.
- 30 s interval for the non-terminal line, on stdout, not in jolt.log.
- With `--mute`, workers keep streaming output (the tail needs it); no
  change to contracts/scheduler.proto, which already streams JobOutput live.

## Left to the builder

The client already receives a remote job's output as it happens
(`src/dist/client.cpp`, JobOutput) and the terminal UI already draws
transfer lines in place (`src/cli/live.cpp`): the tail is a third kind of
in-place line fed from the same output path for local and remote jobs.
