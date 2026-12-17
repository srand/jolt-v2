# Domain model

## Entities

| Entity | What it is |
| --- | --- |
| Workspace | A directory tree, marked by a `jolt.workspace` file at its root, that holds the recipes of one build. Recipe discovery starts at its root and stops at its boundary. Run from a subdirectory, the client walks up to the nearest `jolt.workspace`. Task names are unique within a workspace, and shared settings (such as the cache and scheduler addresses) live there. Every build belongs to exactly one workspace. |
| Recipe | A file named exactly `jolt.build` in the workspace, at most one per directory. Recipe discovery finds every `jolt.build` under the workspace root. |
| Task | A named unit of work defined in a recipe, which can take parameters. Grouping tasks (for example into projects) is a DSL construct, not an entity. |
| Task instance | A task with all of its parameters bound. This is what gets built and cached. |
| Job | The unit of scheduling and execution. A job may produce artifacts, create new jobs, or both: parse a recipe, instantiate a task, look up an artifact, compile a file, and so on. Only some jobs produce artifacts; a job whose result is only new jobs has none. |
| Fingerprint | The hash of everything that influences a job's result. |
| Artifact | The cached output of a job, keyed by its fingerprint. |
| Build | One `jolt build` invocation: the root jobs it asked for and every job they created. |
| Worker | A machine or process that runs jobs. It has an OS, an architecture and toolchains. |
| Toolchain | An installed compiler suite (gcc, clang or msvc) with an identity: its kind, its version, the hashes of its programs and runtime files, and the contents of its default include directories and sysroot (IDENT-001). |

<!-- OPEN: owners and key attributes of each entity. -->

## Lifecycles

### Job

| State | Meaning |
| --- | --- |
| `pending` | Waiting for the jobs it depends on. |
| `ready` | Every dependency succeeded; the job can be scheduled. |
| `staging` | Assigned to one worker (or the local executor), which is preparing the job's sandbox and fetching its inputs and dependency artifacts. No command of the job has started. |
| `running` | Executing on the worker it was assigned to. |
| `succeeded` | Done. Any artifact is published and any new jobs it created are added to the build. |
| `failed` | Its command failed, or it broke a sandbox rule. |
| `cancelled` | The build was stopped, or a job it depends on failed or was cancelled. |

Transitions:

- `pending` → `ready` → `staging` → `running` → `succeeded` | `failed`
- `staging` → `ready` when staging fails because of infrastructure (an
  artifact can't be fetched, or the worker is lost). The job can then be
  assigned again; this is not a job failure.
- `running` → `ready` when the scheduler declares the job's worker lost (see
  Resilience in `../architecture/principles.md`). A late result from the lost
  worker is ignored.
- `running` → `ready` when the job's command succeeded on a worker that then
  can't upload its artifact to the shared cache (DIST-001).
- `pending` | `ready` | `staging` | `running` → `cancelled`
- `succeeded`, `failed` and `cancelled` are final.

Time spent in `ready`, `staging` and `running` is measured separately.

A job may return to `ready` at most 3 times (configurable, for the cluster in
the scheduler's configuration file); the next infrastructure failure fails it
(ENGINE-003).

### Build

A build ends when no job in it is `staging` or `running` and no job can
become `ready`. It ends as **succeeded** if every job succeeded, and as
**failed** otherwise. A failed build reports every job that failed.

When a job fails, by default the build stops scheduling:

- Jobs that are `running` are allowed to finish. If one succeeds, its artifact
  is published to the cache.
- Jobs that are `staging`, `ready` or `pending` are cancelled.
- Jobs created by a job that finishes after the failure are added as
  `cancelled` and never scheduled.

With the keep-going option (for example `--keep-going`), the build instead
keeps scheduling every job that doesn't depend on a failed job. Jobs that
depend on a failed job are cancelled.

### Cache hits

A cache hit is not a job state. Looking up an artifact is a job of its own. A
lookup that hits creates a job that fetches the artifact to the client, or no
job if the artifact isn't needed locally, instead of a job that executes the
task. Fetching dependency artifacts onto a worker belongs to `staging`, not to
separate jobs.

### Artifact

An artifact is published once and never replaced (CACHE-INV-003). Eviction is
the only way it leaves a cache:

- The local cache and the shared cache each have a configured size limit.
  When a cache is over its limit, it evicts the least recently used artifacts
  first.
- There is no expiry by age, no manual deletion, and no pinning in the first
  release.
- After an eviction, a later build misses and rebuilds.

**Holds.** A build protects the artifacts it is counting on:

- When a lookup job hits, the build takes a hold on that artifact in that
  cache.
- In a remote build, when a job that ran on a worker, or on the client for
  the cluster, succeeds, the build takes a hold on the artifact uploaded to
  the shared cache (DIST-001), so that jobs on other workers and the client
  can still fetch it later in the build.
- The workspace objects a remote build pushed, found or fetched in the
  shared cache's object store are protected the same way while the build
  renews its holds (DIST-001).
- A held artifact is never evicted.
- The hold is released once every job in the build that needs the artifact
  has downloaded or used it, or when the build ends, whichever comes first.
- A hold expires if the build stops renewing it, for example after a client or
  scheduler crash.
- If holds alone keep a cache above its size limit, the cache goes over the
  limit temporarily instead of evicting a held artifact.

A build renews its holds every 30 s, and a hold that hasn't been renewed for
5 minutes expires (configurable defaults). The client renews them, under its
build id (contracts/cache.proto), for the whole build, including in a remote
build; workers use the build's id in their calls to the shared cache and
renew nothing. The expiry is longer than the
client's resubmit window (about 150 s), and a resubmitted build keeps its
build id, so a build that is resubmitted after a scheduler redeploy keeps its
holds.

## Invariants

Rules that must always hold, across every feature, live in
[`invariants.yaml`](invariants.yaml), not in this file. Add an invariant there
when a rule spans more than one requirement or scenario; otherwise keep it in
the requirement's `rules`.
