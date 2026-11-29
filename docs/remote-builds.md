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
  workers report, and the client fingerprints jobs with it. A job no worker
  can run fails after the scheduler's no-worker wait (60 s by default) with
  an error naming the platform and toolchain.
- **Output looks the same.** A worker's job line and output appear as for a
  local job, with the worker's paths replaced by your workspace's.
- **Failures** follow the same policy as a local build: by default the
  build stops scheduling when a job fails, and `--keep-going` keeps building
  what doesn't depend on it.
- **Jobs that create jobs** from an artifact, such as `cmake.import`, run on
  your machine with the artifact fetched from the shared cache.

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
