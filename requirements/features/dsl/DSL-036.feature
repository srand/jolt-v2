@DSL-036
Feature: An artifact field takes a value that its producing job computes
  As a rule author
  I want to export values that a job computes as typed artifact fields
  So that dependent rules and jobs read them like any other field

  Background:
    Given "rules/stamp.rules" defines rule stamp, whose job writes "stamp.json" with {"sum": "sha256:9a93..."} and whose export block is
      """
      export stamp {
        sums: map<string, string> = job_value(outputs("stamp.json")[0])
      }
      """
    And "jolt.build" defines task "lib", which uses rule.stamp, and task "app", which requires "lib" and gives deps.stamp.sums to a Python job that prints it

  @DSL-036-S01
  Scenario: A dependent job gets the computed value
    When the user runs "jolt build app"
    Then the Python job of "app" runs after the job of "lib" and prints {'sum': 'sha256:9a93...'}

  @DSL-036-S02
  Scenario: A cache hit gives the value without running the producer
    Given "jolt build app" succeeded and ".jolt" was kept
    And app's Python job was edited
    When the user runs "jolt build app"
    Then the job of "lib" doesn't run and app's Python job prints {'sum': 'sha256:9a93...'}

  @DSL-036-S03
  Scenario: A changed value changes the reader's fingerprint
    Given "jolt build app" succeeded
    And the job of "lib" was changed so that it writes {"sum": "sha256:0000..."}
    When the user runs "jolt build app"
    Then app's Python job runs again and prints {'sum': 'sha256:0000...'}

  @DSL-036-S04
  Scenario: A file that doesn't convert fails the producing job
    Given the job of "lib" writes {"sum": 3}
    When the user runs "jolt build app"
    Then the job of "lib" fails with an error naming task "lib", artifact "stamp", field "sums", "stamp.json", the JSON path "sum" and the type string
    And nothing of "lib" is published to the cache

  @DSL-036-S05
  Scenario: Inspecting a deferred value at evaluation is an error
    Given task "app" sets cxx.defines = ["SUM=${deps.stamp.sums[\"sum\"]}"]
    When the user runs "jolt build app"
    Then evaluation fails with an error naming the field "sums", saying that its value is only known when the job that produces it has run, and naming the location in "jolt.build"

  @DSL-036-S06
  Scenario: A job built on a worker gets the value
    Given a cluster with one worker and "lib" and "app" built with --remote
    When the user runs "jolt build --remote app"
    Then app's Python job runs on the worker and prints {'sum': 'sha256:9a93...'}
