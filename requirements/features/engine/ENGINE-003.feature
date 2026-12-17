@ENGINE-003
Feature: Move jobs through their states and end the build with one result
  As a developer or CI pipeline
  I want the build to react to failures and interrupts predictably and end with one result
  So that I know what failed and can trust the exit code

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And a task "lib" with a job "lib/compile-a"
    And a task "app" that requires "lib", with a job "app/link" that depends on "lib/compile-a"
    And an independent task "tool" with a job "tool/compile"

  @ENGINE-003-S01
  Scenario: A build in which every job succeeds
    When the user runs "jolt build app tool" in "ws"
    Then every job in the build is succeeded
    And the build ends as succeeded
    And the command exits with exit code 0

  @ENGINE-003-S02
  Scenario: A job waits until its dependencies have succeeded
    Given "lib/compile-a" takes 10 seconds
    When the user runs "jolt build app" in "ws"
    Then "app/link" is pending until "lib/compile-a" is succeeded
    And "app/link" becomes ready after "lib/compile-a" is succeeded

  @ENGINE-003-S03
  Scenario: An infrastructure failure during staging returns the job to ready
    Given fetching the inputs of "tool/compile" fails once because the shared cache drops the connection
    When the user runs "jolt build tool" in "ws"
    Then "tool/compile" goes from staging back to ready
    And "tool/compile" is assigned again and succeeds
    And the build ends as succeeded

  @ENGINE-003-S04
  Scenario: A job that returns to ready a 4th time fails
    Given staging "tool/compile" fails 4 times because its worker is lost
    When the user runs "jolt build tool" in "ws"
    Then "tool/compile" is failed
    And its error names "tool/compile" and says its worker was lost
    And the command exits with exit code 1

  @ENGINE-003-S05
  Scenario: A late result from a lost worker is ignored
    Given "tool/compile" is running on worker "w1"
    And the scheduler declares "w1" lost, and "tool/compile" is assigned to worker "w2"
    When "w1" reports that "tool/compile" failed
    Then "tool/compile" is still running on "w2"

  @ENGINE-003-S06
  Scenario: By default a failure stops scheduling and lets running jobs finish
    Given "lib/compile-a" fails
    And "tool/compile" is running when "lib/compile-a" fails
    When the user runs "jolt build app tool" in "ws"
    Then "tool/compile" finishes as succeeded and its artifact is published
    And "app/link" is cancelled
    And the build ends as failed
    And the command exits with exit code 1

  @ENGINE-003-S07
  Scenario: Jobs created after a failure are added as cancelled
    Given "lib/compile-a" fails
    And a job that is running when "lib/compile-a" fails then creates a job "tool/extra"
    When the user runs "jolt build app tool" in "ws"
    Then "tool/extra" is added as cancelled and never assigned to a worker

  @ENGINE-003-S08
  Scenario: With --keep-going, jobs that don't depend on a failure still run
    Given "lib/compile-a" fails
    And "tool/compile" has not started when "lib/compile-a" fails
    When the user runs "jolt build --keep-going app tool" in "ws"
    Then "tool/compile" is succeeded
    And "app/link" is cancelled
    And the build ends as failed

  @ENGINE-003-S09
  Scenario: A failed build reports the failed jobs and the counts
    Given "lib/compile-a" fails with the error "a.cpp:3: expected ';'"
    When the user runs "jolt build --keep-going app tool" in "ws"
    Then the report names the failed job "lib/compile-a" of "lib@linux-amd64-gcc" with the error "a.cpp:3: expected ';'"
    And the report counts 1 failed and 1 cancelled job
    And the report doesn't name "app/link"

  @ENGINE-003-S10
  Scenario: An interrupt lets running jobs finish and cancels the rest
    Given "lib/compile-a" is running and "app/link" is pending
    When the user presses Ctrl-C once
    Then "lib/compile-a" finishes as succeeded and its artifact is published
    And "app/link" is cancelled
    And the command exits with exit code 130

  @ENGINE-003-S11
  Scenario: A second interrupt cancels the running jobs without publishing
    Given "lib/compile-a" is running
    And the user has pressed Ctrl-C once
    When the user presses Ctrl-C again
    Then "lib/compile-a" is cancelled
    And no artifact is published for "lib/compile-a"
    And the command exits with exit code 130

  @ENGINE-003-S12
  Scenario: An error before the build starts exits with code 2
    Given a directory "elsewhere" with no jolt.workspace in it or any parent
    When the user runs "jolt build" in "elsewhere"
    Then the command exits with exit code 2

  @ENGINE-003-S13
  Scenario: The scheduler's configuration sets the limit for jobs on the cluster
    Given the scheduler's configuration file allows a job to return to ready 1 time
    And staging "tool/compile" fails 2 times because its worker is lost
    When the user runs "jolt build --remote tool" in "ws"
    Then "tool/compile" is failed
    And its error names "tool/compile" and says its worker was lost

  @ENGINE-003-S14
  Scenario: A second interrupt stops a download in progress
    Given a build of "boost.src" in "ws" whose rule.http.get is downloading "boost_1_86_0.tar.gz" and has 2 minutes left
    When the user interrupts the build twice
    Then the download stops within a second, the output has the line "cancelled boost.src http.get boost_1_86_0.tar.gz (<time>)", nothing of it is published and jolt build exits with 130

  @ENGINE-003-S15
  Scenario: An interrupt cancels a running lookup at once
    Given "lib/compile-a" is running
    And the lookup of "tool/compile" in the shared cache is running and would take 10 s more
    When the user presses Ctrl-C once
    Then the lookup of "tool/compile" ends as cancelled within a second
    And "tool/compile" is cancelled
    And "lib/compile-a" finishes as succeeded and its artifact is published
    And the command exits with exit code 130

  @ENGINE-003-S16
  Scenario: A failure cancels the client's own work in progress
    Given "lib/compile-a" is running
    And "tool/compile" is a cache hit whose artifact is being downloaded from the shared cache
    When "lib/compile-a" fails
    Then the download for "tool/compile" stops within a second and the output has the line "cancelled download tool@linux-amd64-gcc cxx.compile tool.o (<time>)"
    And nothing of "tool/compile"'s artifact is placed in the workspace
    And the command exits with exit code 1

  @ENGINE-003-S17
  Scenario: A first interrupt lets a succeeded job's upload finish
    Given a shared cache
    And "lib/compile-a" has succeeded and its artifact is being uploaded to the shared cache
    When the user presses Ctrl-C once
    Then the upload finishes
    And the shared cache has the artifact of "lib/compile-a"
    And the command exits with exit code 130

  @ENGINE-003-S18
  Scenario: A first interrupt lets a download of rule.http.get finish
    Given a build of "boost.src" in "ws" whose rule.http.get is downloading "boost_1_86_0.tar.gz" and has 2 s left
    When the user interrupts the build once
    Then the output has the line "interrupted: waiting for 1 running job; interrupt again to cancel them"
    And the download finishes, the output has the line "succeeded boost.src http.get boost_1_86_0.tar.gz (<time>)" and its artifact is published
    And jolt build exits with 130

  @ENGINE-003-S19
  Scenario: A failure lets running parse jobs finish and report their errors
    Given "a/jolt.build" and "b/jolt.build" each contain a syntax error
    And the parse of "b/jolt.build" is running when the parse of "a/jolt.build" fails
    When the build stops on that failure
    Then the parse of "b/jolt.build" finishes as failed
    And the errors for both "a/jolt.build" and "b/jolt.build" are reported
    And the command exits with exit code 1
