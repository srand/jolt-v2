# Resources

A build runs many jobs at once, and a machine has only so many CPUs and so
much memory. A job's **resources** are the CPUs, memory and time it
declares that it needs. Jolt uses them for two things: to decide when a
job may start, so that the machine isn't overloaded, and to stop jobs
that hang.

You need this page when a job of a rule you write (see
[Rules and jobs](writing-rules.md)) uses more than one CPU or a lot of
memory, or may run for more than an hour, and when a task needs other
resources for the jobs of a rule it uses, such as more memory for a big
link.

Resources are never part of a job's fingerprint, the hash that decides
whether a cached result can be reused: changing them rebuilds nothing.

## Declaring resources in a rule

A job declares its resources with a `resources` block inside its `job`
block:

```jolt
rule lto_link {
  param objects: list<path>
  job {
    inputs  = objects
    outputs = ["app"]
    resources {
      cpus    = 8
      memory  = 12 GiB
      timeout = 30 min
    }
    run = ["g++", "-flto=${cpus}", "-o", "${out}/app"] + objects
  }
}
```

This link runs when 8 CPUs and 12 GiB of memory are free for it, and is
stopped if it runs for more than 30 minutes. `${cpus}` in its command
tells the linker how many CPUs it actually got, so that it starts that
many threads and no more.

| Field | Type | Default | Meaning |
| --- | --- | --- | --- |
| `cpus` | `int`, at least 1 | `1` | CPUs the job takes from the machine's CPU limit while it runs. |
| `memory` | `size`, more than `0 B` | none reserved | Memory the job reserves. |
| `timeout` | `duration`, more than `0 s` | `1 h` | The job's time limit. |

- `${cpus}` in a command is the number of CPUs the job was given, filled in
  on the machine that runs it. A job that asks for more CPUs than the
  machine's limit gets the whole limit, and `${cpus}` says so: on a
  machine with a limit of 4, the link above gets 4 and runs
  `-flto=4`.
- A resources block may read params and literals, but not the
  configuration: `cpus = config.cores` is an error.
- Any other field, a value out of range, a decimal size unit (`12 GB`
  instead of `12 GiB`) or `m` for minutes (instead of `min`) is an error
  naming the field and its location.

## Setting resources from a task

The right numbers often depend on the task, not on the rule: one
executable links in a second, another needs 16 GiB. A task can override
the resources of the jobs its rules declare, for all of its jobs or by
**job kind**. A job's kind says what sort of job it is: `cxx.compile` and
`cxx.link` for the compiles and links of the C/C++ rules, `cmake` for a
CMake build, or `job` for a plain `job { ... }` block of a rule (see
[Primitives](primitives.md) for the list).

```jolt
task app {
  use rule.cxx.executable
  cxx.sources = glob("src/*.cpp")
  resources { memory = 1 GiB }
  resources cxx.link {
    memory = 16 GiB
    cpus   = 4
  }
}
```

The `resources` block without a kind applies to every job of `app`; the
`resources cxx.link` block applies to its link only. The link of `app`
gets 4 CPUs and 16 GiB; each compile gets 1 CPU and 1 GiB.

For each field, a job takes the value from the first of these that sets
it:

1. the task's `resources <kind>` block for the job's kind;
2. the task's `resources` block without a kind;
3. the job's own `resources` block in the rule;
4. the default.

In the example, the compiles take `memory` from the block without a kind
(2) and `cpus` from the default (4), since nothing else sets it.

The kind is a primitive job kind, such as `cxx.compile`, `cxx.link` or
`cmake`, or `job` for a plain job block. An unknown kind (`cxx.lnk`) is an
error; a kind that none of the task's jobs has is allowed and does
nothing.

A builtin rule may declare resources too. With `cmake.opaque = true`, the
builtin `rule.cmake` runs the whole CMake build as one job of the kind
`cmake` and asks for 4 CPUs for it; a task gives it more with
`resources cmake { cpus = 8 }`.

## How the machine uses them

This section describes what happens on the machine that runs the jobs:
your own, or a [worker](../cluster-by-hand/workers.md) of a build cluster.

- **CPU limit.** A machine has a CPU limit, by default its number of
  logical CPUs, shared by every Jolt build and worker on it. A job that
  runs a command starts only when its `cpus` are free. Jobs that only
  parse, evaluate, look up or fetch don't count.

    The limit is counted in one place for every Jolt process of the
    machine, of every user, whatever its `TMPDIR`: `/tmp/jolt-cpu-slots`
    on Linux and macOS, `%ProgramData%\jolt\cpu-slots` on Windows. Two
    builds that run at the same time therefore share the CPUs instead of
    each taking all of them. The machine's logical CPUs count, not those
    of a process's CPU affinity (`taskset`).

    You set another limit with `cpus` in your
    [machine file](sandbox.md#capabilities) or, for a worker, in
    `worker.conf`. The first process records its limit in that place and
    every process uses the recorded one; a process configured with another
    limit prints a warning naming both. A process that starts while no job
    holds a CPU records its own limit, so a changed setting takes effect
    once the machine is idle.

    To limit one build rather than the machine, see `-j` in the
    [command-line reference](../reference/cli.md).
- **Staging.** Before a job's command starts, its staging directory is
  made in the local cache (the cache on the machine that runs the job):
  its sandbox's output, temp and home directories and the dependency
  artifacts it reads. A job takes its CPUs before that, so a build stages
  only the jobs that are about to run: with a CPU limit of 1, one at a
  time. Waiting for CPUs doesn't count as staging time in the "staged in"
  that `-v` prints (a job that waits for a
  [device](sandbox.md#capabilities) waits for it first).
- **Memory.** No new job starts while the machine's available memory is
  below a threshold (by default 10% of its RAM). A job that declares
  `memory` starts only when it fits beside the memory declared by the jobs
  already running; a job that declares more than the machine can ever give
  fails, naming what it asked for and what the machine has.
- **Fairness.** A job that has waited more than 60 s for CPUs or memory
  holds back other jobs until it has started, so big jobs aren't starved
  by a stream of small ones.
- **Time limit.** When a job runs longer than its `timeout`, its processes
  are asked to terminate and killed 10 s later. The job fails with
  "timed out after 1 h" (or its own limit), is never retried, and
  publishes no artifact.

> TODO(docs): the CPU limit and the memory threshold are "configurable"
> (ENGINE-005, principles.md), but no requirement says where they are
> configured.

Next: [Primitives](primitives.md).
