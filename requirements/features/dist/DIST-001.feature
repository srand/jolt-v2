@DIST-001
Feature: Run a build's executing jobs on the cluster with --remote
  As a developer or CI pipeline
  I want the jobs that need to run sent to a shared cluster of workers
  So that big builds finish sooner and the cluster starts before the client knows the whole build

  Background:
    Given a workspace whose jolt.workspace configures a scheduler and a shared cache
    And its default configuration is "linux-amd64-gcc"
    And registered Linux amd64 workers that report the same gcc identity
    And a task "lib" with compile jobs and a task "app" that requires "lib"
    And the local cache and the shared cache are empty

  @DIST-001-S01
  Scenario: The first job reaches the cluster before discovery finishes
    Given listing the directory "huge" of the workspace takes 10 seconds
    When the user runs "jolt build --remote app"
    Then the scheduler receives the first compile job of "lib" before the listing of "huge" finishes

  @DIST-001-S02
  Scenario: Only changed workspace files are pushed
    Given "jolt build --remote app" has succeeded
    And one source file of "lib" is edited
    When the user runs "jolt build --remote app" again
    Then the client pushes only the edited file's object and the tree objects above it
    And only that file is hashed again

  @DIST-001-S03
  Scenario: A worker fetches only the job's declared inputs
    When a compile job of "lib" that declares "lib/a.cpp" and the headers of "lib" is staged on a worker
    Then the worker fetches exactly those files from the workspace object store
    And no other file of the workspace is in the job's sandbox

  @DIST-001-S04
  Scenario: A developer with a read-only token can push workspace objects
    Given a developer client whose token has read-only access to the shared cache
    When the developer runs "jolt build --remote app"
    Then the workspace objects are pushed
    And the build succeeds
    And the developer client uploads no artifact

  @DIST-001-S05
  Scenario: A damaged workspace object is refused
    When the client pushes a file object whose content doesn't match its BLAKE3 hash
    Then the workspace object store refuses it

  @DIST-001-S06
  Scenario: Jobs go only to workers with the build's toolchain identity
    Given 3 workers report gcc identity "A" and 1 worker reports gcc identity "B"
    When the user runs "jolt build --remote app"
    Then every job of the build is fingerprinted with identity "A"
    And no job is assigned to the worker with identity "B"

  @DIST-001-S07
  Scenario: A job no worker can run fails after 60 seconds
    Given a configuration "windows-amd64-msvc" and no registered Windows worker
    When the user runs "jolt build --remote lib@windows-amd64-msvc"
    And no matching worker registers within 60 seconds
    Then the compile jobs of "lib" fail with an error naming windows/amd64 and msvc
    And the command exits with exit code 1

  @DIST-001-S08
  Scenario: A job on another worker waits for its dependency's upload
    Given the compile jobs of "lib" ran on worker "w1"
    When the link job of "app" is assigned to worker "w2"
    Then it is staged only after "w1" has uploaded the artifacts it reads

  @DIST-001-S09
  Scenario: Higher-priority builds go first, equal ones take turns
    Given a single worker with 1 CPU
    And builds "ci" with priority 5, and "dev1" and "dev2" with priority 0, each with many ready jobs
    When the worker becomes free 4 times
    Then it runs a job of "ci" each time while "ci" has ready jobs
    And once "ci" has none, it alternates between "dev1" and "dev2"

  @DIST-001-S10
  Scenario: A developer can't raise the priority of a build
    Given a developer client
    When the developer runs "jolt build --remote --priority 3 app"
    Then the command exits with exit code 2
    And the error names the priority 3 and says the token allows at most 0

  @DIST-001-S11
  Scenario: A worker's output is shown on the client
    Given a compile job of "lib" prints a warning on its worker
    When the user runs "jolt build --remote lib"
    Then the client prints the warning after the job's line, as in ENGINE-006
