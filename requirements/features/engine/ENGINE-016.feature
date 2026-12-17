@ENGINE-016
Feature: Keep a job's session artifacts for the build that ran it, whether the job succeeds or fails, and place them on the client
  As a developer or CI pipeline
  I want what a job wrote for post-mortem analysis kept even when the job fails, also when it runs on a worker
  So that a failed test run's report or a log is in the output directory without ever becoming a cached result

  Background:
    Given "tests/jolt.build" contains:
      """
      task unittests {
        requires = [lib.tests]
        use rule.googletest.run
      }
      """
    And the program of "lib.tests" has the tests "Parser.Empty" and "Parser.Nested"

  @ENGINE-016-S01
  Scenario: A failed test run leaves its report in the session artifact junit
    Given "Parser.Nested" fails
    When the user runs "jolt build unittests"
    Then the build fails
    And ".jolt/out/linux-amd64/unittests/junit/lib.tests.xml" names "Parser.Nested" as failed
    And ".jolt/out/linux-amd64/unittests/report/" doesn't exist

  @ENGINE-016-S02
  Scenario: A successful run places both its report and its session artifact
    When the user runs "jolt build unittests" and both tests pass
    Then ".jolt/out/linux-amd64/unittests/report/lib.tests.xml" and ".jolt/out/linux-amd64/unittests/junit/lib.tests.xml" exist

  @ENGINE-016-S03
  Scenario: A cache hit places no session artifact
    Given "jolt build unittests" succeeded
    When the user runs "jolt build unittests" again
    Then the googletest.run job is a cache hit
    And ".jolt/out/linux-amd64/unittests/report/lib.tests.xml" exists and ".jolt/out/linux-amd64/unittests/junit/" doesn't

  @ENGINE-016-S04
  Scenario: A failed run on a worker leaves its report on the client
    Given a cluster with one worker and "Parser.Nested" fails
    When the user runs "jolt build --remote unittests"
    Then the googletest.run job runs on the worker and fails
    And ".jolt/out/linux-amd64/unittests/junit/lib.tests.xml" on the client names "Parser.Nested" as failed

  @ENGINE-016-S05
  Scenario: The email report names failed tests of a remote build
    Given client.conf's email block of ENGINE-015 and a cluster with one worker
    And "Parser.Nested" fails
    When the CI agent runs "jolt build --remote unittests"
    Then the report names "unittests" with the failed test "Parser.Nested"

  @ENGINE-016-S06
  Scenario: A workspace rule keeps a failed job's log
    Given a workspace rule whose job writes "run.log" and exits with status 1, and that has export logs session { files = outputs(".log") }
    When the user runs "jolt build smoke", a task that uses it
    Then the build fails and ".jolt/out/linux-amd64/smoke/logs/run.log" holds what the job wrote

  @ENGINE-016-S07
  Scenario: A cancelled job places no session artifact
    Given the job of "smoke" runs for 60 s
    When the user interrupts the build twice while it runs
    Then ".jolt/out/linux-amd64/smoke/logs/" doesn't exist

  @ENGINE-016-S08
  Scenario: No job reads a session artifact
    Given line 3 of "app/jolt.build" reads deps.logs.files, where "logs" is a session artifact of a task "app" requires
    When the user runs "jolt build app"
    Then the build fails with an error naming "logs", "app", "app/jolt.build" line 3, and saying a session artifact is read only by the client

  @ENGINE-016-S09
  Scenario: The shared cache keeps session artifacts only for their build
    Given a remote build uploaded the session artifact junit of "unittests"
    When the build's holds are released
    Then GetSessionArtifact for that build, task instance and artifact answers NOT_FOUND

  @ENGINE-016-S10
  Scenario: A parallel test run runs every suite and merges the reports even when one fails
    Given "unittests" sets googletest.parallel = true and "Parser.Nested" fails
    When the user runs "jolt build unittests"
    Then the googletest.suite jobs of every suite run, and the googletest.report job runs after them
    And the build fails, and ".jolt/out/linux-amd64/unittests/junit/lib.tests.xml" holds both test cases, "Parser.Nested" as failed

  @ENGINE-016-S11
  Scenario: With fail_fast a parallel run cancels the suites it hasn't started and still merges the reports
    Given "unittests" sets googletest.parallel = true and googletest.fail_fast = true, the program has 3 suites run one at a time, and the first suite fails
    When the user runs "jolt build unittests"
    Then the other 2 googletest.suite jobs are cancelled, the googletest.report job runs
    And ".jolt/out/linux-amd64/unittests/junit/lib.tests.xml" holds the first suite's test cases, one of them failed
