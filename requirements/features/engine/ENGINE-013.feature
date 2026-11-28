@ENGINE-013
Feature: A bare jolt builds the default task, or prints the help when there is none
  As a developer
  I want to type only jolt to build what the workspace builds by default
  So that the common build is the shortest command, and jolt elsewhere shows how to use it

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And "ws/app/jolt.build" contains:
      """
      task app {}
      """

  @ENGINE-013-S01
  Scenario: A bare jolt builds the task named default
    Given "ws/jolt.build" contains:
      """
      task default {
        requires = [app]
      }
      """
    When the user runs "jolt" in "ws"
    Then the build has exactly these task instances:
      | task instance            |
      | default@linux-amd64-gcc  |
      | app@linux-amd64-gcc      |
    And the command exits with exit code 0

  @ENGINE-013-S02
  Scenario: Global flags alone still build the task named default
    Given "ws/jolt.build" contains:
      """
      task default {
        requires = [app]
      }
      """
    When the user runs "jolt -v" in "ws"
    Then the output is the same as the output of "jolt build -v" in "ws"
    And the command exits with exit code 0

  @ENGINE-013-S03
  Scenario: Without a default task, a bare jolt prints the help
    Given no recipe in "ws" defines a task named "default"
    When the user runs "jolt" in "ws"
    Then standard output is the same as the output of "jolt --help"
    And nothing is written to standard error
    And the command exits with exit code 0
    And "ws/.jolt" is unchanged

  @ENGINE-013-S04
  Scenario: Outside a workspace, a bare jolt prints the help
    Given a directory "elsewhere" with no jolt.workspace in it or any parent directory
    When the user runs "jolt" in "elsewhere"
    Then standard output is the same as the output of "jolt --help"
    And nothing is written to standard error
    And the command exits with exit code 0

  @ENGINE-013-S05
  Scenario: A syntax error is reported, not the help
    Given "ws/app/jolt.build" has a syntax error on line 3
    When the user runs "jolt" in "ws"
    Then the command exits with exit code 1
    And the error names "ws/app/jolt.build" line 3
    And the help is not printed
