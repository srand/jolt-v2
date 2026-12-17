@ENGINE-011
Feature: List the tasks of the workspace with jolt list
  As a developer
  I want to see which tasks a workspace has
  So that I know what I can build without reading every recipe

  @ENGINE-011-S01
  Scenario: Every task, sorted
    Given "lib/jolt.build" defines the tasks "lib" and "app", and "jolt.build" defines "default"
    When the user runs "jolt list"
    Then the output is "app", "default" and "lib", one per line

  @ENGINE-011-S02
  Scenario: Generated tasks are listed
    Given a component "net" that applies a class generating "${name}" and "${name}.test"
    When the user runs "jolt list"
    Then the output contains "net" and "net.test"

  @ENGINE-011-S03
  Scenario: A syntax error is reported
    Given "lib/jolt.build" has a syntax error on line 3
    When the user runs "jolt list"
    Then the command exits with exit code 1
    And the error names "lib/jolt.build" line 3, and no task name is printed

  @ENGINE-011-S04
  Scenario: Abstract tasks aren't listed
    Given "fw/jolt.build" defines the abstract task "fw.base" and the task "fw : fw.base"
    When the user runs "jolt list"
    Then the output contains "fw" and doesn't contain "fw.base"
