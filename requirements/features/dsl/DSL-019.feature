@DSL-019
Feature: Define a task from another task with task <name> : <base>
  As a recipe author
  I want a static analysis task that works on a library's sources
  So that I don't repeat the library's settings

  Background:
    Given "cli/jolt.build" contains:
      """
      task jolt.cli {
        use rule.cxx.executable
        requires    = [jolt.lib]
        cxx.sources = glob("src/*.cpp")
        cxx.defines = ["JOLT_CLI"]
      }

      task jolt.cli.cppcheck : jolt.cli {
        use rule.cxx.cppcheck
      }
      """

  @DSL-019-S01
  Scenario: The new task gets the base task's values and dependencies
    When the task "jolt.cli.cppcheck" is evaluated
    Then rule.cxx.cppcheck receives the sources "cli/src/*.cpp" and the defines ["JOLT_CLI"]
    And "jolt.cli.cppcheck" requires "jolt.lib"

  @DSL-019-S02
  Scenario: It doesn't get the base task's rules
    When the user runs "jolt build jolt.cli.cppcheck"
    Then no link job runs for "jolt.cli.cppcheck"
    And it has no bin artifact

  @DSL-019-S03
  Scenario: Values can be replaced or extended
    Given the body of jolt.cli.cppcheck also has cxx.defines += ["CPPCHECK"] and cxx.sources = ["src/main.cpp"]
    When the task "jolt.cli.cppcheck" is evaluated
    Then rule.cxx.cppcheck receives the defines ["JOLT_CLI", "CPPCHECK"] and the sources ["cli/src/main.cpp"]

  @DSL-019-S04
  Scenario: A missing base is an error
    Given line 8 of "cli/jolt.build" is "task jolt.cli.cppcheck : jolt.cly {"
    When the task "jolt.cli.cppcheck" is evaluated
    Then evaluation fails with an error naming "jolt.cly" and "cli/jolt.build" line 8

  @DSL-019-S05
  Scenario: A cycle of inheriting tasks is an error
    Given task a : b { } and task b : a { }
    When the task "a" is evaluated
    Then evaluation fails with an error naming "a" and "b"

  @DSL-019-S06
  Scenario: An inherited path stays relative to the base task's recipe
    Given "analysis/jolt.build" contains task cli.lint : jolt.cli { use rule.lint }
    When the task "cli.lint" is evaluated
    Then rule.lint receives the sources "cli/src/*.cpp", not "analysis/src/*.cpp"
