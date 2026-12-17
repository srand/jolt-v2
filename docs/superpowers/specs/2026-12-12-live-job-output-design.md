# Live job output and --mute: design

Governing requirement: ENGINE-006 (back to draft; new rules 29, 30 and 31,
rules 7, 14 and 28 adjusted, scenarios S41 to S48).

## Intent

A long job such as a cmake configure, an install or an opaque job prints
nothing until it finishes, so the build looks hung. The user wants to see,
locally and for jobs on workers, that every running job is making progress,
as legacy Jolt showed it, and a `-m`/`--mute` flag that hides the output window and a succeeded job's output, as legacy Jolt's hid it.

## Goals, non-goals, anti-goals

- Goal: a running job's latest output is visible on a terminal while it runs.
- Goal: a long job is visibly alive in a CI log or an editor's compile buffer.
- Goal: `-m`/`--mute` hides the output window and succeeded jobs' output; failed jobs' output is printed.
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
- D. One in-place line per running job with its latest output line.
  Superseded by E: it shows one line of each job, not the flow of output.
- E (chosen, the user's design). On a terminal, a scrolling output window of
  a fixed number of lines above the transfer and status lines, where every
  running job's output goes as it arrives, each line tagged with its job.
  When a job finishes, its output is printed atomically above the window, as
  today. The window is removed when the build ends. When stdout isn't a
  terminal, output stays in blocks, and a "running <job> (<time>)" line for each running job,
  after 60 s without any output (client.conf running_interval), shows the
  build is alive.

## Decided

- A scrolling output window on a terminal, hidden when the build ends; finished jobs' output atomically above it (user). Nothing prefixed or interleaved stays on the terminal or reaches a pipe (user, for Emacs).
- The non-terminal "running <job> (<time>)" lines, only after the client has printed nothing for an interval: 60 s by default, set by running_interval in client.conf (user; DSL-026).
- `--mute` hides the output window and succeeded jobs' output; failed jobs' output is printed (user).

## Proposed by Claude (open questions in ENGINE-006)

- Window height 10 lines, or half the terminal if less; it grows to that
  as lines arrive, then scrolls.
- Each window line is `<job name>: <line>`; carriage returns, escape codes
  and control characters removed; cut to the terminal's width.
- A finished job's lines stay in the window until they scroll out.
- The non-terminal line goes on stdout, not in jolt.log; its setting is named running_interval, and 0 s turns it off.
- No change to contracts/scheduler.proto, which already streams JobOutput live.

## Left to the builder

The client already receives a remote job's output as it happens
(`src/dist/client.cpp`, JobOutput) and the terminal UI already draws
transfer lines in place (`src/cli/live.cpp`): the window is a third kind of
in-place block fed from the same output path for local and remote jobs.
