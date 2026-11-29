# Remote builds

`jolt build --remote` runs the jobs that execute on a build cluster: one
scheduler, `jolt scheduler`, and the workers registered with it. The client
keeps doing what it does in a local build, discovering and parsing recipes,
instantiating tasks and looking up artifacts, and sends each job that has to
run to the scheduler as soon as its lookup misses. The first job can reach
a worker while the client is still discovering the rest of the build.

Artifacts move only through [the shared cache](shared-cache.md): workers
fetch the inputs and dependency artifacts of their jobs from it and upload
the artifacts they build to it, and the client fetches the artifacts you
asked for from it.

## Setting it up

`jolt.workspace` names both servers, and the certificate of your CA if they
use one:

```text
workspace {
  ca = "certs/company-ca.pem"
  cache     { url = "https://cache.example:9090" }
  scheduler { url = "https://sched.example:9091" }
}
```

Your token must be valid on both servers; the operator imports it on the
second one with `jolt token import`. Store it once with `jolt login`, or set
`JOLT_TOKEN`.

```sh
jolt build --remote app
jolt build --remote --priority 5 app   # CI: a ci token allows up to 10
```

## What happens

- **Lookups use the shared cache only.** An artifact that only your local
  cache holds counts as a miss and is built on the cluster, so that workers
  can get it.
- **Only what jobs need is uploaded.** Each job sent to the cluster has an
  input tree of the workspace files it declares. The client pushes the files
  and directories of those trees that the shared cache doesn't hold yet, and
  nothing else of the workspace. After an edit, only the edited files and
  the directories above them are pushed again. Any token may push, also a
  developer's read-only one.
- **Toolchains come from the workers.** For each configuration in
  `jolt.workspace`, the scheduler picks the toolchain identity most of its
  workers report, of the version of the configuration's
  [toolchain definition](guide/configurations.md#named-toolchains) if it
  sets one, and the client fingerprints jobs with it. A job no worker
  can run fails after the scheduler's no-worker wait (60 s by default) with
  an error naming the platform and toolchain.
- **Output looks the same.** A worker's job line and output appear as for a
  local job, with the worker's paths replaced by your workspace's.
- **Failures** follow the same policy as a local build: by default the
  build stops scheduling when a job fails, and `--keep-going` keeps building
  what doesn't depend on it.
- **Jobs that create jobs** from an artifact, such as `cmake.import`, run on
  your machine with the artifact fetched from the shared cache.
- **A task with `local = true`** keeps all its jobs on your machine, such as
  a push that needs your registry credentials; they are never sent to the
  scheduler. Its dependencies' jobs still run on the cluster, and their
  artifacts are fetched from the shared cache. Its jobs use your machine's
  own toolchain, as in a local build. A cluster job that reads a local
  job's artifact waits until it is uploaded to the shared cache, and fails,
  naming the local job, the artifact and why, if the upload fails, as with
  a developer's read-only token. `local` is not part of any
  fingerprint, so the jobs hit the same cache entries either way. See
  [Jobs that run on your machine](language/tasks.md#jobs-that-run-on-your-machine-local).

## Building in a Nix shell

When you run `jolt build` inside `nix-shell` or `nix develop` (the shell sets
`IN_NIX_SHELL`), the build has a *Nix environment*: the shell's variables
and the closure of the store paths they name, as `nix-store --query
--requisites` reports it. There is nothing to configure.

- **`nix-store` must work.** If `IN_NIX_SHELL` is set but `nix-store` isn't
  on your `PATH`, or fails to report the closure, the build fails before it
  starts, local or remote, with exit code 2 and an error naming
  `nix-store` and why: `wasn't found on PATH`, or its exit status and the
  first line of its output, such as `exited with status 1: error: cannot
  connect to socket ...`. Jolt never falls back to a build without the Nix
  environment, whose fingerprints would differ.

- **Programs and libraries from the shell are identified by store path.** A
  host program such as `cmake`, a system program such as `/bin/sh`, or a
  system library whose file, after its symbolic links are followed, lies in
  a store path of the closure is identified by that store path's name and
  its path in it, such as `9w3fk2-cmake-3.30.5/bin/cmake`, instead of a hash
  of its contents. This holds for local builds too, so a job has the same
  fingerprint locally and on the cluster. Anything outside the closure is
  still identified by its contents.
- **The shell's gcc or clang is a Nix toolchain.** Its identity comes from
  the shell (its version, store paths and `NIX_*` variables), and with
  `--remote` the client computes it; the scheduler doesn't choose one. Each
  job of such a toolchain says so in its description (`nix_toolchain`): the
  scheduler sends it to any worker with Nix, whatever toolchains the
  workers offer, and the worker takes the toolchain from the environment,
  not from its own. Every other job still needs a worker that reports the
  toolchain identity the scheduler chose.
- **With `--remote`, the environment goes with the build.** The client
  sends it once, and marks every job that needs it: a job whose toolchain is
  a Nix toolchain, or that uses something identified by store path. Only
  workers with Nix take those jobs. A worker realises the store paths it
  doesn't have from its Nix binary caches, once, and keeps them for later
  builds; it then finds your job's programs and libraries through the
  shell's `PATH`, `PKG_CONFIG_PATH` and `NIX_LDFLAGS`, not its own. It never
  starts a shell itself.
- **Your machine's platform only.** The closure is built for your machine,
  so a job of another execution platform that needs the environment fails
  at once, without being sent, with an error such as `the Nix environment
  can't be exported to linux/arm64`.
- **When no worker can prepare it,** because none has Nix or none can
  realise a store path from its binary caches, the job fails after the
  scheduler's no-worker wait (60 s by default), naming the platform, the
  Nix environment and the store path that couldn't be realised.

The variables exported are those that name a store path, Nix's own
(`NIX_*`, `IN_NIX_SHELL`), and `PATH` and `PKG_CONFIG_PATH`, without those the
sandbox sets itself (`HOME`, `TMPDIR`, `LANG` and the like).

Outside a Nix shell, and on Windows, a remote build works as before: your
machine's files identify host programs and system libraries, so jobs that
use them run only on workers whose files are the same.

## Losing the connection

If the connection to the scheduler drops, the client attaches to its build
again and receives what it missed; the scheduler keeps a disconnected
build for 180 s. If the scheduler restarted and no longer knows the build,
the client submits it again, with only the jobs that hadn't finished:
those that had are cache hits now. An unreachable scheduler is tried again
8 times, waiting 1, 4, 10, 15, 20, 25, 35 and 40 s; then the build fails.

## Errors before the build starts

`jolt build --remote` exits with code 2, without starting the build, when:

- `jolt.workspace` has no scheduler: `--remote needs a scheduler in
  jolt.workspace`, or no shared cache;
- no token is configured, or the token file can be read or written by
  others (run `chmod 600` on it);
- the scheduler refuses the build: a priority the token doesn't allow (the
  error names the priority and the most it allows), a scheduler of another
  fingerprint format version (the error names both), or a token it doesn't
  accept;
- the scheduler stays unreachable after every attempt.
