# Command line

This page describes every `jolt` command with its arguments, options,
output and exit codes. [Getting started](../getting-started.md) walks
through the first builds; come here when you need the exact behaviour of a
command or an option.

```text
jolt [-v...] <command> [options] [arguments]
```

The commands fall into three groups:

| Group | Commands |
| --- | --- |
| Building, from a workspace | [`jolt build`](#jolt-build), [`jolt monitor`](#jolt-monitor), [`jolt generate`](#jolt-generate), [`jolt clean`](#jolt-clean) |
| Looking at a workspace | [`jolt list`](#jolt-list), [`jolt inspect`](#jolt-inspect), [`jolt fmt`](#jolt-fmt), [`jolt completion`](#jolt-completion), [`jolt lsp`](#jolt-lsp) |
| Running and joining a build cluster | [`jolt cache serve`](#jolt-cache-serve), [`jolt cache check`](#jolt-cache-check), [`jolt scheduler`](#jolt-scheduler), [`jolt scheduler check`](#jolt-scheduler-check), [`jolt worker`](#jolt-worker), [`jolt token`](#jolt-token), [`jolt cluster`](#jolt-cluster), [`jolt login`](#jolt-login) |

You need the third group only to share a cache between machines or to
distribute builds; a build on your own machine needs no server.

Every command accepts `-v` / `--verbose`, before or after the command's
name, any number of times: once for the verbose level, twice or more
(`-vv`) for the debug level. `jolt --help` and `jolt <command> --help`
print help.

`jolt` with no arguments (or only global flags such as `-v`) builds the
task `default`. If the workspace has no `default` task, or you're outside a
workspace, it prints the help and exits with 0. To give an option of
[`jolt build`](#jolt-build), name the command: `jolt build --remote` builds
`default` too.

A few terms recur on this page:

- A **task** is a named unit of work that a recipe (`jolt.build`) defines.
  A task with all of its parameters bound to values, in one configuration,
  is a **task instance**.
- A **configuration** is a named set of attributes in `jolt.workspace`
  that says what to build for and with which toolchain, such as
  `linux-amd64-gcc`.
- A **job** is one unit that Jolt schedules and runs, such as one compile
  or one link. A task instance's rules declare its jobs. A job's name in
  the build's output is its task instance, its kind (such as
  `cxx.compile`) and its first output.
- An **artifact** is the cached output of a job, stored under the job's
  **fingerprint**: the hash of everything that influences the job's
  result. A job whose fingerprint the cache already holds doesn't run; it
  is a cache hit ([Caching and fingerprints](../caching.md)).
- The **local cache** is on your machine. The **shared cache** is a server
  that all builds share over the network
  ([The shared cache](../shared-cache.md)).
- A build cluster has a **scheduler**, which assigns jobs to **workers**,
  the processes that run them on other machines
  ([Remote builds](../remote-builds.md)).

## Build requests

A build request names what a command works on: a task, optionally with
values for its parameters, the configuration to build it in, and one job
of it. `jolt build`, `jolt monitor`, `jolt generate compdb`,
`jolt inspect` and `jolt clean` take build requests:

```text
<task>[:<param>=<value>[,<param>=<value>...]][@<config>][:<output>]
```

| Part | Meaning | Example |
| --- | --- | --- |
| `<task>` | The task's full name. | `jolt.lib` |
| `:<param>=<value>,...` | Binds task parameters, separated by commas after one `:`. A value ends at `,`, `@` or `:` unless it is quoted with `'` or `"` inside the request; one `:` per parameter is an error. | `lib:debug=true,backend=epoll`, `"unittests:filter='A*:B*'"` |
| `@<config>` | The configuration; defaults to `default_config`. | `lib@linux-arm64-gcc` |
| `:<output>` | (`jolt build` only) Only the job that has this output: one the task declares, or one its creating jobs create. A part after `:` without `=` is an output. An output with `*` or `?` is a pattern that names every job with an output that matches. | `jolt.lib@linux-amd64-gcc:src/cli/main.cpp.o`, `"jolt.lib:src/dsl/**/*.o"` |

In the last row, a creating job is a job that declares further jobs when
it runs, such as the scan that finds what a C++ module source imports and
then creates its compile.

Example: `examples/requests` in the Jolt repository shows each part of a request, and `jolt inspect`.

Jolt prints a task instance in the same form, with only the parameters
bound to a value other than the default the task declares, so that it can
be pasted back as a request: `lib:debug=true@linux-amd64-gcc`, and
`lib@linux-amd64-gcc` when every parameter of `lib` has its default. A
value that holds `,`, `:`, `@`, a space or a quote is printed quoted, as
`lib:tag='a:b'@linux-amd64-gcc`.

### Changing a parameter's default: -d

A parameter binding in a request reaches only the requested task. To
build a dependency differently, wherever it is required from, change its
parameter's default for one command with `-d` (`--default`).
`jolt build`, `jolt generate compdb`, `jolt inspect` and `jolt clean` take
`-d <task>:<param>=<value>[,<param>=<value>...]`, any number of times.

- It changes the default of the task's parameter for the whole command.
  Every instance of the task, in every configuration, whose request or
  `requires` entry doesn't bind the parameter gets the value, as if the
  task declared it as its default.
- A parameter without a default no longer has to be bound.
- A binding in a request or a `requires` entry always wins over `-d`.

```sh
jolt build -d lib:debug=true app test   # every lib that app and test reach, unless it binds debug
jolt build -d "lib:pattern='A*:B*'" lib  # quoted as in a request
```

An instance whose parameter gets its value from `-d` is the same task
instance, with the same fingerprints, as one whose request binds the value:
`jolt build -d lib:debug=true lib` hits what `jolt build lib:debug=true`
stored. Where Jolt leaves out parameters that are at their default, the
default it compares with is the one the task declares, not the one `-d`
gives. So a value from `-d` shows in printed task instances and in
`.jolt/out`. `jolt inspect` shows the value as coming from the option; with
`--json` the parameter has the origin
`{"kind": "option", "name": "-d lib:debug=true", "others": false}`.

`-d` is checked once every recipe has been parsed, before any task instance
is instantiated. Each of these is an error naming the option, with exit
code `2`:

- a task that doesn't exist, or a parameter the task doesn't declare;
- a value of the wrong type or outside the allowed values;
- the same parameter given two different values;
- an argument with `@<config>` or `:<output>`, or without a parameter.

 `jolt list` doesn't take `-d`. With `-v`, the check
shows as the job `check -d` followed by the options' arguments, separated
by commas: `check -d lib:debug=true,net:opt=2`.

## jolt build

```text
jolt build [options] [<request>...]
```

Builds the requested task instances, or the task `default` if none is
given, and what they require. For each job, Jolt computes the fingerprint
and looks it up in the cache; only the jobs that miss run. The requested
tasks' named artifacts are then placed in `.jolt/out/<config>/<task>/`
([Files Jolt writes](#files-jolt-writes)).

The table lists the options. The sections after it describe
[what the build prints](#what-it-prints), how it
[stops](#stopping-a-build), and the [build modes](#build-modes) that say
where its jobs run.

| Option | Meaning |
| --- | --- |
| `-k`, `--keep-going` | After a job fails, keep building every job that doesn't depend on a failed one. By default, the build stops scheduling: running jobs finish, the rest is cancelled. |
| `-f`, `--force` | Run the jobs of the requested task instances again, whatever the cache holds. Dependencies aren't forced; forced artifacts are never published to the shared cache. |
| `--evaluate` | Evaluate every task again, rather than use what the local cache keeps of its evaluation ([Kept evaluations](../caching.md#kept-evaluations)). `jolt generate` takes it too. |
| `-s <text>`, `--salt <text>` | Mix the text into every job's fingerprint. Builds with the same salt share artifacts; others don't. An empty salt is an error. |
| `-m`, `--mute` | Show no output after the line of a job that succeeded, locally or on a worker. The output of a failed job is printed as usual, and `jolt.log`, the job logs, the stored output and the running lines are unchanged. |
| `--audit` | Check every job that runs for sandbox violations: a job that reaches for a file, program or address it didn't declare fails with an error naming it, even if its command exits with 0 ([Audits](../rules/sandbox.md#audits)). Without it a build doesn't check, unless the workspace block sets [`audit = true`](workspace.md#the-workspace-block): what a job didn't declare is hidden from it all the same, but nothing is reported. Jobs whose artifacts are in the cache don't run and aren't checked; add `--force` or a salt to run them. Auditing makes jobs slower, compiles noticeably. |
| `--no-audit` | Don't check jobs for sandbox violations, whatever the workspace's `audit` says. Together with `--audit` it is a usage error (exit code `2`). |
| `--probe-toolchains` | Discover every toolchain the build uses again, by running its drivers, rather than use what the local cache keeps of an earlier discovery, and keep the new result. Jolt discovers a toolchain again by itself when its drivers, the `as`, `ld` and `ar` they run, the directories it searched for those, or the environment variables the drivers read (PATH included) change; this option is for a change those don't show. It also evaluates the Nix shell `jolt.workspace` names again with `nix-instantiate`, which on Linux Jolt otherwise skips while nothing the evaluation read has changed (see [Building in a Nix shell](../remote-builds.md#building-in-a-nix-shell)). It doesn't change any fingerprint. |
| `-j <n>`, `--jobs <n>` | Use at most `n` CPUs for this build's jobs that run commands on this machine, counted as for the machine's CPU limit: a job takes its `cpus`. A job that declares more than `n` gets `n`, and `${cpus}` gives `n`. The machine's CPU limit, shared by every build and worker on it, still applies. Without `-j`, only the CPU limit applies. `n` is at least `1`; `0`, a negative number or a non-number is an error (exit code `2`). With `--remote`, jobs sent to the cluster don't count. Hashing files for the [workspace index](../caching.md#the-workspace-index) counts too, one CPU per hashing thread, but never waits: it always hashes on at least one thread. `-j` doesn't change any fingerprint. `-j` overrides a jobserver: with it, neither `--jobserver` nor `MAKEFLAGS`'s jobserver is used or passed into jobs. |
| `--jobserver <path>` | Take job slots from an external jobserver, as GNU make and ninja do: `<path>` is a FIFO, or a character device that behaves like one (such as `/dev/steve`), holding one byte per free slot. Jolt has one implicit slot of its own, which one running job uses; every other job that runs a command takes one slot per CPU it needs (its `cpus`) and gives them back when it ends. A job that can't get all its slots runs once no other job of the build runs, on those it holds, and `${cpus}` gives their number. The machine's CPU limit still applies. Jobs get `MAKEFLAGS=--jobserver-auth=fifo:<path>` and can read and write `<path>`, so `make` inside them takes slots from the same pool; neither changes a fingerprint. Without `--jobserver`, Jolt uses the jobserver of `MAKEFLAGS`'s `--jobserver-auth=fifo:<path>`, so a build started by `make` shares its slots; the older `--jobserver-auth=<r>,<w>` form, or a jobserver that can't be opened, is ignored with a warning. A path that doesn't exist or isn't a FIFO or character device is an error (exit code `2`). Every slot is given back before Jolt exits, also on Ctrl-C. On Windows the jobserver is a named semaphore, as GNU make's is there: `--jobserver <name>` names it, and without it Jolt uses the one `MAKEFLAGS` names with `--jobserver-auth=<name>`; a slot is a count of the semaphore. A name that no semaphore has is an error (exit code `2`), or, from `MAKEFLAGS`, ignored with a warning. Jobs on Windows don't get the jobserver: no `MAKEFLAGS` for it, and `make` inside a job runs on the job's own CPUs (`${cpus}`). |
| `-d <task>:<param>=<value>`, `--default ...` | Change the default of a task's parameter for this build; see [Changing a parameter's default](#changing-a-parameters-default-d). |
| `-v`, `-vv` | More output, see below. |
| `-l`, `--local` | The build mode local, the default: run the jobs on this machine, with the shared cache if one is configured. See [Build modes](#build-modes). |
| `-ll`, `--local-only` | The build mode local-only: run the jobs on this machine with the local cache only, never connecting to the shared cache. |
| `-r`, `--remote` | The build mode remote: run the jobs that execute on the build cluster of the scheduler that `jolt.workspace` or `client.conf` names, see below. |
| `-rr`, `--remote-only` | The build mode remote-only: as `--remote`, but keep this machine from running the build's cluster jobs: every job waits for a worker. |
| `--priority <n>` | The priority of a `--remote` build, from `-10` to `10`, `0` by default. A developer token allows at most `0`, a ci token `10`. |
| `--email-when=<when>` | When this build sends its [email report](workspace.md#email-reports): `always`, `failure` or `never`, replacing the `when` of `client.conf` and `jolt.workspace`. It never turns reports on and sets no recipient. Without an `email` block in `client.conf`, with another value, or with `--no-email` it is an error (exit code `2`). |
| `--no-email` | Send no [email report](workspace.md#email-reports) of this build. |

### What it prints

`jolt build` has three levels of output: the default, verbose (`-v`) and
debug (`-vv`). Each level adds to the one before.

#### Default level

**Job lines.** One line per job that ran a command, when it finishes, such
as `succeeded lib@linux-amd64-gcc cxx.compile a.cpp.o (1.2 s)`, followed
by the job's output if it printed any (always, for a failed job). Cache
hits print nothing.

- What the job's commands wrote to stdout goes to jolt's stdout, and what
  they wrote to stderr to jolt's stderr, in the order jolt read it. The
  two are read separately, so output written to both within a short time
  may change order.
- When stderr is a terminal and `NO_COLOR` isn't set to a value, that
  stderr output is red, and when stdout is a terminal and `NO_COLOR` isn't
  set, a job's stdout output is grey. Jolt's own lines aren't coloured,
  and the logs and the stored output have no colour codes.
- Output of one job is never interleaved with another's, on either
  stream. A job's output is printed in one piece with its line when it
  finishes (`--mute` hides that of a succeeded job). The output window
  that showed running jobs' output as they wrote it is disabled for now.

**Running lines.** When stdout isn't a terminal, as in CI, a job that
executes commands and has written nothing for a while is reported with
`running <job> (<time>)` on stdout, such as
`running lib cxx.link liblib.a (1 min 2 s)`, and again after each further
interval of silence. The interval is `running_interval` in
[`client.conf`](workspace.md#clientconf-your-own-cluster), 60 s by
default. These lines are not in `jolt.log`.

**The status line.** On a terminal, a status line at the bottom counts
succeeded, cached, running, waiting and failed jobs, and names the job
that has been running longest.

**Transfer lines.** Above the status line, while jobs download or upload,
there is a transfer line for each, such as
`↓ boost.src http.get boost_1_86_0.tar.gz ━━━╸─────────── 22% 31.0/141 MB 12.0 MB/s`.

- The transfers shown are the downloads of `rule.http.get`, the fetches of
  `rule.git`, the Go modules and crates Jolt fetches, and the blobs
  `rule.oci.pull` downloads and `rule.oci.push` uploads. Transfers of the
  shared cache and of `--remote` builds have no line.
- `↑` marks an upload. The rate is over the last 2 s. Without a known
  total, only the bytes and the rate are shown; a `rule.git` fetch, a Go
  modules or crates fetch has no total.
- At most 4 transfer lines are shown, then `and <n> more transfers`
  (`and 1 more transfer` for one).
- A transfer line goes when its transfer ends, before the job's own line.

Nothing of this is written when stdout isn't a terminal: no status line,
no transfer lines and no escape codes on stdout (none on stderr either
when it isn't a terminal). The status and transfer lines are redrawn in
place 5 times a second, each change in one write in synchronized output,
cut to the terminal's width (read again before each redraw, so a resized
terminal is followed), with the cursor hidden meanwhile and shown again
when the build ends or is interrupted.

**The client's own work.** Besides running jobs, the client prepares the
build itself. That work is reported as jobs of their own kinds, with a
line in the same format when it ends, such as
`succeeded nix.prepare shell.nix (1.6 s)`:

| Line | The work |
| --- | --- |
| `nix.prepare <shell file>` | Preparing the Nix environment. |
| `index <workspace root>` | Indexing the workspace, that is, hashing its files (`.` when you build from its root). |
| `toolchain.discover <configuration>` | Discovering a C/C++ toolchain by running its drivers; `toolchain.discover <configuration> go` and `toolchain.discover <configuration> rust` for those toolchains. Each has ` in <image digest>` for a toolchain in an image. |
| `image.unpack <image digest> of <task>` | Unpacking the image that a configuration's jobs run in. |
| `stage <job>` | Staging a job: placing and checking its dependency artifacts before it runs. |
| `download <job>`, `upload <job>` | An artifact downloaded from or uploaded to the shared cache. |

At this level such a line is printed only when the work did more than
check what Jolt kept: when `nix-instantiate` or `nix-shell` ran, a
toolchain's drivers ran, a file was hashed, an image was unpacked, an
artifact was downloaded or uploaded, or a job was staging for a second or
more. Work that fails prints `failed <kind> <name> (<time>)` at every
level, followed by its error. `nix.prepare`, `index`, `toolchain.discover`
and `image.unpack` count as jobs in the status line and in a failed
build's counts; a job being staged counts as waiting.

#### Verbose (`-v`)

- Each job that ran a command also says how long it was staging, on the
  machine that ran it, such as
  `succeeded lib@linux-amd64-gcc cxx.compile a.cpp.o (1.0 s, staged in 3.2 s)`.
- Every line of the client's own work is printed. `nix.prepare` and
  `toolchain.discover` end their name with `: kept` when they used what
  was kept, such as `succeeded nix.prepare shell.nix: kept (0.0 s)`.
- There is also a line for each job that discovers, parses, instantiates,
  looks up (ending in `: hit` or `: miss`) or fetches.
- When the build starts, it prints its [build mode](#build-modes) and
  where it was selected, such as `mode remote-only from -rr`,
  `mode remote from /home/me/.config/jolt/client.conf line 1` or
  `mode local by default`.
- It prints the scheduler, shared cache and `ca` it uses, each with the
  file that set it, `jolt.workspace` or your
  [`client.conf`](workspace.md#clientconf-your-own-cluster), such as
  `cache https://10.200.0.100:9190 from /home/me/.config/jolt/client.conf`.
- With an [email report](workspace.md#email-reports), it prints its `to`,
  `cc`, `bcc` and `when`, each with where it came from, such as
  `email when failure from --email-when`.

#### Debug (`-vv`)

Also each lookup's fingerprint and result, and for each job about to run,
its complete command, environment, working directory and the paths its
sandbox allows.

#### The last line

If any job ran, the last line gives the total time:
`build succeeded in 4.2 s`, or
`build failed in 42 s: 120 succeeded, 1 failed, 7 cancelled`. A failed
build first lists each failed job with its error.

This time and the times in job lines are written the same way, rounded
down: `4.2 s` under 10 seconds, `42 s` under a minute, `1 min 20 s` under
an hour, and `1 h 2 min` from there.

### Building one job

A single-job request (`:<output>`) runs that job and the jobs it reads
from, prints its line even on a cache hit, and places nothing in
`.jolt/out`. Use it to build one object file, for example, without
building the rest of the task. The output may also be that of a job a creating job makes
when it runs (`cxx.scan`, `googletest.list`, `go.list`, `rust.list`,
`cmake.import`, `meson.import`), such as the compile of a C++ module
source: when no declared job has it, every creating job of the task
instance runs first (or hits), and the build fails, exit code `1`, if
none of the jobs they created has it either. A declared job with the
output wins, and then no creating job runs.

An output that holds `*` or `?` is a glob pattern, matched against the
whole of each output of the task instance's jobs (relative to its output
directory, with `/` on every OS): `*` matches any number of characters
but `/`, `?` one character but `/`, and a path part `**` any number of
directories, none included; `[` and every other character match
themselves. The request names every job with at least one output that
matches, each once: `jolt.lib:src/dsl/*` the compiles of `src/dsl`,
`jolt.lib:src/dsl/**/*.o` also those of its subdirectories. When the
task instance has creating jobs, they all run (or hit) first, and the
jobs they create are matched too. A pattern that matches no output is an
error naming the pattern and the task instance, exit code `1`. Requests
may mix patterns and outputs; the build needs the union of the jobs they
name. Each named job prints its line, also on a cache hit, and nothing is
placed in `.jolt/out`.

Quote a request with a pattern where the shell would expand it itself:
zsh by default, and bash with `failglob`, refuse a word that matches no
file. For example `jolt build "jolt.lib:src/dsl/*"`.

### With a shared cache

With a shared cache in `jolt.workspace` or `client.conf`, and in any build
mode but local-only, a lookup that misses the local
cache asks the shared cache, and a hit is downloaded into the local cache.
The client presents its token, the credential that
[`jolt login`](#jolt-login) stores. If the token may write (a ci or worker
token), the artifact of every job that ran is uploaded in the background,
and the build waits for its uploads before it exits; a failed upload is a
warning, never a failure. A shared cache that is unreachable, refuses the
token, or has no token to use is a single warning; the build goes on
without it and tries it again after 30 s. See
[The shared cache](../shared-cache.md).

### Stopping a build

Interrupting with Ctrl-C (SIGINT) or SIGTERM stops scheduling, as a failure
does, also with `--keep-going`. When the build stops, after a failure or
the first Ctrl-C, only three kinds of work finish:

- jobs whose commands are running, which publish their artifacts;
- the downloads and transfers Jolt performs itself for a job
  (`rule.http.get`, `rule.git`, Go modules and crates, `rule.oci.pull` and
  `rule.oci.push`);
- the uploads to the shared cache of jobs that succeeded.

Every other job is cancelled at once, even while it runs, and none of them
publishes or places anything:

- lookups, with their lookups and downloads in the shared cache, which
  print `cancelled download <job> (<time>)`;
- jobs waiting for their CPUs or being staged;
- toolchain discovery, whose drivers are stopped
  (`cancelled toolchain.discover <configuration> (<time>)`);
- the placing of artifacts in `.jolt/out`.

The first Ctrl-C prints, above the status line and into `jolt.log`, what
the build waits for:
`interrupted: waiting for 3 running jobs; interrupt again to cancel them`.
It counts only the jobs that may finish (`1 running job` for one,
`interrupted` alone when none is), and from then on the status line counts
only those as running. The jobs' processes don't get the Ctrl-C: they run
in a process group of their own, as does the `git` of a `rule.git`
checkout.

A second Ctrl-C cancels the running jobs too. Their sandboxes are killed,
and the work Jolt does itself without a command stops at once: the
downloads of `rule.http.get`, the fetches of `rule.git` (`git` is killed),
the Go modules and crates it fetches, and the transfers of `rule.oci.pull`
and `rule.oci.push`. Each prints `cancelled <job> (<time>)`, and nothing
they did is published; with `--remote`, the scheduler cancels them on the
workers.

Artifacts that were built or fetched but not yet placed in `.jolt/out`
when the build stopped aren't placed: they stay in the local cache, and
the next build places them without running their jobs. Once the build has
ended, Ctrl-C stops the wait for uploads to the shared cache, and those
not finished are dropped.

An interrupted build exits with `130`, whatever its jobs' states, after
the summary of a failed build, such as `build failed in 12 s: 40
succeeded, 0 failed, 25 cancelled`.

Exit codes: `0` succeeded, `1` failed, `2` an error before the build
started (no `jolt.workspace`, an error in a `jolt.workspace`, invalid
command line), `130` interrupted.

### Build modes

A build runs in one of four build modes, which say where its jobs run and
which caches it uses:

| Mode | Option | Jobs run | Caches |
| --- | --- | --- | --- |
| local (the default) | `-l`, `--local` | on this machine | the local cache, and the shared cache if one is configured: lookups that miss locally ask it, and with a token that may write, what the build produces is uploaded |
| local-only | `-ll`, `--local-only` | on this machine | the local cache only: Jolt never connects to the shared cache, looks nothing up there, uploads nothing and warns of nothing about it |
| remote | `-r`, `--remote` | on the cluster; this machine also runs the cluster jobs that would wait | the shared cache, see below |
| remote-only | `-rr`, `--remote-only` | on the cluster only: this machine runs only jobs that create jobs and those of `local = true` tasks | the shared cache |

A short option given twice is its doubled form: `-l -l` is `-ll`, `-r -r`
is `-rr`. The same mode given twice is as if given once
(`-rr --remote-only`); two different modes, such as `-r -l` or
`-l -rr`, are an error naming both options (exit code `2`).

Your [`client.conf`](workspace.md#clientconf-your-own-cluster) may set
the default mode, `mode = "remote"`; a mode option on the command line
replaces it, and without either the mode is local. `jolt.workspace` sets
no mode. The remote modes need a scheduler, in `jolt.workspace` or
`client.conf`: without one, `jolt build` exits with `2` before the build
starts, with an error naming the mode and where it was selected, such as
`the build mode remote-only, selected with -rr, needs a scheduler in
jolt.workspace or client.conf`. The mode is part of no fingerprint: a job
has the same fingerprint, and shares its artifact, in every mode.

With `--remote` (either remote mode), the work is split between the client
and the cluster:

- The client still discovers, parses and looks up every job itself.
- It sends each job that has to execute to the scheduler as soon as its
  lookup misses, while it pushes the workspace files the job declares to
  the shared cache, where the workers fetch them.
- A lookup counts only the shared cache: an artifact that only the local
  cache holds is built again on the cluster.
- Workers' output is shown as a local job's, stdout and stderr apart, and
  requested artifacts are fetched from the shared cache into `.jolt/out`.
- Jobs that create jobs from an artifact (`cmake.import`, `meson.import`)
  still run on the client.
- The client also runs the build's cluster jobs that no free worker can
  take, with the CPUs and memory it has free (`-j` limits them), unless
  the mode is remote-only (`-rr`) or the build uses a jobserver.
- If the connection drops, the client attaches to its build again, and
  resubmits it if the scheduler restarted; an unreachable scheduler is
  tried 8 times over about 150 s.

`--remote` exits with `2` before the build starts when:

- neither `jolt.workspace` nor `client.conf` names a scheduler (see
  above) or a shared cache;
- no token is configured, or the token file can be read by others;
- the scheduler refuses the build (a priority the token doesn't allow,
  another fingerprint format version) or stays unreachable.

See [Remote builds](../remote-builds.md).

## jolt monitor

```text
jolt monitor [options] [<request>...]
```

`jolt monitor` rebuilds when you save a file, so that you see the result
of an edit without running `jolt build` again. It builds the requests as
`jolt build` does, then watches the files of the workspace that the build
read and builds the same requests again, with the same options, each time
one of them changes, until you press Ctrl-C.

It takes `jolt build`'s requests and options (`-j`, `-k`, `-d`, `--remote`,
`--audit` and the others); with no request it builds the task `default`. The
exceptions are `--email-when` and `--no-email`: `jolt monitor` sends no
email report, and either option is a usage error (exit code `2`).

```text
$ jolt monitor app
...
build succeeded in 4.2 s
watching 12 files; Ctrl-C to stop
changed: app/src/main.cpp
...
```

What it watches are the inputs of the last build, in the workspace and its
included workspaces:

- every file whose content is in a job's fingerprint, with the headers a C
  or C++ compile read;
- every recipe, rules file and `jolt.workspace` the build parsed;
- every directory it listed for a `glob` or a directory input;
- every rules directory it read `.rules` and `.classes` files from, so
  that a file created, deleted or renamed there counts too (a new rules
  file starts a build).

A file's change is its content, size or modification time changing, or the
file being deleted or renamed. Nothing outside the workspace is watched
(toolchains, host programs, `client.conf`, the Nix store), nor anything
under `.jolt` or in a directory that a workspace's `exclude` list excludes
(each included workspace's own list). The operating system notifies the
changes (inotify on Linux, ReadDirectoryChangesW on Windows); nothing is
polled.

Once no change has been seen for 200 ms, it prints a line naming the
changed files (five at most, then `and N more`) and starts a build. Only
the jobs whose inputs changed, and those that depend on them, run: the
others hit the cache.

A change while a build runs cancels that build at once, as a second Ctrl-C
of `jolt build` would (nothing the cancelled jobs made is kept), prints
`the build was cancelled because files changed`, and starts the next
build. After each build, whatever its result, the build's result line
comes, then `watching N files; Ctrl-C to stop`.

A build that fails, and an error in the recipes, don't stop it. After a
recipe error it watches the recipes it read along with the inputs of the
last build that evaluated, so that fixing the recipe starts a build. A
recipe error here is an error in a recipe, a rules or classes file or a
`jolt.workspace`, whatever exit code `jolt build` gives it:

- an evaluation error (`2`);
- a syntax error or a broken rules or classes file (`1`);
- a remote include that can't be fetched or unpacked or holds no
  `jolt.workspace`, which editing `jolt.workspace` fixes.

Each build writes its log in `.jolt/log` as `jolt build` does; nothing is
cleared from the terminal.

The first Ctrl-C (SIGINT or SIGTERM) stops a running build as `jolt
build`'s does, then ends `jolt monitor`; a second cancels the running
jobs. Exit codes:

- `130` when interrupted;
- `2` for an error before the first build (no `jolt.workspace`, an invalid
  command line), and when the first build ends with exit code `2` for
  anything but an error in the recipes, such as `--remote` with no
  scheduler configured, after printing the error. In a later build, such
  an error is printed and it keeps watching;
- `1` when the operating system refuses to watch an input, with an error
  naming it and the reason.

On Linux, past the limit of inotify watches the error gives the limit's
value and the sysctl that raises it:

```sh
sudo sysctl fs.inotify.max_user_watches=524288
```

## jolt generate

```text
jolt generate <generator> [<arg>...]
```

Runs a generator: a command built into Jolt that writes a file for another
tool, such as the compilation database an editor reads, or for the
workspace, such as a lock file that pins the versions of downloaded
packages. `jolt generate` without a generator, and `jolt generate
--help`, list the generators with a line each; `jolt generate <generator>
--help` shows a generator's arguments and options. A name that isn't a
generator is a usage error, exit code 2, that lists the generators and
suggests the one whose name is close; nothing runs. Tab completes the
generators' names after `jolt generate` (see
[jolt completion](#jolt-completion)). The generators:

| Generator | Writes |
| --- | --- |
| [`compdb`](#jolt-generate-compdb) | A compilation database, `compile_commands.json`, for clangd and other tools. |
| [`helm.lock`](#jolt-generate-helmlock) | The lock files of Helm charts' dependencies, `jolt.helm.lock`. |
| [`maven.lock`](#jolt-generate-mavenlock) | The lock files of java toolchains' Maven artifacts. |
| [`nuget.lock`](#jolt-generate-nugetlock) | The lock files of dotnet toolchains' NuGet packages. |

A generator that needs a directory of its own under `.jolt` uses
`.jolt/<generator>/`. `jolt generate` never sends an email report (only
`jolt build` does).

### jolt generate compdb

```text
jolt generate compdb [-o <path>] [<request>...]
```

Editors and tools such as clangd need to know how each source file is
compiled: its include directories, defines and flags. They read that from
a compilation database. `jolt generate compdb` writes one, in clang's
[JSON Compilation Database](https://clang.llvm.org/docs/JSONCompilationDatabase.html)
format: `compile_commands.json` at the workspace root, or the file `-o`
names (relative to the current directory).
[Editor support](../editor.md) says how the VS Code extension keeps it up
to date.

The database has one entry (`directory`, `file`, `arguments`, `output`)
for each C and C++ compile of the requested task instances, or of the task
named `default` without a request, and of every task instance they
require, directly or through others. The requested ones come in the order
of the requests, each followed by those it requires, each listed once. A
source that two task instances compile, such as `lib` and
`lib:debug=true`, has an entry for each.

A header source in `cxx.sources` (a header that isn't compiled) has an
entry too, after its task instance's compiles, so that tools index it with
the task's settings: the arguments of the compile of the task's first C++
source (or, without one, its first C source), with the header as its file,
`-x c++-header` (`c-header`; with msvc the compile's `/TP` or `/TC`), and
without the output and dependency file options and without `output`. A
task with no C or C++ source gives its header sources no entry.

The compiles themselves don't run. `jolt generate compdb` runs, or finds in the
cache, only the jobs that make what they read available: generated
sources and headers, dependencies' artifacts and the module files of
C++20 module interfaces, whose compiles do run.

A job sees some of its inputs at fixed paths inside its sandbox, which
don't exist on your machine. So that a tool can open every file an entry
names, every path in an entry is absolute and real on your machine:

- Workspace files are at their place in the workspace.
- The files a job sees at a fixed path (a dependency's artifact, the
  compile's output and temp directories) are placed below
  `.jolt/compdb/<config>/<task>/`, as clones, hard links or copies of the
  local cache's files. A task instance's outputs are in its `.out`
  directory there, a compile's temp directory in `.tmp/<n>`.
- In a configuration with a `root` image, the image's root file system is
  placed at `.jolt/compdb/<config>/root/`, and the paths inside the image
  that an entry names (the driver, the image's include directories) are
  below it.

A CMake or Meson project built in native mode (`cmake.opaque = false`,
the default) has an entry for each compile of its `build.ninja`: the
configure and import jobs run, and the imported jobs whose outputs the
compiles read, such as custom commands that generate headers, but not the
compiles. The entries' directory is the project's build directory,
assembled once in `.jolt/compdb/<config>/<task>/.out/build/` from the
configure job's artifact and those outputs.

Each entry's arguments are options its driver (the compiler program, such
as `g++`) accepts, so that a tool that runs the driver with them, such as
Microsoft's C/C++ extension, can. They also name every system include
directory, so that clangd finds the toolchain's headers rather than your
machine's. With a gcc toolchain,
each entry has, right after the driver, `-nostdinc` and an `-isystem` for
each of the toolchain's system include directories; with a clang
toolchain, `--target=<target>`, `-nostdlibinc` (which keeps clang's
builtin headers, such as `<immintrin.h>`) and an `-isystem` for each of
them. A C entry gets the C driver's directories, a C++ entry the C++
driver's. A toolchain from a
task is placed in `toolchain/` of that task's directory below
`.jolt/compdb`, and its drivers report their target and directories in
a sandboxed job of their own (`toolchain.discover`), whose result is
cached as a job's artifact; they never run outside a sandbox.

The database and `.jolt/compdb` are replaced only when every needed job
succeeded; when one fails, both stay as the last `jolt generate compdb` left them,
and the exit code is that of `jolt build`. When `-o` names a file in
`.jolt/compdb`, as the VS Code extension's does
(`.jolt/compdb/compile_commands.json`), the rest of `.jolt/compdb` is
replaced around it and the database is then replaced at once, so it is
never missing. `jolt build` never changes
them and `jolt generate compdb` never changes `.jolt/out`. Without a compile, it
writes `[]` and warns. It ends with the database's path and its number of
entries.

| Option | Meaning |
| --- | --- |
| `-o`, `--output <path>` | Write the database there. A directory, or a path whose directory doesn't exist, is an error with exit code 2 before anything runs. |
| `-d`, `-j`, `-s`, `-m`, `-v` | As for `jolt build`. |

Any other option of `jolt build` (`--force`, `--remote`, `-k`...) is an
unknown option, and a request that names a job (`lib:a.cpp.o`) is a
usage error: both exit with 2. The jobs run on this machine, with the
shared cache, whatever build mode `client.conf` selects.

### jolt generate maven.lock

```text
jolt generate maven.lock [<toolchain>...]
```

A java toolchain definition lists the Maven artifacts (jars) its tasks
compile against. This generator pins them: it resolves the Maven artifacts
of the named java toolchains of the
workspace's rules, or of every java toolchain that sets `artifacts`, from
the toolchain's repository (or the one `client.conf`'s `maven` block
names), and writes each toolchain's lock file: every artifact of the
closure with its version, the sha256 of its jar and its dependencies
([Java programs and JUnit tests](../guide/java.md#the-lock-file)). The
highest requested version of an artifact wins; one written in `artifacts`,
then one a BOM manages, wins over both. It prints the artifacts it added,
removed or changed and the file it wrote with its number of artifacts, or
that the file is unchanged; the same inputs give the same bytes.

A name that isn't a java toolchain with artifacts, a `-SNAPSHOT` version,
a dependency whose type isn't `jar` and a POM, jar or `maven-metadata.xml`
the repository doesn't have are errors that name the toolchain and the
artifact, with the chain of artifacts that requires it; that toolchain's
lock file is left as it was, and the exit code is 1. An error in
`jolt.workspace`, a rules file or `client.conf` exits with 2.

### jolt generate nuget.lock

```text
jolt generate nuget.lock [<toolchain>...]
```

Does for NuGet what `maven.lock` does for Maven. It resolves the NuGet
packages of the named dotnet toolchains of the
workspace root's rules, or without names of every dotnet toolchain there
that sets `packages`, and writes each one's lock file
([C# and NuGet packages](../guide/dotnet.md)). Toolchains of included
workspaces are locked from within those workspaces. It runs on the
client, with network, and needs no .NET SDK: it reads the service index of
the toolchain's source (`client.conf`'s `nuget { source }`, else the
definition's `source`, else nuget.org), and the `.nuspec` files, version
lists and `.nupkg` files of the feed's package base address. It runs no
program and no code of the packages.

For each toolchain it prints one line per package added, removed or
changed, with the old and the new version, the warnings for versions the
definition writes above a range another package requests, and then the
lock file's path and its number of packages, or that it is unchanged:

```console
$ jolt generate nuget.lock net8
net8: added Serilog 4.0.0
net8: added Serilog.Sinks.Console 6.0.0
net8: wrote rules/nuget.lock: 2 packages
```

The lock file is written only when the toolchain's packages all
resolved, by replacing the old one in one step. Exit codes: `0` when every
named toolchain was locked; `1` when one couldn't be, with an error naming
the toolchain, the package and why: a package or version the feed doesn't
hold (with the chain of packages that requires it, `A/1.0.0 >
B/2.0.0 > C/1.5.0`), a feed that can't be reached, a `.nuspec` that isn't
valid XML, a range no version satisfies, ranges no one version satisfies,
or a package without assets for the target framework; `2` for an error in
`jolt.workspace` or the rules files, and for a name that isn't a dotnet
toolchain with packages.

### jolt generate helm.lock

```text
jolt generate helm.lock [<dir>...]
```

A Helm chart may depend on other charts, which its `Chart.yaml` lists with
version constraints. This generator chooses a version of each and records
it with its digest, so that every build renders the same charts. It locks
the dependencies that `Chart.yaml` lists of the charts in the named
directories (relative to the working directory), or without names of
every workspace chart that a task of the workspace root's recipes renders
with `rule.helm.template` (by a literal `chart`, or its default `"."`) and
whose `Chart.yaml` lists dependencies
([Kubernetes](../guide/kubernetes.md#chart-dependencies)). It runs on the
client, with network, and needs no helm:

- a repository `oci://<registry>/<path>` is resolved by listing the tags
  of `<path>/<name>` and choosing the highest version that satisfies the
  dependency's `version` as a semantic version constraint; the digest is
  that of the chart's OCI manifest;
- an `http` or `https` repository by its `index.yaml`, choosing likewise
  among the entries of the name; the digest is `sha256:` and the sha256 of
  the `.tgz` it fetches, which must match the digest `index.yaml` gives;
- a repository `file://<path>` names a chart directory of the workspace,
  which isn't fetched; its own dependencies are locked too.

A version without an operator must match exactly, and pre-releases are
chosen only by a constraint that names one. It writes `jolt.helm.lock`
next to `Chart.yaml`: the format version 1, `input_hash` (the sha256 of
the dependencies list as canonical JSON) and one entry per fetched
dependency, by its name or alias, with `chart`, `version` and `digest`;
keys sorted, two spaces of indentation and a newline at the end. For each
chart it prints one line per dependency added (`+`), removed (`-`) or
changed, then the lock file, or that it is unchanged:

```console
$ jolt generate helm.lock deploy/chart
deploy/chart/jolt.helm.lock: + postgresql 15.5.1
wrote deploy/chart/jolt.helm.lock
```

Credentials come from the registry's entry in the Docker config file for
`oci://` and from `client.conf` for `http` and `https`; they never appear
in the lock file or the output. A chart's lock file is written only when
every dependency resolved, by replacing the old one in one step. Exit
codes: `0` when every chart was locked; `1` when one couldn't be, with an
error naming the chart, the dependency and why (a repository that can't
be reached or answers with an error, no version within the constraint,
naming the versions there are, an archive whose hash differs from
`index.yaml`'s, a `file://` path that isn't a chart directory of the
workspace), and for a name that isn't a directory holding a `Chart.yaml`;
`2` for an error in the recipes or rules.

## jolt list

```text
jolt list
```

Prints the name of every task you can request, one per line, sorted:
tasks defined with `task`, tasks that components generate (including those
generated only in some configurations), and tasks that inherit from
another. Presets aren't listed. It parses every recipe but builds nothing. A syntax error or a
duplicate task name is reported with exit code 1; an error in a
`jolt.workspace` with exit code 2, as for `jolt build`.

## jolt inspect

```text
jolt inspect [options] <request>
```

Shows how a task instance would be built, without running its jobs. The
one kind of job it does run is a [check](../guide/checks.md) that the
task's evaluation reads and the cache has no answer for: the evaluation
can't go on without the answer, and the answer is kept in the cache for
the next build. Use it to find out which values a rule received and
where each came from, which jobs a task declares, and why a job's
fingerprint changed
([Debugging a rebuild](../caching.md#debugging-a-rebuild)). It shows:

- the task's name, documentation (the `#` comments above its `task` line)
  and where it is defined;
- each parameter: name, type, allowed values or range (`in 1..64`), default, documentation, and
  the value the request binds. If a parameter without a default isn't
  bound, it stops here and names the parameters to set (exit code 0);
- the configuration and the attributes the task instance read, its
  dependencies (marked private, or with their configuration), tools,
  system libraries, rules in order, and named artifacts with their fields;
- under the heading Checks, each check whose answer the task's evaluation
  read, as in `cc.has_header("sys/epoll.h") = true`;
- under each rule, each of its params with its final value and where that
  value came from, with file and line: the rule's use block, the task, a
  preset, a class, a component, a base task, an
  [override](../language/overrides.md) of the task, a value an earlier rule
  provided, or the param's default. A value several contributions built,
  such as a list appended to with `+=`, names the last one and says so;
- for each source that a `file` block matches, the per-file params whose
  value differs from the task-wide one, with the last file block that
  changed each.

```text
Rules
  cxx.library
    cxx.sources = [lib/a.cpp]  from the task "lib" at lib/jolt.build line 8
    cxx.flags = [-Wshadow, -DNDEBUG]  from the task "lib" at lib/jolt.build line 11, and other contributions
    cxx.std = c++20  from the param's default at <builtin>/cxx.rules line 17
    cxx.warnings = error  from the preset "strict" at lib/jolt.build line 14
```

`jolt inspect rule.<name>`, `preset.<name>`, `host.<name>` or
`syslib.<name>` shows that definition instead, without evaluating any
task: where it is defined (or that it is builtin) and its documentation;
for a rule, its params with type, allowed values or range, default, `per_file` and
documentation, and the names it provides; for a preset, its values in
order and the presets it uses; for a host program, its dirs as written;
for a system library, its libs or pkg-config module. A request with one of
these prefixes always names a definition. If the workspace and the
workspaces it includes define the name more than once, each definition is
shown with the included workspace's directory. A name nothing defines is an
error, with exit code 2.

```text
$ jolt inspect rule.cxx.library
rule.cxx.library  (builtin)

Parameters
  cxx.sources: list<path>
  cxx.headers: list<path> = []
  cxx.incpaths: list<path> = [] per_file
  ...
```

| Option | Meaning |
| --- | --- |
| `-v` | Also list each job the task instance declares, by kind and name, and, under `Cluster`, the scheduler, shared cache and `ca` the build uses, each with the file that set it: `jolt.workspace` or your [`client.conf`](workspace.md#clientconf-your-own-cluster). A job that creates jobs when it runs (`googletest.list`, `go.list`, `rust.list`, `cmake.import`, `meson.import`, `ninja.import`, `cxx.scan`) is followed by the jobs it creates, if the local cache holds its result, each marked `(created by <job>)`; otherwise by `(created when <job> runs)`. A `cxx.scan` job is followed by its source's compile once the local cache holds the results of all the task's scans (and of the scans of the dependencies whose modules it imports). No job runs. |
| `-vv` | Also, for each job: inputs, outputs, command with placeholders, fingerprint, whether the local cache holds it, and every influence as fingerprinted. |
| `-s <text>`, `--salt <text>` | Show fingerprints as `jolt build --salt <text>` would. Implies `-vv`. |
| `--json` | Print one JSON document with everything `-vv` shows, the rule params with their origins, the per-file values, or the definitions (schema: `requirements/contracts/inspect.schema.json` in the Jolt repository). |

See [Caching and fingerprints](../caching.md#debugging-a-rebuild).

## jolt fmt

```text
jolt fmt [--check] [<file>...]
```

Rewrites recipe files in the canonical format: the given files, or every
`jolt.build` of the workspace and every file of each of its rules
directories. The canonical format is the one layout Jolt accepts for a
recipe file (indentation, spacing, aligned `=` signs). A file that isn't
in it fails the build, like a syntax error, with an error that tells you
to run `jolt fmt` ([Files and syntax](../language/files-and-syntax.md)).

| Option | Meaning |
| --- | --- |
| `--check` | Change nothing; list the files that aren't canonical and exit with 1 if there are any. |

A file with a syntax error is reported and left unchanged, and the exit
code is 1, also for a `jolt.workspace` that doesn't parse. A rules
directory that `jolt.workspace` lists and that doesn't exist is an error in
`jolt.workspace`, with exit code 2, as for `jolt build`; the other files
are still formatted.

## jolt clean

```text
jolt clean [--yes] [<request>...]
```

Removes build results, to free disk space or to make the next build run
jobs again. It works in two ways:

- With requests: removes, for each task instance, its jobs' artifacts and
  include records from the local cache and its directory in `.jolt/out`.
  Its dependencies' artifacts stay.
- Without: removes `.jolt/out`, `.jolt/log`, `.jolt/compdb`, and every artifact, include
  record and unpacked image (`root = task <image>`) in the local cache,
  which all your workspaces share. It first prints the cache's size and
  directory and asks for confirmation.

An include record, here, is what the cache keeps of the headers a compile
read ([Headers](../caching.md#headers)). Both ways also remove the staging
directories in the local cache that killed builds left, which no running
job holds; a staging directory is where a job's inputs are put together
before it runs.

It prints how much space it freed, and never removes an artifact that a
running build holds, an unpacked image that a running job uses, or the
staging directory of a running job.

| Option | Meaning |
| --- | --- |
| `-y`, `--yes` | Don't ask. Without it, and with no terminal on stdin, `jolt clean` removes nothing and exits with 2. |

## jolt completion

```text
jolt completion bash|zsh|fish|powershell [--no-descriptions]
```

Prints a script that, loaded in that shell, completes Jolt's commands and
options and the build requests of `jolt build`, `jolt monitor`, `jolt clean`,
`jolt generate compdb` and `jolt inspect`, including the value of `-d`,
and the generators' names after `jolt generate`:

```sh
source <(jolt completion bash)            # bash, with the bash-completion package
source <(jolt completion zsh)             # zsh, after compinit
jolt completion fish | source             # fish
jolt completion powershell | Out-String | Invoke-Expression   # PowerShell
```

The Tab key then offers, for the word being typed:

| Typed | Offered |
| --- | --- |
| `li` | the task names that start with it, as `jolt list` prints them; for `jolt inspect` also `rule.`, `preset.`, `host.` and `syslib.` definitions |
| `lib:` or `lib:debug=true,` | `<param>=` for each parameter of the task not yet bound |
| `lib:opt=` | the parameter's allowed values, in the order declared; `true` and `false` for a `bool`; nothing otherwise. A value that holds `,`, `:`, `@`, a quote or white space is offered quoted |
| `lib@` or `lib:debug=true@` | the configurations of the workspace root's `jolt.workspace`, and `host` |
| `lib@linux-amd64-gcc:`, `lib:debug=true:`, or `lib:` when no parameter starts with the typed text | `jolt build` only: the outputs of the task instance's jobs, one directory level at a time, as file names are: the jobs `jolt inspect -v` shows, so also those created from a creating job's artifact in the local cache, such as the compiles of C++ module sources once their scans have run |

After `-d`, a task name is offered with its colon (`lib:`), and no
configuration or output is offered. No space follows a candidate the request
goes on after (a task name, `<param>=`, a value, a configuration, a
directory of outputs); a space follows a job's whole output. No output is
offered while a parameter without a default is unbound. Where there is
nothing to offer, such as outside a workspace or with an error in a recipe,
nothing is offered, not even file names, and nothing is printed. zsh, fish
and PowerShell show a description beside each candidate: a task's or
definition's first line of documentation, a parameter's type, default and
first line of documentation, and a configuration's os, arch and toolchain.

Completion reads every recipe each time, as `jolt list` does. It runs no
job, contacts neither the scheduler nor the shared cache, and changes
nothing in `.jolt` or the local cache.

## jolt lsp

```text
jolt lsp
```

Runs the language server on stdin and stdout: the process an editor starts
to get diagnostics, completion and navigation for recipe files. You don't
normally run it yourself. See [Editor support](../editor.md).

## jolt cache serve

```text
jolt cache serve [--config <file>] [--listen <addr>] [--storage <dir>]
                 [--certificate <pem>] [--key <pem>] [--token-store <file>]
                 [--size-limit <size>] [--min-free <size>]
```

Runs the shared cache server, which stores artifacts for every client and
worker that points at it.
[Running the shared cache](../cluster-by-hand/shared-cache.md) walks
through setting one up, and [Setting up a cluster](../cluster.md) shows
`jolt cluster`, which runs it together with a scheduler with less to
configure. The server offers the services of `contracts/cache.proto` (in
the Jolt repository's `requirements/` directory) over
gRPC, on one TLS 1.3 listener with HTTP/2. There is no clear-text listener.
It reads `/etc/jolt/cache.conf`, or the file named with `--config`, and the
command-line options override the file's settings of the same name:

```text
cache {
  listen      = ":9090"                    # default
  storage     = "/var/lib/jolt/cache"      # default; created with mode 0700
  certificate = "/etc/jolt/tls/cache.pem"  # required: the certificate chain
  key         = "/etc/jolt/tls/cache.key"  # required: the private key
  token_store = "/var/lib/jolt/cache/token-store"  # default: token-store in storage
  size_limit  = 2 TiB                      # default: 80% of storage's file system
  min_free    = 50 GiB                     # default: 10% of storage's file system
}
```

`size_limit` and `min_free` bound the disk space the cache uses:

- `size_limit` is the most its storage may hold. It must be more than
  `0 B`.
- `min_free` is the free space the server keeps on the file system that
  holds its storage, whatever else uses it; `0 B` keeps none. A `min_free`
  as large as that file system, or larger, stops the server before it
  listens, with an error naming the file (or `--min-free`), `min_free`,
  its value and the file system's size.
- When the free space is below `min_free`, or the storage is over
  `size_limit`, the server evicts the least recently used artifacts that
  no build holds. It does so before it stores each upload and at least
  once a minute. A running build holds the artifacts it uses, so they are
  never evicted under it.
- An upload that would leave less than `min_free` free after that is
  refused with an error saying the shared cache is out of space.

Relative paths are relative to the file's directory. An unknown setting, a
missing certificate or key, or a storage directory it can't write stops it
before it listens. Once it listens it logs `ready on <listen> with storage
<dir>`; its log, on standard error, also has each refused call (method,
status, token id and peer address), each published artifact, each eviction
and each reload of the certificate or token store, and never a token or key.
It rereads the certificate, key and token store when they change: new
connections get the new certificate, and a certificate and key that don't
load together (a certificate replaced before its key) are logged and the
last good ones stay in use. SIGTERM or SIGINT stops it: calls in progress
may finish for up to 30 s and it exits with 0; a second signal stops it at
once with 1.

## jolt cache check

```text
jolt cache check [--config <file>]
```

The shared cache's health check, for a service manager or a container's
liveness probe to run on the server's machine. It connects to the `listen` address of
`/etc/jolt/cache.conf`, or of the file named with `--config`, and completes
a TLS 1.3 handshake that succeeds only if the server presents the leaf
certificate of the configuration's `certificate` file, and so holds its
key. No CA and no host name are checked: the check runs beside the server,
with its configuration. It sends no token and no request, and exits with 0
if the handshake completes and 1 otherwise, with an error naming the address
and the reason.

## jolt scheduler

```text
jolt scheduler [--config <file>] [--listen <addr>] [--certificate <pem>]
               [--key <pem>] [--token-store <file>] [--retention <duration>]
               [--worker-timeout <duration>] [--no-worker-wait <duration>]
               [--max-returns <n>] [--heartbeat <duration>] [-v]
```

Runs the scheduler of a build cluster (Linux only; elsewhere it exits with
2). The scheduler takes the jobs of `jolt build --remote` builds and
assigns each to a worker that can run it
([Remote builds](../remote-builds.md),
[Running the scheduler](../cluster-by-hand/scheduler.md),
[Setting up a cluster](../cluster.md)). It offers the services of
`contracts/scheduler.proto` over gRPC, on one TLS 1.3 listener with HTTP/2.
There is no clear-text listener. It reads `/etc/jolt/scheduler.conf`, or the
file named with `--config`, and the command-line options override the
file's settings of the same name:

```text
scheduler {
  listen         = ":9091"                    # default
  certificate    = "/etc/jolt/tls/sched.pem"  # required: the certificate chain
  key            = "/etc/jolt/tls/sched.key"  # required: the private key
  token_store    = "/var/lib/jolt/scheduler/token-store"  # default
  retention      = 180 s  # default: how long a build whose client disconnected is kept
  worker_timeout = 60 s   # default: how long a worker may send nothing before it is lost
  no_worker_wait = 60 s   # default: how long a job no registered worker can run stays ready
  max_returns    = 3      # default: how many times a job may return to ready
  heartbeat      = 10 s   # default: the heartbeat interval sent to workers
}
```

Durations are written as in recipes (`180 s`, `3 min`, `1 h`), on the
command line too. Relative paths are relative to the file's directory. An
unknown setting, a value of the wrong type, a missing certificate or key,
or an address it can't bind stops it with an error naming the file and the
setting, or the address. Once it listens it logs `Jolt <version> scheduler
listening on <listen>: ready`. Its log, on standard error, one line per
event starting with the UTC time, has builds, workers, refused calls (with
the token's id, never the token) and certificate reloads, and with `-v` each
change of a job's state. It reloads the certificate as `jolt cache serve`
does. SIGTERM or SIGINT ends every open call as unavailable and exits at
once with 0.

## jolt scheduler check

```text
jolt scheduler check [--config <file>]
```

The scheduler's liveness probe, as `jolt cache check`: a TLS 1.3 handshake
with the `listen` address of `/etc/jolt/scheduler.conf` (or `--config`) that
succeeds only if the scheduler presents the leaf certificate of the
configuration's `certificate` file. No token and no request; exits with 0 if
it completes and 1 otherwise.

## jolt worker

```text
jolt worker [--config <file>] [--scheduler <url>] [--cache <url>] [--ca <pem>]
            [--token-file <file>] [--cache-dir <dir>] [--cache-size <size>]
            [--cpus <n>] [--memory-threshold <size>] [--id <id>]
            [--nix-store-size <size>]
```

Runs a worker of the build cluster: the process that registers with the
scheduler, runs the jobs it is assigned in sandboxes, and uploads their
artifacts to the shared cache (see [Running workers](../cluster-by-hand/workers.md)).
It reads the file named with `--config`, or else your own
`~/.config/jolt/worker/worker.conf` (below `$XDG_CONFIG_HOME` if set) if it
exists, and `/etc/jolt/worker.conf` otherwise; root reads only the latter,
and on Windows it is `%ProgramData%\jolt\worker.conf`. The command-line options
override the file's settings of the same name:

```text
worker {
  scheduler        = "https://sched.example:9091"  # required, https only
  cache            = "https://cache.example:9090"  # required, https only
  ca               = "/etc/jolt/ca.pem"            # certificates trusted besides the OS's
  token_file       = "/etc/jolt/worker.token"      # required unless JOLT_TOKEN is set
  cache_dir        = "/var/cache/jolt"             # the local cache
  cache_size       = 50 GiB                        # its size limit
  cpus             = 8                             # the CPU limit (default: logical CPUs)
  memory_threshold = 4 GiB                         # default: 10% of total RAM
  id               = "gpu-a"                       # default: the host name
  toolchain {                                      # repeatable; replaces detection
    kind   = "gcc"
    driver = "/opt/gcc-14/bin/gcc"
  }
  nix_caches       = ["https://nixcache.example"]  # Nix binary caches
  nix_store_size   = 50 GiB                        # Nix store size limit
  devices {                                        # devices it offers jobs (caps.device.<name>)
    board1 = "/dev/ttyUSB0"
  }
  secrets_dir      = "/etc/jolt/secrets"           # secrets it offers jobs (caps.secret.<name>)
}
```

Relative paths are relative to the file's directory. A missing or invalid
file, an unknown setting, a url that isn't https or no token stops it with
an error naming the file and the setting. So does a machine whose sandbox
can't be set up, before it registers.

A worker tells the scheduler which toolchains it offers, and gets only the
jobs it has the toolchain for. Without `toolchain` blocks it detects
each `gcc`/`g++` and `clang`/`clang++` pair on `PATH`, also with a version
suffix such as `gcc-14`, and prints the kind, version and path of each one
it offers.

A scheduler that refuses it (another fingerprint format version,
another protocol version, or its token) stops it with exit code 1 and an
error naming the scheduler. A lost connection is retried after 1, 4, 10,
15, 20, 25, 35 and then every 40 s, while its jobs keep running.

A capability is a permission beyond the sandbox that a rule grants its
jobs, such as access to a device or a secret; a job that needs one runs
only on a worker that offers it. The worker registers with the names of
the [capabilities](../rules/writing-rules.md#capabilities) it offers
besides network: `kvm` if `/dev/kvm` exists and its user can read and write it,
`device.<name>` for each entry of `devices`, and `secret.<name>` for each
`JOLT_SECRET_<NAME>` of its environment and each file of `secrets_dir`;
never a secret's value. A secrets directory or file that others than its
owner can read or write stops it, saying to run `chmod 700` or `chmod 600`
(on Windows, one whose ACL grants others access, naming them and saying to
run `icacls <path> /inheritance:r /grant:r <owner>:F`).

With a store at `/nix/store` and `nix-store` on `PATH` it has Nix: it takes
the jobs of builds that export a Nix environment (builds of a workspace
whose `jolt.workspace` names a Nix shell), realises their store paths
from `nix_caches` (which replace the substituters of the Nix configuration;
those of the Nix configuration without it), and keeps them rooted in
`<cache_dir>/worker/nix-roots` up to `nix_store_size` (default: 10% of the
file system of `/nix/store`, at most 100 GiB), least recently used first out
(see [Running workers](../cluster-by-hand/workers.md#nix)).

The first SIGTERM or SIGINT makes it take no new jobs, let its running jobs
finish and upload their artifacts, deregister and exit with 0. A second one
stops its running jobs at once: they publish nothing, return to ready on
the scheduler, and it exits with 1.

## jolt token

```text
jolt token create --role developer|ci|worker [--config <file>]
jolt token import --role developer|ci|worker [--config <file>] [--if-absent] [--file <file>] [< token]
jolt token list [--config <file>]
jolt token revoke <id> [--config <file>]
```

A token is the credential that a client or a worker presents to the shared
cache and the scheduler. Each token has a role, which says what it may do:

| Role | On the shared cache | On the scheduler |
| --- | --- | --- |
| `developer` | read | submit builds |
| `ci` | read and write | submit builds |
| `worker` | read and write | register workers |
| `inspect` | nothing | only list the cluster with `jolt cluster ls` |

A server keeps the tokens it accepts in its token store. `jolt token`
manages the token store that a server configuration file names, on the
server's host: `--config`, or `/etc/jolt/scheduler.conf` if it exists, and
`/etc/jolt/cache.conf` otherwise. [Tokens](../cluster-by-hand/index.md#tokens)
walks through creating a token and making it valid on both servers. A cluster made with
[`jolt cluster init`](#jolt-cluster) enrolls machines with join strings
instead, and has `jolt cluster tokens` and `jolt cluster revoke` for their
tokens.

- `create` prints the new token once, on stdout.
- `import` reads an existing token from stdin, or from the file of
  `--file`, so that one token can be valid on both servers. With
  `--if-absent`, a token the store already holds with the role isn't an
  error and changes nothing (a revoked one stays revoked, with a warning).
  The servers' pods of [Jolt's Helm chart](../deploy.md) import their
  tokens this way at every start.
- `list` shows each token's id, role, machine (that of
  `jolt cluster join`), creation time and last use, never the token.
- `revoke` takes effect on the server's next request, without a restart.

Inspect tokens come only from the inspect join string of
`jolt cluster init`: `create` and `import` refuse `--role inspect`.

## jolt cluster

```text
jolt cluster init [--dir <dir>] [--advertise-addr <addr>] [--scheduler-port <port>] [--cache-port <port>]
jolt cluster serve [--dir <dir>]
jolt cluster join [--name <machine>] [--config <worker.conf>] [--force] < join-string
jolt cluster join-string developer|ci|worker|inspect [--rotate] [--dir <dir>]
jolt cluster tokens [--dir <dir>]
jolt cluster revoke <id> [--dir <dir>]
jolt cluster ls
```

Sets up a build cluster, a scheduler and a shared cache with their
certificates and tokens, on one machine, and enrolls other machines in it
(see [Setting up a cluster](../cluster.md)). The cluster's machine runs
`init` once and `serve` after that. Every other machine, a developer's, a
CI agent or a worker, runs `join` with a join string: a credential
starting `jolt_join_` that names the cluster's servers, pins its CA and
lets the machine obtain a token of one role.

**`init`** creates a cluster in `--dir` (default `/var/lib/jolt/cluster`
for root and for a user who can write it, `~/.local/state/jolt/cluster`, or
`$XDG_STATE_HOME/jolt/cluster`, for any other user; the same for the other
commands that take `--dir`): a CA, a server certificate for the advertise
address and the host name, the servers' configuration, token stores and a
join secret per role. It prints a join string per role, each on the line
after its role's name, and then serves as `serve` does.

- Without `--advertise-addr` it advertises the machine's one address that
  isn't loopback or link-local, and exits with 2 naming them when there
  are none or several.
- On a directory that already holds a cluster it exits with 1, saying to
  use `serve`, unless `--advertise-addr` is a new address or
  `--scheduler-port` or `--cache-port` a new port. A new address reissues
  the server certificate, with a new key; a new port is written to
  `scheduler.conf` or `cache.conf`; options not given keep the cluster's
  values, and the rest is kept.

**`serve`** runs the scheduler (port 9091) and the shared cache (port
9090) of the cluster in `--dir` in one process, with log lines prefixed
`scheduler:`, `cache:` or `cluster:`, and a `ready at` line once both
listen. It renews the server certificate when fewer than 30 days of it
remain. The first SIGTERM or SIGINT stops both gracefully, the second at
once (exit code 1). `init` and `serve` are Linux only (exit code 2
elsewhere).

**`join`** reads a join string from standard input. It is never an
argument: one given as an argument is a usage error, exit code 2, and
isn't repeated. `join` then:

1. checks that the scheduler's certificate chain ends at the CA the join
   string pins and is for its host;
2. enrolls the machine;
3. for the roles developer, ci and inspect, writes the machine's token
   file, `ca.pem` and `client.conf`. For the role worker, it writes
   `worker.conf` with `ca.pem` and `token` beside it (`--config`, default
   `/etc/jolt/worker.conf` for root and for a user who can write it,
   `~/.config/jolt/worker/worker.conf` for any other user) and then runs
   the worker.

It refuses, before connecting, to replace a token file, a `client.conf`
naming a cache or a scheduler, or a `worker.conf`, unless `--force` is
given.

**`join-string`** prints a role's join string; `--rotate` replaces its
secret first, so that the old string stops working (tokens already
enrolled stay valid).

**`tokens`** lists the enrolled tokens with their id, role, machine,
creation and last use; **`revoke`** revokes one on both servers.

**`ls`**, on a machine joined with the inspect join string, asks the
scheduler of `client.conf`, verified against its `ca`, with your token
(`JOLT_TOKEN` or the token file), for the cluster's servers, workers and
clients. Any token but an inspect one is refused, naming its role. It
exits with 1 when the scheduler can't be reached, naming its url, or
wasn't set up with `jolt cluster init`.

A join string is `jolt_join_` and unpadded base64url of: a format version
byte (1), a role byte (0 developer, 1 ci, 2 worker, 3 inspect), the scheduler's and the
shared cache's urls, each after its length as an unsigned LEB128 varint,
the SHA-256 of the CA certificate's DER (32 bytes), and the join secret (32
bytes).

## jolt login

```text
jolt login < token
```

Stores the token you were given for a shared cache or a cluster, so that
`jolt build` can present it. A machine that joined with
[`jolt cluster join`](#jolt-cluster) has its token already. `jolt login`
reads a token from stdin, without echoing it on a terminal, and writes it
to the token file, which only you can read and write (mode 0600):
`~/.config/jolt/token` on Linux and macOS (`$XDG_CONFIG_HOME/jolt/token` if
set), `%APPDATA%\jolt\token` on Windows. A token is never accepted as an
argument. The client uses `JOLT_TOKEN` instead of the file when it is set,
which suits CI. A token file that others can read or write is refused, with
an error saying to run `chmod 600` on it; on Windows, a token file whose ACL
grants any access to a user or group other than its owner, SYSTEM and the
Administrators group, with an error naming that user or group and saying
to remove the entry with `icacls`. `jolt login` writes it with an ACL of
those three alone.

## Files Jolt writes

`.jolt` is the output directory at the workspace root. The other paths
are per user.

| Path | Holds |
| --- | --- |
| `.jolt/out/<config>/<task>/<artifact>/` | The requested named artifacts of the last build. |
| `.jolt/log/<id>/jolt.log` | Everything the build printed, at the debug level. `<id>` is the start time in UTC, `YYYYMMDDTHHMMSSZ`. |
| `.jolt/log/<id>/<config>/<task>/<kind>-<output>.log` | The complete output of each job that ran; `<task>` names the task instance as in `.jolt/out`, so `lib` and `lib:debug=true` have their own directories (`lib/`, `lib+debug=true/`). |
| `.jolt/log/latest` | The `<id>` of the newest build. The 10 newest are kept. |
| `.jolt/compdb/<config>/<task>/` | What the entries of the last `jolt generate compdb`'s database name outside the workspace. |
| `compile_commands.json` | The database `jolt generate compdb` writes, at the workspace root unless `-o` names another file. |
| `~/.cache/jolt` (Linux, or `$XDG_CACHE_HOME/jolt`), `~/Library/Caches/jolt` (macOS), `%LOCALAPPDATA%\jolt` (Windows) | The local cache. |
| `~/.config/jolt/token` (Linux and macOS, or `$XDG_CONFIG_HOME/jolt/token`), `%APPDATA%\jolt\token` (Windows) | The token `jolt login` stores, mode 0600. |
| `~/.config/jolt/client.conf` (Linux and macOS, or `$XDG_CONFIG_HOME/jolt/client.conf`), `%APPDATA%\jolt\client.conf` (Windows) | Read, never written: your own scheduler, shared cache and `ca` for every workspace; see [client.conf](workspace.md#clientconf-your-own-cluster). |
