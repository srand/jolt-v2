@ENGINE-018
Feature: Let a rule's jobs keep going past each other's failures, and run a job after them whatever their result
  As a rule author using a test framework Jolt doesn't know
  I want my test jobs to run past each other's failures and a merge job to run after them
  So that a failed run still gives one merged report, as the builtin test rules do

  Background:
    Given "rules/shard.rules" defines a rule "shard.test" that, for each of 3 shards, declares a job with keep_going = !fail_fast that runs the test program with that shard's index and writes "shard<i>.xml"
    And it declares a job "merge" with after_failure = true that reads the 3 shard reports that exist and writes "merged.xml"
    And it exports "shard<i>.xml" and "merged.xml" in the session artifact junit
    And "unittests" uses rule.shard.test with a program whose shard 1 has a failing test case

  @ENGINE-018-S01
  Scenario: Every shard runs and the merge runs after a failure
    When the user runs "jolt build unittests"
    Then the 3 shard jobs run, and shard 1's fails
    And the merge job runs after them, and its line says it ran after a failure
    And the build fails, and ".jolt/out/linux-amd64/unittests/junit/merged.xml" holds the test cases of the 3 shards

  @ENGINE-018-S02
  Scenario: fail_fast cancels the shards that haven't started and still merges
    Given "unittests" sets shard.fail_fast = true and the build runs one job at a time
    When the user runs "jolt build -j 1 unittests"
    Then shard 1's job fails, every shard job that hadn't started when it failed is cancelled, none starts after it, and the merge job runs
    And "merged.xml" in the junit session artifact holds the test cases of shard 1 and of the shards that ran before it, and no others

  @ENGINE-018-S03
  Scenario: When every shard succeeds the merge is an ordinary cached job
    Given the program's tests all pass
    When the user runs "jolt build unittests" twice
    Then the second build finds the shard jobs and the merge job in the cache

  @ENGINE-018-S04
  Scenario: A merge after a failure is never cached
    Given "jolt build unittests" failed in shard 1
    When the user runs "jolt build unittests" again, unchanged
    Then shard 1's job and the merge job run again, and shards 0 and 2 are cache hits

  @ENGINE-018-S05
  Scenario: A failure in another task stops the shards and the merge
    Given "unittests" also requires a task "lib" whose compile fails, and the build runs the shards while it compiles
    When the user runs "jolt build unittests"
    Then the shard jobs that haven't started and the merge job are cancelled

  @ENGINE-018-S06
  Scenario: An interrupt cancels the merge
    Given "jolt build unittests" is running its shards
    When the user interrupts the build twice
    Then the merge job is cancelled and nothing is placed in junit

  @ENGINE-018-S07
  Scenario: A shard that crashed without a report is skipped by the merge
    Given shard 1 crashes before it writes "shard1.xml"
    When the user runs "jolt build unittests"
    Then the merge job runs without "shard1.xml" in its sandbox and merges shards 0 and 2

  @ENGINE-018-S08
  Scenario: On a cluster the merge gets the failed shard's report from the shared cache
    Given a cluster with two workers
    When the user runs "jolt build --remote unittests"
    Then shard 1's job fails on a worker, the merge job runs on a worker with "shard1.xml" staged from its session part
    And ".jolt/out/linux-amd64/unittests/junit/merged.xml" on the client holds the test cases of the 3 shards

  @ENGINE-018-S09
  Scenario: after_failure on a job that reads no job's outputs is an error
    Given a rule whose job with after_failure = true reads only workspace files
    When the user runs "jolt build" of a task that uses it
    Then the build fails with an evaluation error naming the job, the rule and the location of its job block
