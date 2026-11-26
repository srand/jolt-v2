@DIST-003
Feature: Move only what jobs need, as Merkle trees, and place jobs where their data already is
  As a developer or CI pipeline running remote builds
  I want transfers kept to what jobs really need, and jobs sent to workers that already hold their data
  So that remote builds spend their time compiling, not copying

  Background:
    Given a workspace with the tasks "net" and "ui", each a library with 100 sources and 500 headers
    And a task "app" that requires "net"
    And registered workers "w1" and "w2" that can run every job, each with 8 free CPUs
    And the shared cache measures 100 MiB/s to each worker

  @DIST-003-S01
  Scenario: Only the inputs of remote jobs are pushed
    Given the workspace object store is empty
    When the user runs "jolt build --remote app"
    Then the client pushes the files of "net" and "app" that their jobs declare
    And no file of "ui" is pushed

  @DIST-003-S02
  Scenario: A subtree the store already holds isn't queried below its root
    Given the store holds the tree of "net/include" from an earlier build
    When the client pushes the input trees of the compile jobs of "net"
    Then it asks about the digest of "net/include" once
    And it asks about no file below "net/include"

  @DIST-003-S03
  Scenario: Compiles sharing headers fetch them once per worker
    Given "w1" holds nothing in its local cache
    When 8 compile jobs of "net" are staged on "w1"
    Then "w1" fetches the tree of "net/include" once
    And places it read-only in each of the 8 sandboxes

  @DIST-003-S04
  Scenario: A job goes to a free worker that already holds its data
    Given "w1" holds the input trees of "net" and "w2" holds nothing
    When a compile job of "net" becomes ready
    Then it is assigned to "w1"

  @DIST-003-S05
  Scenario: Waiting for a warm worker beats fetching on a cold one
    Given "w1" holds 2 GiB of the job's data and has no free CPU, and its running jobs are expected to free one in 3 seconds
    And "w2" is free and holds none of the job's data, so its fetch estimate is about 20 seconds
    When the job becomes ready
    Then it is held for "w1" and runs there when a CPU frees

  @DIST-003-S06
  Scenario: A held job doesn't wait past its cap
    Given a job is held for "w1" and the fetch estimate on free worker "w2" is 5 seconds
    When "w1" has had no free CPU for 10 seconds
    Then the job is assigned to "w2"

  @DIST-003-S07
  Scenario: No job is held longer than 30 seconds
    Given a job is held for "w1" and the fetch estimate on free worker "w2" is 60 seconds
    When "w1" has had no free CPU for 30 seconds
    Then the job is assigned to "w2"

  @DIST-003-S08
  Scenario: A held job doesn't block other jobs
    Given a job of build "a" is held for "w1"
    When a job of build "b" becomes ready and "w2" is free
    Then the job of build "b" is assigned to "w2" without waiting

  @DIST-003-S09
  Scenario: A dependent on the same worker starts before the upload finishes
    Given the compile jobs and the archive job of "net" ran on "w1" and the archive's upload takes 20 seconds
    When the link job of "app" is placed on "w1"
    Then it starts as soon as the archive job's command has succeeded, using the local copy
    And a job placed on "w2" that reads the archive is staged only after the upload has finished
