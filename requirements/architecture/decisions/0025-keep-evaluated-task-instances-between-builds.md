# ADR-0025: Keep evaluated task instances between builds, valid while what their evaluation read is unchanged

- **Status:** accepted (2026-12-22)
- **Date:** 2026-12-22
- **Requirements:** ENGINE-002, ENGINE-004 (rule 10), ENGINE-019, IDENT-001, IDENT-002, IDENT-004 (draft), CACHE-001, DSL-008, DSL-009; vision.md O1; principles.md (Scale); ADR-0004, ADR-0019

## Context

**What O1 and Scale ask.** A build whose artifacts are all cached finishes
in under 5 seconds on the reference workspace (O1), and Jolt must keep that
with 10,000 recipes and 100,000 jobs in one build (principles.md, Scale).

**What a build does today.** Every build parses the recipes, evaluates every
task instance that the requests reach (ENGINE-002), declares its jobs, and
computes a fingerprint for every needed job (ENGINE-004, IDENT-001,
IDENT-002), also when no file has changed since the build before. Only two
things are kept between builds: the workspace index (ADR-0019), which gives
each file's content hash without reading it, and the local cache's artifacts
and include records.

**Measured** (2026-12-22, a workspace of 272 task instances, 9,917
directories and 6,928 compiles, 20 CPUs, every artifact in the local cache,
`jolt build` of its top task, after the fixes merged as e53798e3):

| Phase | Wall | CPU |
| --- | --- | --- |
| discover, parse | 0.3 s | 5.6 s |
| instantiate | 1.5 s | about 10 s |
| lookup | 0.5 to 0.7 s | about 5 s |
| stage of the one job that runs | 0.3 s | 0.3 s |

Instantiate is the largest. 157 of the 272 task instances require each
other and are evaluated twice (the implementation of ENGINE-019 evaluates
them in rounds until what each gives the others is the same twice); the
first round is under 30% of their time. The rest is one evaluation of each
task instance with everything it sees: a compile of a library there has
3,191 candidate headers, and each task instance builds its own lists of
them, and of where each dependency's files are staged, from those of the
task instances it requires. That work grows with the number of task
instances times the files below each, so 37 times the task instances
(10,000 recipes) doesn't fit in O1's 5 seconds on any number of CPUs that a
developer's machine has.

**What an evaluation reads.** The evaluator (dsl::EvaluateTask) is given
everything it reads through its arguments and its context, and records two
kinds of reads already: the configuration attributes it read
(`config_reads`) and each glob with its matches (`GlobRecord`). The others
are the task's definition and the rules, classes and presets it uses, which
come from parsed recipe files; its bound parameters; what it sees of the
task instances it requires (their named artifacts, DSL-009); host programs
and toolchains (kept with their own checks already: toolchain discovery, the
Nix shell of DIST-005); the functions that read files; the client's values
of its `env` list; and the options of the build (`--salt`, `-d`).

**Precedent.** DIST-005 rule 2 keeps the derivation path of a Nix shell with
what its evaluation depended on, as recorded while it ran, and uses it while
all of that is as it was. This decision is the same pattern for a task
instance.

## Decision

The client keeps the result of evaluating a task instance in the local
cache, with a record of everything the evaluation read, and a later build
uses the kept result instead of evaluating while every recorded read is as
it was.

- **What is kept, for one task instance:** what the rest of the build takes
  from its evaluation: its named artifacts and what it passes up, its
  declared jobs, and its errors and warnings. Lists that many jobs or task
  instances share (candidate headers, staged files) are kept once and
  referred to, not copied into each.
- **The record of reads:** the content hash of each recipe file that the
  definition, its rules, classes and presets came from; the bound
  parameters; the configuration attributes read, with their values; each
  glob with the hash of its matches; each file a function read, with its
  hash; the identity of each toolchain and host program used; the client's
  values of the `env` list; the build options that evaluation reads; and,
  for each task instance it requires, the hash of what that one gave it.
- **Validity goes bottom-up.** A task instance's kept result is valid if
  its own reads are as recorded and each task instance it requires gives
  what the record says, which is known once that one is valid or has been
  evaluated. Task instances that require each other (ENGINE-019) are valid
  or evaluated together.
- **Nothing else changes.** A valid kept result gives the same artifacts,
  jobs, fingerprints, errors and warnings as evaluating would: the same
  build, sooner. A build may load a kept result's jobs only when one of them
  is needed (ENGINE-004 rule 2).
- **One format per Jolt build.** A kept result written by another build of
  Jolt is ignored and replaced; there is no migration. Kept results are in
  the local cache only: never in the shared cache, never sent to a worker.
- **Escape hatch.** `jolt clean` removes them with the rest of the local
  cache, and one option of `jolt build` evaluates everything again, as
  `--probe-toolchains` does for toolchains.

The requirement that specifies this (which reads count, the option's name,
what `-vv` says about why a kept result wasn't used, limits on what is
kept) is written after this ADR is accepted. IDENT-004 (draft) then takes
the cheaper of its two keys: a task instance whose kept result is valid has
the same jobs as before, so its kept fingerprints need only the contents of
the files its jobs read.

## Alternatives considered

- **Do nothing more than constant-factor work.** Three such fixes (merged
  as e53798e3) took the time before the first command from 3.7 s to about
  2.6 s. Further ones were measured or estimated at 10% of instantiate
  each. They don't change how the cost grows.
- **Share transitive lists between task instances instead of copying them**
  (one node per task instance that refers to those it requires, as Bazel's
  depsets). Removes the cost in proportion to the files below each task
  instance, in every build, also the first. But every build still
  evaluates every task instance, about 40% of instantiate today; the "last
  one wins" order of list fields (DSL-009) has to be reproduced on the
  shared form; and the hash of a compile's candidate headers (IDENT-002
  rule 3) would have to be defined over it, which changes every compile's
  fingerprint. Worth doing later for first builds; not instead of this.
- **A server process that keeps the evaluated graph in memory**, as Bazel
  and Buck2 have, with a file watcher. The fastest for a build with nothing
  changed, and it would remove the scan of the workspace too. Jolt has no
  long-running client process: it would add a lifecycle (start, version
  mismatch, crash, memory held between builds), a protocol between the
  command and the server, and a second way for a build to be wrong. It can
  be added on top of this decision, whose record of reads is what such a
  server would watch.
- **A key computed before evaluating** (the hash of the recipe files,
  parameters and configuration), instead of a record of reads checked
  afterwards. Simpler to check, but globs and files read by functions are
  known only by evaluating, so the key would have to cover every file
  that could be read: any change in the task's directory would evaluate it
  again, and a read outside what the key covers would be a wrong hit.

## Consequences

- A build with nothing changed costs, for instantiate, the check of each
  task instance's reads: a handful of index lookups and hashes for each,
  not an evaluation. With IDENT-004, its lookups cost one check for each
  task instance too. What remains is discover and parse, which this
  decision doesn't touch.
- A change evaluates the task instances that read what changed, and those
  above them only if what the changed ones give them changed: editing a
  source file changes no task instance's evaluation at all, and adding a
  header changes the task instances that see it.
- **The risk is a read that isn't recorded**: the kept result would be used
  when evaluating would give something else, and the build would be wrong
  without an error. Everything the evaluator reads must go through
  recorded reads; a new builtin function that reads something must record
  it. Mitigations: a test mode that evaluates every task instance whose
  kept result was valid and fails if the two differ, run over the test
  suite and in the gates; and the option that evaluates everything again.
- A serialized form of evaluation results has to be written, read and
  kept in step with the evaluator's data. One format per Jolt build keeps
  that from becoming a compatibility burden.
- The local cache grows by the kept results; they need a limit and eviction
  like its other entries (CACHE-001).
- The first build of a checkout, and a build after a change to a rules file
  that every task uses, are as slow as today.
- We would know this was wrong if the test mode found differences that
  can't be closed by recording a read, or if reading and checking the kept
  results of the reference workspace took more than a quarter of the time
  that evaluating does.
