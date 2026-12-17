@DIST-005
Feature: Run remote jobs with the build's host programs, system libraries and Nix environment
  As a developer or CI pipeline whose recipes use host programs, system libraries or a Nix shell
  I want those jobs to run on the cluster with identities the workers reproduce
  So that remote builds don't fail with fingerprint mismatches and still share cache hits

  The client hashes host programs (DSL-015), system programs (CMAKE-001)
  and system libraries (DSL-018) on its own machine, and takes a Nix
  toolchain's identity from its own store paths and variables (CXX-005). A
  worker recomputes every fingerprint from what it staged (CACHE-INV-004);
  with another build of cmake, sh or a library, or other store paths, it
  computes another fingerprint and the job fails.

  Decided: when the client runs in a Nix shell, it exports the shell's
  environment (its variables and the closure of the store paths they name)
  to the cluster. Programs and libraries inside the closure are identified by
  their store path names, workers with Nix realise the closure from a Nix
  binary cache once and keep it, and run jobs with the exported variables,
  without starting nix-shell. Deployments without Nix, and Windows, keep
  DIST-001's behaviour: the client's identities, homogeneous workers only.

  Options that were not chosen: (1) the scheduler choosing each identity
  from what workers report (a round trip at every build's start, a split
  cluster when workers disagree); (2) long-lived nix-shell environments on
  workers (slow to start, evaluation differs between machines unless every
  input is pinned); (4) version requirements (two machines with the same
  version may build differently). (1) or (4) may be decided later for
  deployments without Nix.

  Background:
    Given a workspace whose jolt.workspace configures a scheduler and a shared cache
    And a task "proj" that uses rule.cmake, so its cmake job uses the host programs cmake, ninja and sh
    And the client runs on linux/amd64 in a workspace whose jolt.workspace names the Nix shell "shell.nix", which provides cmake from "/nix/store/9w3fk2-cmake-3.30.5", ninja and its gcc toolchain
    And registered Linux amd64 workers with Nix, whose Nix binary cache holds every store path of the shell's closure

  @DIST-005-S01
  Scenario: A job that uses host programs runs on a worker without a fingerprint mismatch
    Given a worker whose own cmake, outside any Nix store path, is another build than the client's
    When the user runs "jolt build --remote proj"
    Then the cmake job of "proj" runs on a worker with cmake from "/nix/store/9w3fk2-cmake-3.30.5"
    And it doesn't fail with a fingerprint mismatch

  @DIST-005-S02
  Scenario: An environment is prepared once per worker, not once per job
    Given a task "big" with 200 jobs that use the Nix shell's tools
    And exactly 4 registered workers
    When the user runs "jolt build --remote big"
    Then each of the 4 workers realises the shell's store paths at most once

  @DIST-005-S03
  Scenario: Jobs prefer workers that already hold the environment's store paths
    Given worker "w1" holds every store path of the shell's closure and has no free CPU, and its running jobs are expected to free one in 3 seconds
    And worker "w2" is free, holds none of them, and the missing store paths have a NAR size of 4 GiB at a measured 200 MiB/s from its binary cache
    When a job of "proj" that needs the environment becomes ready
    Then it is held for "w1" and runs there when a CPU frees

  @DIST-005-S04
  Scenario: A job whose environment no worker can prepare fails after the no-worker wait
    Given no registered Linux amd64 worker has Nix
    When the user runs "jolt build --remote-only proj", so that the client takes no job (DIST-001 rule 27)
    Then after 60 seconds the cmake job of "proj" fails with an error naming the job, linux/amd64 and the Nix environment
    And the command exits with exit code 1

  @DIST-005-S05
  Scenario: A worker that can't realise a store path doesn't take the job
    Given worker "w1" can't realise "/nix/store/9w3fk2-cmake-3.30.5" from its binary cache and worker "w2" can
    When the cmake job of "proj" is assigned to "w1"
    Then it returns to ready without counting toward the limit on returns to ready
    And it runs on "w2"
    And no other job that needs the environment is assigned to "w1"

  @DIST-005-S06
  Scenario: A store path that no worker can realise fails the job, naming it
    Given no registered worker can realise "/nix/store/9w3fk2-cmake-3.30.5"
    When the user runs "jolt build --remote-only proj", so that the client takes no job (DIST-001 rule 27)
    Then after 60 seconds the cmake job of "proj" fails with an error naming linux/amd64, the Nix environment and "/nix/store/9w3fk2-cmake-3.30.5"
    And the command exits with exit code 1

  @DIST-005-S07
  Scenario: The environment isn't exported to another platform
    Given a configuration "linux-arm64-gcc" whose execution platform is linux/arm64
    When the user runs "jolt build --remote proj@linux-arm64-gcc"
    Then the cmake job of "proj" fails without being sent to the cluster, with an error saying the Nix environment can't be exported to linux/arm64
    And the command exits with exit code 1

  @DIST-005-S08
  Scenario: Variables the sandbox sets aren't exported
    Given the nix-shell sets PATH, NIX_CFLAGS_COMPILE, HOME and TMPDIR
    When the user runs "jolt build --remote proj"
    Then the environment the client sends to the scheduler holds PATH and NIX_CFLAGS_COMPILE
    And it doesn't hold HOME or TMPDIR

  @DIST-005-S09
  Scenario: A later build reuses the store paths a worker kept
    Given worker "w1" prepared the shell's environment for an earlier build
    When the user runs "jolt build --remote proj" again after editing a source of "proj"
    Then "w1" runs the cmake job of "proj" without realising any store path

  @DIST-005-S10
  Scenario: Store paths over the size limit are evicted least recently used
    Given "/etc/jolt/worker.conf" of worker "w1" sets a Nix store size limit of 20 GiB
    And "w1" roots the store paths of environment "A", 12 GiB used yesterday, and of environment "B", 6 GiB used an hour ago, which share no store path
    When "w1" prepares environment "C" of 8 GiB for a job
    Then "w1" no longer roots the store paths of "A"
    And it still roots those of "B" and "C"

  @DIST-005-S11
  Scenario: A worker without Nix gets only jobs that don't need the environment
    Given worker "w3" registers without Nix
    And a task "docs" whose jobs use no host program, system program, system library or Nix toolchain
    When the user runs "jolt build --remote proj docs"
    Then no job of "proj" that needs the environment is assigned to "w3"
    And jobs of "docs" may be assigned to "w3"

  @DIST-005-S12
  Scenario: A Nix toolchain's identity comes from the exported environment
    Given the default configuration's toolchain is the nix-shell's gcc (a Nix toolchain, CXX-005)
    And no registered worker has gcc installed outside the Nix store
    When the user runs "jolt build --remote proj"
    Then the client doesn't ask the scheduler to choose an identity for that toolchain
    And the jobs of "proj" are fingerprinted with the Nix toolchain's identity from the exported environment and run on the workers with Nix

  @DIST-005-S13
  Scenario: A Nix shell without a working nix-store fails the build before it starts
    Given jolt.workspace names the Nix shell "shell.nix" and the client's PATH has no nix-store
    When the user runs "jolt build proj"
    Then the build fails before any job runs, with an error naming nix-store and saying it wasn't found
    And no job is looked up or run without a Nix environment

  @DIST-005-S14
  Scenario: A job's description says that its toolchain is the environment's Nix toolchain
    Given the default configuration's toolchain is the nix-shell's gcc (a Nix toolchain, CXX-005)
    And worker "w1" with Nix offers no gcc of that identity
    When the user runs "jolt build --remote proj"
    Then each job of "proj" is described with nix_toolchain set
    And the jobs are assigned to "w1", which realises the toolchain from the environment

  @DIST-005-S15
  Scenario: The environment comes from the named shell even outside a Nix shell
    Given jolt.workspace names the Nix shell "shell.nix", which provides cmake from "/nix/store/9w3fk2-cmake-3.30.5"
    And the user runs jolt from a plain terminal, without IN_NIX_SHELL, whose PATH has another cmake
    When the user runs "jolt build proj"
    Then the jobs of "proj" run cmake from "/nix/store/9w3fk2-cmake-3.30.5"
    And their fingerprints are those of the same build run inside "nix-shell shell.nix"

  @DIST-005-S16
  Scenario: The dumped environment is reused while the shell's derivation is the same
    Given "jolt build proj" has dumped the environment of "shell.nix"
    When the user runs "jolt build proj" again without changing "shell.nix" or anything it imports
    Then the client, on Linux, runs neither nix-shell nor nix-instantiate
    And after the user edits a file "shell.nix" imports, the next build runs nix-instantiate and nix-shell again

  @DIST-005-S17
  Scenario: A Nix shell that can't be built fails the build before it starts
    Given jolt.workspace names the Nix shell "shell.nix", which refers to a package that doesn't exist
    When the user runs "jolt build proj"
    Then the build fails before any job runs, with an error naming "shell.nix", nix-shell's exit status and the first line of its output

  @DIST-005-S18
  Scenario: A CI build uploads the shell's local store paths for the workers
    Given the workspace's shell.nix builds "abc123-joltpkgs-host-tools", which no Nix binary cache has
    And the client uses a ci token
    When the user runs "jolt build --remote zlib"
    Then the client uploads "abc123-joltpkgs-host-tools" to the shared cache before it submits the build
    And a worker with Nix that doesn't hold it imports it from the shared cache and runs the job

  @DIST-005-S19
  Scenario: A changed shell.nix uploads only what changed
    Given a CI build has uploaded the shell's local store paths
    When shell.nix is changed so that one local store path changes, and CI runs "jolt build --remote zlib"
    Then the client uploads only that store path

  @DIST-005-S20
  Scenario: A developer's build has the worker build a local store path from its derivation
    Given the shared cache doesn't hold "abc123-joltpkgs-host-tools" and the client uses a developer token
    When the user runs "jolt build --remote zlib"
    Then the client sends the derivation of "abc123-joltpkgs-host-tools" with the build
    And the worker builds it with nix-store --realise and runs the job

  @DIST-005-S21
  Scenario: A NAR in the shared cache that doesn't match its record isn't imported
    Given the shared cache's NAR of "abc123-joltpkgs-host-tools" doesn't match the NAR hash of its record
    When a worker prepares the environment
    Then it doesn't import that store path, and the job returns to ready as a store path the worker can't realise

  @DIST-005-S22
  Scenario: A worker whose user Nix doesn't trust says so at start
    Given a worker runs as a user that isn't among its Nix daemon's trusted-users
    When it starts
    Then it logs that it can only prepare environments whose store paths come from its Nix configuration's caches

  @DIST-005-S23
  Scenario: Derivations over the message limit are sent in batches after the open
    Given the client uses a developer token and the derivations of the shell's local store paths total 40 MiB
    When the user runs "jolt build --remote zlib"
    Then the client sends OpenBuild without them, then ClientEvent.nix_derivations events, each below 16 MiB, holding all of them
    And it sends its first SubmitJobs only after the last of them
    And the worker builds "abc123-joltpkgs-host-tools" from its derivation and runs the job

  @DIST-005-S24
  Scenario: A developer build sends an input source that no cache has
    Given shell.nix builds "abc123-joltpkgs-host-tools" from src = ./tools, whose store path "7f2kq-tools" neither a Nix binary cache nor the shared cache has
    And the client uses a developer token
    When the user runs "jolt build --remote zlib"
    Then the client pushes the NAR of "7f2kq-tools" to the object store and sends its record with the build
    And a worker imports "7f2kq-tools", builds "abc123-joltpkgs-host-tools" from its derivation and runs the job

  @DIST-005-S25
  Scenario: A CI build uploads input sources to the shared cache for later builds
    Given shell.nix builds "abc123-joltpkgs-host-tools" from src = ./tools, whose store path "7f2kq-tools" no Nix binary cache has
    And the client uses a ci token
    When CI runs "jolt build --remote zlib"
    Then the client uploads "7f2kq-tools" to the shared cache with PutNixPaths
    And a later developer build of the same commit doesn't push "7f2kq-tools" to the object store

  @DIST-005-S26
  Scenario: An input source whose NAR doesn't match its record isn't imported
    Given the NAR that a developer build pushed for "7f2kq-tools" doesn't match the NAR hash it sent
    When a worker prepares the environment
    Then it doesn't import "7f2kq-tools", and the job returns to ready as a store path the worker can't realise

  @DIST-005-S27
  Scenario: A nixpkgs configuration created after the shell was evaluated is noticed
    Given "jolt build proj" has evaluated "shell.nix" on Linux while "~/.config/nixpkgs/config.nix" didn't exist
    When the user creates "~/.config/nixpkgs/config.nix" and runs "jolt build proj"
    Then the client runs nix-instantiate again

  @DIST-005-S28
  Scenario: A changed environment variable evaluates the shell again, a new terminal doesn't
    Given "jolt build proj" has evaluated "shell.nix" on Linux
    When the user runs "jolt build proj" with "NIXPKGS_ALLOW_UNFREE=1" added to the environment
    Then the client runs nix-instantiate again
    And a later "jolt build proj" from another terminal, whose PWD, SHLVL, TERM and SSH_AUTH_SOCK differ, runs neither nix-instantiate nor nix-shell

  @DIST-005-S29
  Scenario: --probe-toolchains evaluates the shell again though nothing changed
    Given "jolt build proj" has evaluated "shell.nix" on Linux
    When the user runs "jolt build --probe-toolchains proj"
    Then the client runs nix-instantiate again

  @DIST-005-S30
  Scenario: A collected derivation is evaluated again
    Given "jolt build proj" has evaluated "shell.nix" on Linux
    And nix-collect-garbage has deleted the shell's derivation file from /nix/store
    When the user runs "jolt build proj"
    Then the client runs nix-instantiate again

  @DIST-005-S31
  Scenario: A new file in a directory the evaluation only passed through doesn't evaluate the shell again
    Given "jolt build proj" has evaluated "shell.nix" on Linux, which passed through the workspace root and the user's home directory without listing them
    When the user creates "notes.txt" in the workspace root and in the home directory and runs "jolt build proj"
    Then the client runs neither nix-instantiate nor nix-shell

  @DIST-005-S32
  Scenario: Builds from a plain terminal and from a nix-shell each reuse their own evaluation
    Given "jolt build proj" has evaluated "shell.nix" on Linux from a plain terminal, and once from inside "nix-shell shell.nix"
    When the user runs "jolt build proj" from the plain terminal, then from the nix-shell, then from the plain terminal again
    Then none of these builds runs nix-instantiate

  @DIST-005-S33
  Scenario: Another nix-shell session reuses the evaluation of the first
    Given "jolt build proj" has evaluated "shell.nix" on Linux from inside "nix-shell shell.nix"
    When the user runs "jolt build proj" from a second "nix-shell shell.nix", whose NIX_BUILD_TOP and TMPDIR differ
    Then the client runs neither nix-instantiate nor nix-shell

  @DIST-005-S34
  Scenario: Building from another systemd scope reuses the kept evaluation
    Given "jolt build" in "ws" evaluated the Nix shell "shell.nix" with INVOCATION_ID "a1" and JOURNAL_STREAM "8:100"
    When the user runs "jolt build" in "ws" again with INVOCATION_ID "b2" and JOURNAL_STREAM "8:200" and nothing else changed
    Then nix-instantiate isn't run

  @DIST-005-S35
  Scenario: A Windows client of a workspace that names a Nix shell fails before the build starts
    Given "jolt.workspace" names the Nix shell "shell.nix"
    When the user runs "jolt build proj" on Windows
    Then the build fails before any job runs, with an error naming "shell.nix" and saying that nix-instantiate isn't available on Windows
