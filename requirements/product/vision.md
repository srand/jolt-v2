# Product vision

The product is named **Jolt**. "jopp" is a working name used only for this
repository until the rename. "Legacy Jolt" means the current Python
implementation.

## Problem

Teams that build large, multi-language codebases with legacy Jolt (C++ above all)
are held back by its design:

- Recipes are Python. Loading and evaluating them is slow and single-threaded
  on the client, and they can't be analyzed or hashed without running them.
- Only the work inside a task is distributed. Finding recipes, parsing them,
  building the graph and looking up artifacts all run serially on the client
  before the cluster gets anything.
- The dependency graph stops at task boundaries, so C++ compiles inside one
  task can't overlap with compiles in the tasks it depends on. Compiles wait
  for whole upstream tasks to finish.

The cost is wall-clock time on every build, for developers and in CI, even
when most results are already cached.

The new Jolt is a redesign of legacy Jolt: recipes in a
domain-specific language, and a build expressed as a stream of jobs that can
be distributed to a build cluster.

It is a successor that replaces legacy Jolt. It does not run legacy Jolt's
Python recipes and is not wire-compatible with legacy Jolt's scheduler,
workers or cache.

## Outcomes

<!-- OPEN: the reference workspace that O1 and O2 are measured on. -->

- **O1. Fully cached builds are fast.** On the reference workspace, a build
  where every artifact is already in the cache finishes in under N seconds end
  to end (recipe discovery, parsing, hashing and cache lookup), at least 10x
  faster than legacy Jolt on the same workspace.
  <!-- OPEN: value of N. -->
- **O2. The cluster starts early.** The cluster receives its first runnable
  job within M ms of `jolt build` starting, instead of after the client has
  built the full graph.
  <!-- OPEN: value of M. -->
- **O3. No barrier at task boundaries.** In a clean C++ build of a library and
  an application that uses it, the application's compiles begin before all of
  the library's compiles have finished.

## In scope

First release:

1. The `jolt` CLI (client), with at least `build`.
2. The recipe DSL: language, parser and evaluator for recipes. A recipe is a file named
   `jolt.build`; a workspace is marked by `jolt.workspace` at its root.
3. The job engine: every step of a build is a job, and jobs can create more
   jobs (discover recipes, parse them in parallel, instantiate tasks, hash, look
   up artifacts, execute, publish).
4. Local execution: jobs run on the developer's machine with no cluster.
5. Distributed execution: a scheduler and workers that receive the job stream.
6. Artifact cache: a local cache and a shared cache server.
7. Builtin rules for C/C++ with gcc, clang and msvc toolchains.
8. Transport security and authentication: TLS on every connection between the
   client, scheduler, workers and cache, with no way to run them in clear text,
   and token-based authentication of clients and workers.
9. Tasks that run arbitrary commands, such as code generation, running test
   binaries or packing archives, with outputs cached like any other artifact.
10. Sandboxed jobs, on Linux, macOS and Windows. A job can read only its
    declared inputs, the outputs of its dependencies and its toolchain; it can
    write only inside its own output directory; and it has no network access.
    A job that breaks one of these rules fails with an error naming the path
    or access it attempted, and never produces an artifact.
11. Toolchains and environment variables provided by tasks, such as an SDK
    kept in the workspace or built by a task (DSL-016), next to the
    toolchains installed on the machine.

## Out of scope

### Not planned

- **Porting go++ to macOS and Windows.** The client and workers must run on
  Linux, macOS and Windows, but the go++ backends they need are built in the
  go++ project. A missing backend is a blocker in go++; do not work around it
  with platform shims in Jolt.
- **Compatibility with legacy Jolt.** Jolt does not run legacy Jolt's Python
  recipes and is not wire-compatible with its scheduler, workers or cache.
  A machine that has both installed gets whichever `jolt` comes first on
  PATH; nothing works around that.

- **Bazel Remote Execution API (REAPI).** Jolt's scheduler, workers and cache
  do not speak REAPI and do not interoperate with REAPI clients or servers.
  REAPI's fixed action model can't express jobs that create jobs, nor Jolt's
  planned automatic provisioning of toolchains and dependencies, so this stays
  ruled out in later releases too.

### Later releases

These are intended, but out of scope for the first release. Each needs its
own requirements before it is built; do not build them on speculation.

- **Builtin rules beyond C/C++.** For example CMake, Meson, autotools, Rust,
  Go, Node.js, Python and containers.
- **A package library.** Prebuilt or buildable packages such as zlib, OpenSSL
  and LLVM.
- **Toolchain provisioning.** Fetching and pinning gcc and clang from
  upstream, and builtin recipes that build them. The first release uses
  toolchains installed on the machine, or provided by a task from files in
  the workspace (DSL-016).
- **Migration from legacy Jolt.** A converter from its Python recipes to the DSL,
  and a migration guide.
- **Single sign-on and per-build permissions.** OpenID Connect sign-on, and
  rules such as "only the owner can cancel a build".
- **Web UI or dashboard.** A view of builds, workers and the cache, as a
  separate client of the scheduler.
- **IDE integration.** For example generating `compile_commands.json`, or a
  language server for `jolt.build` files.
- **Test-specific features.** For example JUnit-style result reports and
  retries of flaky tests.
- **Deploy tasks.** Tasks with side effects outside the build (deploying,
  publishing releases). A cache hit would skip the side effect, so these need
  their own design.
- **Self-hosting.** Building Jolt with Jolt itself, once it can build go++.
  Until then, legacy Jolt builds it.
- **Secrets for jobs.** Passing signing keys, registry passwords and similar
  into jobs without putting them into fingerprints or artifacts.
- **Per-project access control.** Restricting which tokens can read which
  artifacts.
- **Network access for jobs, including influences.** A job declares
  `sandbox { network = true }` and may reach any host: for fetching files from
  a server, or probing something outside the build (a server's ETag, a git
  remote's revision, the current week), as legacy Jolt's influences do. Such
  a job is never looked up or published for reuse, and its dependents use the
  content hash of its output in place of its fingerprint, so they rebuild
  exactly when what it fetched or printed changes. On cloud workers it can
  reach metadata endpoints, so operators must firewall them or refuse network
  jobs. Needs changes to SANDBOX-001, ENGINE-004, IDENT and the DSL.
