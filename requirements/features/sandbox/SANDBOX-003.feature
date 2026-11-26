@SANDBOX-003
Feature: Stop a job that runs longer than its time limit
  As a developer or CI pipeline
  I want hung jobs stopped
  So that builds and workers are never blocked forever

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And a task "t" with one job "t/test" that runs a command

  @SANDBOX-003-S01
  Scenario: A job that finishes within its limit succeeds
    Given "t/test" declares timeout = 30 s and its command exits with 0 after 20 seconds
    When the user runs "jolt build t" in "ws"
    Then "t/test" succeeds

  @SANDBOX-003-S02
  Scenario: A job that passes its limit fails and publishes nothing
    Given "t/test" declares timeout = 30 s and its command never exits
    When the user runs "jolt build t" in "ws"
    Then "t/test" fails about 30 seconds after it became running
    And the error names "t/test" and says "timed out after 30 s"
    And no artifact is published for "t/test"
    And the command exits with exit code 1

  @SANDBOX-003-S03
  Scenario: A job without a timeout is stopped after 1 hour
    Given "t/test" declares no timeout and its command never exits
    When the user runs "jolt build t" in "ws"
    Then "t/test" fails about 1 hour after it became running
    And the error says "timed out after 1 h"

  @SANDBOX-003-S04
  Scenario: Processes get 10 seconds to terminate before they are killed
    Given "t/test" declares timeout = 30 s
    And its command ignores the request to terminate
    When "t/test" passes its time limit
    Then its processes are killed 10 seconds after the request to terminate
    And a command that exits within those 10 seconds isn't killed

  @SANDBOX-003-S05
  Scenario: Output printed before the timeout is shown
    Given "t/test" declares timeout = 30 s, prints "waiting for server" and then never exits
    When the user runs "jolt build t" in "ws"
    Then "waiting for server" follows the failed line for "t/test"

  @SANDBOX-003-S06
  Scenario: Time spent waiting and staging doesn't count
    Given "t/test" declares timeout = 30 s and its command exits with 0 after 20 seconds
    And "t/test" waits 60 seconds for a free CPU and 20 seconds in staging
    When the user runs "jolt build t" in "ws"
    Then "t/test" succeeds
