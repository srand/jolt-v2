# Architecture principles and constraints

## Hard constraints

- **C++ on go++** (ADR-0001). Jolt is written in C++26 on top of the go++ framework
  (`~/git/go++`), and uses its runtime, concurrency and standard library.
- **Built with GCC 16** (ADR-0001). Jolt itself is compiled with GCC 16 for every target,
  because go++ depends on its static reflection (P2996). Clang and MSVC are not
  required to compile Jolt.
- **Platforms per component.**

  | Component | OS | Architecture |
  | --- | --- | --- |
  | Client | Linux, macOS, Windows | amd64, arm64 |
  | Worker | Linux, macOS, Windows | amd64, arm64 |
  | Scheduler | Linux, run as Jolt's container (DIST-009), with Jolt's Helm chart (DIST-010) or with `jolt cluster serve` (DIST-008) | amd64, arm64 |
  | Shared cache | Linux, run as Jolt's container (DIST-009), with Jolt's Helm chart (DIST-010) or with `jolt cluster serve` (DIST-008) | amd64, arm64 |

  A worker must run on the OS of the toolchain a job needs (for example msvc
  jobs on Windows).
- **Toolchains driven.** Builtin rules drive gcc, clang and msvc, using the
  toolchains installed on the machine that runs the job.
- **go++ backends are an external dependency** (ADR-0003). go++ is currently Linux x86-64
  only. The macOS and Windows backends (and arm64 support) that the client and
  workers need are built in the go++ project. Do not add platform shims in
  Jolt to work around a missing go++ backend.
- **OS access only through go++, nothing that blocks a thread** (ADR-0021).
  Code in `src/` and `tests/` doesn't use `std::filesystem`,
  `<fstream>`, iostreams or stdio on files, `std::thread` or the standard
  library's blocking synchronization, or direct POSIX and libc calls on
  files, processes, signals, sockets or devices; it uses go++'s `os`,
  `path/filepath`, `os/exec`, `syscall`, `net`, `sync` and `time`. What go++
  lacks is added to go++ (Go's API where Go has one), never worked around in
  Jolt. The sandbox's process setup goes through go++ too. Existing code is
  migrated area by area; a build check enforces the rule against a shrinking
  list of files not yet migrated.
- **Built by legacy Jolt** (ADR-0002). Jolt is built from source with legacy Jolt, through
  `build.jolt` at the repository root, which fetches go++'s dependencies;
  it runs in the Nix shell of `shell.nix` and compiles with its GCC 16
  (ADR-0015), targeting musl, and links the jolt binary fully statically
  (ADR-0016). CMake builds of go++ and Jolt exist beside it for those who
  have neither Jolt (ADR-0026); they are part of no gate. Do not add Meson
  or another build system.

- **License: GPLv3** (ADR-0013), with the text in LICENSE. Every dependency
  must be GPLv3-compatible. Keep the notices of third-party code: the BSD
  notices of any Go sources that are ported, and the Apache-2.0 notices of
  go++'s x/grpc.
  <!-- OPEN: go++ has no license file; confirm its license is compatible with
  GPLv3. -->

## Preferences

- **The command line is go++'s cmd (cobra) over pflag** (ADR-0011). Every
  `jolt` command is part of one command tree.
- **go++ first.** Use go++ packages (net/http with HTTP/2 and TLS,
  encoding/json and binary, x/yaml (ADR-0023), crypto, archive,
  compress, ...) before anything
  else. Adding any other third-party library requires an accepted ADR.

- **Wire protocol: gRPC on go++** (ADR-0010). All traffic between the
  client, scheduler, workers and shared cache is gRPC over TLS, implemented
  as go++ `x/` ports of grpc-go and protobuf-go. Services are defined by
  `.proto` files in `contracts/`.

- **Builtin rules compose within one task** (DSL-008 rule on builtin
  rules). A builtin rule provides what its jobs produce as result fields named
  like its artifact's fields, and its path params accept a file or directory
  an earlier use line of the same task produces, so that fetching, patching
  and building fit in one task. New builtin rules follow this; one that
  doesn't is a defect.

## Quality attributes

### Scale

Jolt must handle, with the performance of O1 and O2 in vision.md:

- **Workspace:** 10,000 recipes and 100,000 jobs in one build.
- **Cluster:** 200 workers and 50 concurrent builds.
- **Scheduler:** dispatching 5,000 jobs per second.
- **Shared cache:** 10 TB of storage, and single artifacts up to 10 GB.

### Local resource use

On Linux, macOS and Windows, for developer machines and workers alike:

- **CPU.** By default, the CPU limit of a machine is its number of logical
  CPUs, counted across all Jolt builds and workers on that machine, not per
  build. A job that executes commands takes as many CPUs as it declares
  (1 by default, DSL-014). Jobs that only parse, instantiate, look up or fetch
  don't count toward it (ENGINE-005). The limit is configurable, and every
  process on the machine counts it in one fixed place and agrees on its value
  (ENGINE-005).
- **Memory.** When available memory falls below a configured threshold, no
  new job that executes commands starts on that machine until it recovers.
  Running jobs are never killed for this. The default threshold is 10% of
  the machine's total RAM. Jobs that declare memory (DSL-014) also reserve
  it: they start only when the declared memory of running jobs fits within
  total RAM minus the threshold (ENGINE-005).

### Resilience

Defaults below are configurable. Those the scheduler applies (how long it
keeps a disconnected client's build, when a worker is lost, and how often a
job may return to `ready`) are set for the whole cluster in the scheduler's
configuration file (DIST-004). Builds must survive flaky networks and a
redeploy of the scheduler.

- **Client resubmits.** If the scheduler is unreachable, or no longer knows
  the build because it restarted, the client submits the build again: up to 8
  attempts, waiting 1, 4, 10, 15, 20, 25, 35 and 40 s (about 150 s in total,
  as in legacy Jolt). A successful attempt resets the count. After the last
  attempt fails, the client exits non-zero with an error saying the scheduler
  is unreachable. A resubmitted build doesn't redo finished work, because those
  artifacts are already in the shared cache.
- **Client reattaches.** If the scheduler is still running and only the
  connection dropped, the client reattaches to the same build instead of
  resubmitting it. The scheduler keeps a disconnected client's build for 180 s
  and then stops it as a first interrupt would: its running jobs finish and
  publish, and the rest are cancelled (DIST-004).
- **Workers reconnect.** Workers reconnect with the same backoff. A
  disconnected worker keeps running its jobs and reports their results when it
  reconnects. The scheduler treats a worker as lost after 60 s without
  contact, and returns the jobs it was running to `ready`. A late result for a
  job that was reassigned is ignored; CACHE-INV-003 makes a duplicate upload
  harmless.
- **Shared cache outage doesn't fail builds.** If the shared cache is
  unreachable, lookups count as misses, nothing is uploaded, the client prints
  one warning, and the build continues.
- **Single instances.** The scheduler and shared cache run as single
  instances, with no uptime target in the first release.

## Trust boundaries and sensitive data

- **Encrypted and authenticated everywhere** (SEC-INV-001). Every connection
  between the client, scheduler, workers and cache uses TLS, and no
  configuration allows clear text. Clients and workers authenticate with
  tokens.
- **Cache write permission is per token.** Each token carries either read or
  read+write access to the shared cache. By default, developer clients get
  read-only tokens, and workers and CI clients get read+write. A client
  without write access publishes the artifacts it builds only to its local
  cache. Reason: the machine that builds an artifact also computes its
  fingerprint, so the shared cache can't detect a false one, and one bad
  machine with write access could poison everyone's builds.
- **Operator-issued tokens.** The cluster operator creates tokens with a
  server-side command (for example `jolt token create --role
  developer|ci|worker`). A token is a random secret shown once; the scheduler
  and cache each keep their own store of token hashes, and a token is
  imported on the other server to be valid on both (SEC-001). On a
  cluster set up with `jolt cluster init`, the operator can instead hand out
  a role's join string, with which a machine enrolls for a token of its own,
  valid on both servers and revocable alone (DIST-008, SEC-001). Tokens can be listed and revoked, and a
  revoked token is refused on its next request. Tokens don't expire in the
  first release. The role sets the token's cache permission (developer: read;
  ci and worker: read+write), and only worker tokens may register a worker.
- **Workers vouch for fingerprints** (CACHE-INV-004, ADR-0006). Jobs from any client,
  including developers with read-only tokens, run on workers that can write to
  the shared cache. So a worker never trusts the fingerprint the client sent:
  it recomputes it from what it staged and publishes only under that. A
  mismatch fails the job, with an error naming the influences that differ.
  Inside the sandbox, a job may run arbitrary commands; the sandbox's
  no-network rule limits the damage.
- **Tokens are credentials.** They never appear in logs, error messages,
  fingerprints or artifacts. Clients and workers keep them in a config file
  readable only by the owning user (mode 0600 on Linux and macOS, an
  owner-only ACL on Windows), or in an environment variable for CI.
- **Source and artifacts are confidential to the cluster.** Only
  authenticated tokens can read them. Any token with read access can read
  everything; there is no per-project access control in the first release.
- **Jobs never run unsandboxed** (ADR-0008). There is no option to turn the
  sandbox off; if it can't be set up, the job fails, and a worker that can't
  set it up refuses to register. Linux enforces SANDBOX-001 to SANDBOX-003 in
  full. macOS and Windows have a partial sandbox with documented platform
  exceptions, and their artifacts are published to the shared cache like any
  other, accepting the weaker hermeticity there.
- **Secrets only from the machine, never in fingerprints.** A job receives a
  secret only when its rule grants it with caps.secret.<name> (SANDBOX-007),
  and a download Jolt performs only the credential the machine's
  configuration maps to its host (DOWNLOAD-003). Values come from the machine
  that runs the job, never from a recipe, and never become influences,
  artifacts Jolt writes or log lines. The client doesn't forward its other
  environment variables into jobs, except those a recipe declares, and
  declared variables are influences that become part of the fingerprint.
