# Remote builds

By default, `jolt build` runs every job of a build on your own machine. A
**remote build**, `jolt build --remote`, runs them on a **build cluster**
instead, so that a build can use many machines at once and your own
machine stays free.

A build cluster has three kinds of processes, all of them the same `jolt`
binary:

- one **scheduler**, `jolt scheduler`, which assigns jobs that are ready
  to run to workers;
- **workers**, `jolt worker`, which run the jobs. Each worker registers
  with the scheduler and says which OS, architecture and toolchains it
  has (see [Running workers](workers.md));
- one **shared cache**, `jolt cache serve`, which holds artifacts, the
  cached outputs of jobs (see [The shared cache](shared-cache.md)).

Your `jolt`, the **client**, keeps doing what it does in a local build:
discovering and parsing recipes, instantiating tasks and looking up
artifacts. It sends each job that has to run to the scheduler as soon as
its lookup misses. The first job can reach a worker while the client is
still discovering the rest of the build.

Artifacts move only through the shared cache: workers fetch the inputs and
dependency artifacts of their jobs from it and upload the artifacts they
build to it, and the client fetches the artifacts you asked for from it.

This page is for the person who builds with a cluster. It builds on
[Caching and fingerprints](caching.md), which explains fingerprints and
lookups. To set a cluster up, see [Setting up a cluster](cluster.md) for
the short way, or [The shared cache](shared-cache.md), the section below
and [Running workers](workers.md) for running each server yourself.

## Setting it up

### The servers

A remote build needs a running scheduler and shared cache, and at least
one worker. If your team already has a cluster, skip to
[the workspace](#the-workspace).

The scheduler is set up like the shared cache
([Running the server](shared-cache.md#running-the-server)): it runs on
Linux, needs a TLS certificate and key, and reads a configuration file,
`/etc/jolt/scheduler.conf`:

```text
scheduler {
  listen      = ":9091"
  certificate = "/etc/jolt/tls/sched.pem"
  key         = "/etc/jolt/tls/sched.key"
}
```

```sh
jolt scheduler
```

See [`jolt scheduler`](reference/cli.md#jolt-scheduler) for every setting.

The scheduler and the shared cache each have a token store of their own. A
token for remote builds must be valid on both servers, so the operator
creates it on one and imports it on the other with `jolt token import`:

```sh
jolt token create --role developer --config /etc/jolt/scheduler.conf > dev.token
jolt token import --role developer --config /etc/jolt/cache.conf < dev.token
```

A token's role decides what it may do: `developer` and `ci` tokens may
submit builds, and a `ci` token may also write to the shared cache and use
higher priorities (see [`jolt token`](reference/cli.md#jolt-token)).

### The workspace

`jolt.workspace` names both servers, and the certificate of your CA if they
use one:

```text
workspace {
  ca = "certs/company-ca.pem"
  cache     { url = "https://cache.example:9090" }
  scheduler { url = "https://sched.example:9091" }
}
```

`ca` is a PEM file, relative to the workspace root, with the CA that
issued the servers' certificates; it isn't needed when they come from a
public CA.

To use your own cluster instead, such as a test scheduler and shared cache,
in every checkout, write `ca`, `cache` and `scheduler` in your
[`client.conf`](reference/workspace.md#clientconf-your-own-cluster),
`~/.config/jolt/client.conf`; each one it sets replaces the workspace's.

### Your token

Your token must be valid on both servers; the operator imports it on the
second one with `jolt token import`, as above. Store it once with
`jolt login`, which reads it from standard input, or set the environment
variable `JOLT_TOKEN`, as CI does (see
[Giving the client its token](shared-cache.md#giving-the-client-its-token)).

### Running a remote build

```sh
jolt build --remote app
jolt build --remote --priority 5 app   # CI: a ci token allows up to 10
```

The first command builds the task `app` on the cluster. Its output looks
like a local build's, and the result is in `.jolt/out`, as after a local
build.

`--priority` ranks a build for the scheduler when builds compete for
workers: from -10 to 10, 0 by default. A developer token allows at most
0, a ci token 10, so that CI can go first.

## What happens

A remote build gives the same results as a local one: a job has the same
fingerprint either way. What differs is where things come from and where
they run.

### Lookups use the shared cache only

An artifact that only your local cache holds counts as a miss and is built
on the cluster, so that workers can get it.

### Only what jobs need is uploaded

Workers don't have your checkout. Each job sent to the cluster has an
input tree of the workspace files it declares. The client pushes the files
and directories of those trees that the shared cache doesn't hold yet, and
nothing else of the workspace. After an edit, only the edited files and
the directories above them are pushed again. Any token may push, also a
developer's read-only one.

### Toolchains come from the workers

A job's fingerprint includes the identity of its **toolchain**: the
compiler suite (or go or rust toolchain) with its version and files. In a
remote build the jobs run on workers, so the fingerprints must use the
workers' toolchains, not yours.

- **The scheduler picks the identity.** For each configuration in
  `jolt.workspace`, and for each kind of toolchain it names (its C/C++
  toolchain, its go toolchain and its rust toolchain), the scheduler picks
  the identity most of its workers report. If the configuration's
  [toolchain definition](guide/configurations.md#named-toolchains) sets a
  version, it picks among the toolchains of that version. The client
  fingerprints jobs with the identity the scheduler picked.
- **A job goes only to a worker that has all its toolchains.** Each job's
  description lists the identities of the toolchains it uses, in no
  particular order, and the scheduler gives it only to a worker that
  reports all of them. Some jobs use more than one:
    - a go job with cgo, or a rust job that links with the configuration's
      C/C++ toolchain, needs both;
    - a rust job that cross-compiles also needs the C/C++ toolchain of the
      configuration `host`, which links its build scripts. That is one of
      the same kind and version as `host`'s, chosen among the workers of
      the job's execution platform (the OS and architecture the job runs
      on), not of your machine's.
- **A job no worker can run fails.** It fails after the scheduler's
  no-worker wait (60 s by default) with an error naming the platform and
  toolchains.

### Your machine helps

A cluster can be busy. So that your build doesn't wait while your own
machine is idle, the client offers the scheduler the CPUs and memory it
has free (at most `-j`'s CPUs, and its free memory less 10% of the
machine's), and the toolchains it has that are the ones the scheduler
chose.

- The scheduler gives your machine a job only when no free worker can take
  it now: a job that would otherwise wait for a busy cluster, or that no
  worker can run at all. Such a job then doesn't fail after the no-worker
  wait. A free worker always comes first.
- The client runs the job in its own sandbox, as a local job.
- With a token that may write, it uploads the artifact to the shared cache
  under the same fingerprint a worker would give it.
- With a developer's read-only token the artifact stays in your local
  cache, and the jobs that read it run on your machine too.
- Your own toolchain is never what the scheduler chooses, and a job that
  uses a toolchain whose identity on your machine differs from the chosen
  one stays on the workers.

`--remote-only` (`-rr`) turns this off: every job waits for a worker. A
build that uses a jobserver (`--jobserver` or `make`'s) never takes
cluster jobs.

### Output looks the same

A worker's job line and output appear as for a local job, with the
worker's paths replaced by your workspace's.

### Failures

Failures follow the same policy as a local build: by default the build
stops scheduling when a job fails, and `--keep-going` keeps building what
doesn't depend on it.

A rule can set two fields on a job: `keep_going`, so that its failure
doesn't stop the `keep_going` and `after_failure` jobs of the same task
instance, and `after_failure`, so that the job runs after the jobs it
reads from have failed, such as a test rule's report merge; see
[keep_going and after_failure](reference/language.md#keep_going-and-after_failure).
The scheduler knows each job's `keep_going`, `after_failure` and task
instance, so both work on the cluster too:

- a failed `keep_going` job spares the `keep_going` and `after_failure`
  jobs of its task instance;
- an `after_failure` job runs on a worker after a failure. A failed job's
  outputs in session artifacts reach it from the part its worker uploaded
  to the shared cache, and its own outputs go only into session artifacts
  (see [Session artifacts](shared-cache.md#session-artifacts)).

### Jobs that create jobs

Some jobs create more jobs when they run: `cmake.import`, for example,
reads the `build.ninja` that CMake wrote and creates one job for each of
its build steps. Jobs that create jobs from an artifact run on your
machine, with the artifact fetched from the shared cache.

### A task with `local = true`

A task with `local = true` keeps all its jobs on your machine, such as a
push that needs your registry credentials; they are never sent to the
scheduler. See
[Jobs that run on your machine](language/tasks.md#jobs-that-run-on-your-machine-local).

- Its dependencies' jobs still run on the cluster, and their artifacts are
  fetched from the shared cache.
- Its jobs use your machine's own toolchain, as in a local build.
- A cluster job that reads a local job's artifact waits until it is
  uploaded to the shared cache. It fails, naming the local job, the
  artifact and why, if the upload fails, as it does with a developer's
  read-only token.
- `local` is not part of any fingerprint, so the jobs hit the same cache
  entries either way.

## Building in a Nix shell

Jobs use programs and libraries installed on the machine: the compiler,
host programs such as `cmake`, system libraries. For a job to give the
same result on your machine and on every worker, those must be the same
files everywhere. One way is to keep all the machines identical. The other
is [Nix](https://nixos.org): a `shell.nix` file pins every program and
library exactly, and Jolt can take them from there.

This section uses a few Nix words. A **store path** is one package's
directory under `/nix/store`. A **derivation** (a `.drv` file) is the
recipe Nix builds a store path from. To **realise** a store path is to
make it exist in a store, by downloading it from a **binary cache** (a
**substituter**) or by building its derivation. A **NAR** is Nix's archive
of one store path. The **closure** of some store paths is those paths and
everything they depend on.

When `jolt.workspace` names a Nix shell, the build has a *Nix environment*:

```
workspace {
  nix { shell = "shell.nix" }
}
```

The file is relative to the workspace root and must lie inside it.

### What the environment is

Jolt runs `nix-shell --pure shell.nix --run 'env -0'` and keeps the
variables it prints, without two groups:

- those `nix-shell --pure` keeps from your environment (`HOME`, `USER`,
  `LOGNAME`, `DISPLAY`, `TERM`, `IN_NIX_SHELL`,
  `NIX_SHELL_PRESERVE_PROMPT`, `TZ`, `PAGER`, `NIX_BUILD_SHELL`, `SHLVL`);
- those the sandbox sets itself (`HOME`, `TMPDIR`, `LANG` and the like).

The environment is those variables and the closure of the store paths they
name, as `nix-store --query --requisites` reports it.

It doesn't matter whether you run `jolt build` inside `nix-shell` or
`nix develop` or from a plain terminal: `IN_NIX_SHELL` no longer decides
anything, and without the setting the build has no Nix environment. Host
programs, system programs, system libraries and the toolchain resolve
through the environment's `PATH`, `PKG_CONFIG_PATH` and `NIX_*` variables,
on your machine as on a worker, so a local and a remote build of the same
commit use the same files.

### What Jolt caches of the shell

Starting a Nix shell takes seconds, which is too long to do on every
build. Jolt caches two things.

**The dump is cached.** Jolt keeps the variables in the local cache
directory (`nix-shells/` in it), under the derivation path
`nix-instantiate shell.nix` prints, and runs only `nix-instantiate` while
that path is the same. Editing the shell file or a file it imports, the
nixpkgs pin or the `shellHook` changes the path, and the next build runs
`nix-shell` again. A `shellHook` whose output depends on anything but the
derivation is dumped once per derivation path.

**On Linux, the evaluation is cached too.** Evaluating the shell
(`nix-instantiate`) takes seconds as well, so on Linux Jolt records what
the evaluation depended on, and skips it while none of that changed:

- *What is recorded.* While `nix-instantiate` runs, Jolt records every
  path outside `/nix/store`, `/proc`, `/sys` and `/dev` that it and the
  processes it starts open, examine, list or look for and don't find: the
  shell file and the files it imports, `nix.conf`, nixpkgs' `config.nix`
  and overlays, the channel links. What they create, write, remove or
  rename themselves, such as Nix's own caches in `~/.cache/nix`, isn't
  kept.
- *What is kept.* Jolt keeps the derivation path in `nix-derivations/`
  with:
    - the inode number, size and modification time of each of those files
      and of each directory whose entries they listed;
    - the inode number of each directory they only passed through or
      examined without listing it, such as the workspace root and your
      home directory, and that it is still a directory;
    - the absence of each path they didn't find;
    - the `nix-instantiate` your `PATH` finds;
    - your environment variables.
- *When it is used.* The next build runs neither `nix-instantiate` nor
  `nix-shell` while all of them are as they were and the derivation file
  is still in `/nix/store`. Any change, such as an edited file or a new
  `~/.config/nixpkgs/config.nix`, evaluates the shell again, but a new
  file in the workspace root or your home directory doesn't.
- *Variables that don't count.* Those that change with the terminal or
  login: `PWD`, `OLDPWD`, `SHLVL`, `_`, `DISPLAY`, `WAYLAND_DISPLAY`,
  `WINDOWID`, `GPG_TTY`, `DBUS_SESSION_BUS_ADDRESS`, `XDG_RUNTIME_DIR` and
  those starting with `TERM`, `SSH_` or `XDG_SESSION_`. Those `nix-shell`
  sets for each session: `NIX_BUILD_TOP`, `TMPDIR`, `TEMPDIR`, `TMP` and
  `TEMP`. And `INVOCATION_ID` and `JOURNAL_STREAM`, which systemd sets for
  each unit or scope.
- *One evaluation for each environment.* Builds from a plain terminal and
  from inside `nix-shell` have different environments, so Jolt keeps one
  evaluation for each and each reuses its own, up to 8 for each shell
  file; a ninth replaces the one used least recently.
- *What isn't noticed.* One of the variables that don't count, when the
  shell reads it with `builtins.getEnv`; a change inside a directory that
  was only passed through or examined (one that doesn't replace it); what
  a fetch without a fixed hash (`builtins.fetchTarball` or
  `builtins.fetchGit` without `sha256` or `rev`) would download now; and a
  change that leaves a file's inode number, size and modification time as
  they were. Run `jolt build --probe-toolchains` to evaluate the shell
  again regardless.
- *Where it doesn't apply.* Where Jolt can't record what `nix-instantiate`
  reads (no seccomp user notification, or Jolt itself runs in a sandboxed
  job), and on macOS and Windows, `nix-instantiate` runs on every build;
  the build's `jolt.log` in `.jolt/log/` says which.

### Nix must work

`nix-instantiate`, `nix-shell` and `nix-store` come from your `PATH` and
run with your environment. The build fails before it starts, local or
remote, with exit code 2, if:

- the shell file doesn't exist;
- one of the three programs isn't on your `PATH`;
- one of them fails (the shell can't be built, `nix-store` can't report
  the closure).

The error names the file or the program and why: `wasn't found on PATH`,
or its exit status and the first line of its output, such as `nix-shell
exited with status 1: error: undefined variable 'nonexistent'`. Jolt never
falls back to a build without the Nix environment, whose fingerprints
would differ.

### How the environment changes fingerprints

**Programs and libraries from the shell are identified by store path.** A
host program such as `cmake`, a system program such as `/bin/sh`, or a
system library whose file, after its symbolic links are followed, lies in
a store path of the closure is identified by that store path's name and
its path in it, such as `9w3fk2-cmake-3.30.5/bin/cmake`, instead of a hash
of its contents. This holds for local builds too, so a job has the same fingerprint locally
and on the cluster. Anything outside the closure is still identified by
its contents.

**The shell's gcc or clang is a Nix toolchain.** Its identity comes from
the shell (its version, store paths and `NIX_*` variables), and with
`--remote` the client computes it; the scheduler doesn't choose one. Each
job of such a toolchain says so in its description (`nix_toolchain`): the
scheduler sends it to any worker with Nix, whatever toolchains the workers
offer, and the worker takes the toolchain from the environment, not from
its own. Every other job still needs a worker that reports the toolchain
identity the scheduler chose.

### With `--remote`, the environment goes with the build

The client sends the environment once, and marks every job that needs it:
a job whose toolchain is a Nix toolchain, or that uses something
identified by store path. Only workers with Nix take those jobs.

A worker realises the store paths it doesn't have from the shared cache or
its Nix binary caches, once, and keeps them for later builds. It then
finds your job's programs and libraries through the shell's `PATH`,
`PKG_CONFIG_PATH` and `NIX_LDFLAGS`, not its own. It never starts a shell
itself. [Running workers](workers.md#nix) describes the worker's side.

### Store paths only your shell has

Most store paths of a shell come from a public binary cache, and a worker
downloads them from there. Some exist only on your machine, and those must
go with the build too.

A store path of the closure is *local* when neither the shared cache holds
it nor a substituter of your Nix configuration offers it (`nix config show
substituters`): typically one the shell builds itself, such as a toolchain
built from source or a `runCommand`.

Before it submits the build, the client finds the local ones: it asks the
shared cache which store paths it holds, then each substituter for the
rest (their `<hash>.narinfo` for `https://` and `file://` caches, `nix
path-info --store` for others), in parallel, and marks the local ones in
the exported closure. What it does with them depends on your token:

- **With a `ci` or `worker` token,** it uploads each local store path to
  the shared cache: its NAR, as `nix-store --dump` writes it, and a record
  of its NAR hash, size and references. Workers then import it from there.
  A store path the shared cache already holds isn't uploaded again, so a
  changed `shell.nix` uploads only the store paths it changed. A failed
  upload prints a warning, and the store path is exported with its
  derivation instead.
- **With a `developer` token,** which can't write to the shared cache, the
  client sends the derivations (`.drv` files) that produce the local store
  paths, with the closure of derivations they need. A worker builds each
  one with `nix-store --realise`, once, substituting their inputs from its
  own caches. A local store path whose derivation isn't in your store
  can't be exported: the client warns, and workers can't prepare the
  environment.

**Input sources count too.** A derivation's input sources are the store
paths it reads that no derivation builds, such as the one `src = ./tools`
in `shell.nix` becomes. One that neither the shared cache nor a
substituter has is local as well, though it isn't in the closure.

- With a `ci` or `worker` token, the client uploads it to the shared cache
  like a local store path, so that later builds, developer builds
  included, find it there.
- With a `developer` token, it pushes its NAR to the shared cache's object
  store under the build's id (any token may) and sends its record (name,
  NAR hash, size and references) with the build. A worker imports it,
  after checking the NAR against that record, before it builds a
  derivation that needs it. A NAR that doesn't match isn't imported, and
  the store path the derivation produces counts as one the worker can't
  realise.

**However large.** The derivations and input sources go in the build's
opening message when they fit there below the 16 MiB message limit.
Otherwise the client sends the opening without them and then sends them in
batches, each below 16 MiB, before its first job (and again if it has to
resubmit the build to a restarted scheduler). The scheduler passes them on
to a worker the same way, before the first job of the environment it gives
that worker. Only a single derivation larger than a message fails the
build before it starts.

Run `jolt build --remote -v` to see the lines `uploaded 3 local Nix store
paths of the build's Nix environment to the shared cache` and `uploaded 1
local input sources of the build's Nix environment's derivations to the
shared cache` (or, with a developer token, `pushed 1 local input sources
... to the object store`), and `-vv` for how many store paths were local
and how many batches the derivations took.

### Limits of an exported environment

- **Your machine's platform only.** The closure is built for your machine,
  so a job of another execution platform that needs the environment fails
  at once, without being sent, with an error such as `the Nix environment
  can't be exported to linux/arm64`.
- **When no worker can prepare it,** because none has Nix or none can
  realise a store path from its binary caches, the job fails after the
  scheduler's no-worker wait (60 s by default), naming the platform, the
  Nix environment and the store path that couldn't be realised.

### Without a Nix shell

Without `nix { shell = ... }`, and on Windows, a remote build works as
described under [What happens](#what-happens): your machine's files
identify host programs and system libraries, so jobs that use them run
only on workers whose files are the same.

## Losing the connection

A remote build survives a short loss of the scheduler:

- If the connection to the scheduler drops, the client attaches to its
  build again and receives what it missed. The scheduler keeps a
  disconnected build for 180 s.
- If the scheduler restarted and no longer knows the build, the client
  submits it again, with only the jobs that hadn't finished: those that
  had are cache hits now.
- An unreachable scheduler is tried again 8 times, waiting 1, 4, 10, 15,
  20, 25, 35 and 40 s; then the build fails.

## Errors before the build starts

`jolt build --remote` exits with code 2, without starting the build, when:

- neither `jolt.workspace` nor your `client.conf` names a scheduler:
  `--remote needs a scheduler in jolt.workspace`, or a shared cache;
- your `client.conf` holds a statement that isn't one of
  [its settings](reference/workspace.md#clientconf-your-own-cluster), a
  `url` that isn't `https://`, or a `ca` that doesn't exist or holds no PEM
  certificate;
- no token is configured, or the token file can be read or written by
  others (run `chmod 600` on it);
- the scheduler refuses the build: a priority the token doesn't allow (the
  error names the priority and the most it allows), a scheduler of another
  fingerprint format version (the error names both), or a token it doesn't
  accept;
- the scheduler stays unreachable after every attempt.

A scheduler of another fingerprint format version is one that runs a Jolt
release that computes fingerprints differently from your client's.
