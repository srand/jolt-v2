@DIST-005
Feature: Run remote jobs with the build's host programs, system libraries and Nix environment
  As a developer or CI pipeline whose recipes use host programs, system libraries or a Nix shell
  I want those jobs to run on the cluster with identities the workers reproduce
  So that remote builds don't fail with fingerprint mismatches and still share cache hits

  DRAFT. The mechanism is not decided; see DIST-005.json open_questions.

  The problem: the client hashes host programs (DSL-015), system programs
  (CMAKE-001) and system libraries (DSL-018) on its own machine, and takes a
  Nix toolchain's identity from its own store paths and variables (CXX-005).
  A worker recomputes every fingerprint from what it staged (CACHE-INV-004);
  with another build of cmake, sh or a library, or other store paths, it
  computes another fingerprint and the job fails.

  Options and their costs:
  (1) The scheduler chooses each identity per build from what workers report,
      as DIST-001 does for toolchains. Cost: workers don't know a workspace's
      definitions, so they resolve and hash on request at every build's start
      (a round trip against O2's 500 ms); the cluster splits when workers
      disagree; works without Nix.
  (2) Workers keep long-lived nix-shell environments keyed by the shell's
      identity, and jobs go to workers that have that shell running. Cost:
      nix-shell is slow to start; its evaluation differs between machines
      unless every input is pinned; shells must be started, kept and stopped,
      and jobs grouped onto them.
  (3) The client exports its Nix environment: the store path closure and the
      variables, as nix print-dev-env would print them. The identity is that
      closure and those variables; workers realise the store paths (from a
      binary cache, or copied) and run jobs with the variables, without
      nix-shell. Cost: workers need Nix and access to the store paths; a
      closure fits only the client's own platform; large closures to realise
      the first time on each worker.
  (4) Later, for deployments without Nix: identities relaxed to version
      requirements. Cost: two machines with the same version may build
      differently, which weakens what a cache hit guarantees.

  Toolchains from a task (DSL-016) already avoid this problem for
  fingerprints: their identity is the fingerprints of the jobs that produce
  them, known without staging. Staging and unpacking them on a worker still
  costs time, which, like realising store paths or starting a shell, argues
  for sending jobs that need the same environment to workers that already
  have it (DIST-003 placement).

  Background:
    Given a workspace whose jolt.workspace configures a scheduler and a shared cache
    And a task "proj" that uses rule.cmake, so its cmake job uses the host programs cmake, ninja and sh
    And the client runs in a Nix shell that provides cmake, ninja and its gcc toolchain
    And registered Linux amd64 workers

  @DIST-005-S01
  Scenario: A job that uses host programs runs on a worker without a fingerprint mismatch
    Given a worker whose own cmake, outside any Nix store path, is another build than the client's
    When the user runs "jolt build --remote proj"
    Then the cmake job of "proj" runs on a worker with the same identities it was fingerprinted with
    And it doesn't fail with a fingerprint mismatch

  @DIST-005-S02
  Scenario: An environment is prepared once per worker, not once per job
    Given a task "big" with 200 jobs that use the Nix shell's tools
    And exactly 4 registered workers
    When the user runs "jolt build --remote big"
    Then each of the 4 workers prepares the environment at most once

  @DIST-005-S03
  Scenario: Jobs prefer workers that already have their environment
    Given worker "w1" has the build's environment prepared and worker "w2" doesn't
    And both have the CPUs and memory a ready job of "proj" declares free
    When the scheduler places that job
    Then it is assigned to "w1"

  @DIST-005-S04
  Scenario: A job whose environment no worker can provide fails after the no-worker wait
    Given no registered worker can provide the build's environment
    When the user runs "jolt build --remote proj"
    Then after 60 seconds the cmake job of "proj" fails with an error naming the job, linux/amd64 and the environment it needs
    And the command exits with exit code 1
