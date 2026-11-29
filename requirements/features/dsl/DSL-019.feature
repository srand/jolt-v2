@DSL-019
Feature: Define a task from another task with task <name> : <base>
  As a recipe author
  I want a task that builds another task's sources in a different way, such as an executable's sources as a library
  So that I don't repeat the other task's settings

  Background:
    Given "cli/jolt.build" contains:
      """
      task jolt.cli {
        use rule.cxx.executable
        requires    = [jolt.lib]
        cxx.sources = glob("src/*.cpp")
        cxx.defines = ["JOLT_CLI"]
      }

      task jolt.cli.objs : jolt.cli {
        use rule.cxx.library
      }
      """

  @DSL-019-S01
  Scenario: The new task gets the base task's values and dependencies
    When the task "jolt.cli.objs" is evaluated
    Then rule.cxx.library receives the sources "cli/src/*.cpp" and the defines ["JOLT_CLI"]
    And "jolt.cli.objs" requires "jolt.lib"

  @DSL-019-S02
  Scenario: It doesn't get the base task's rules
    When the user runs "jolt build jolt.cli.objs"
    Then no link job runs for "jolt.cli.objs"
    And it has no bin artifact

  @DSL-019-S03
  Scenario: Values can be replaced or extended
    Given the body of jolt.cli.objs also has cxx.defines += ["OBJS"] and cxx.sources = ["src/main.cpp"]
    When the task "jolt.cli.objs" is evaluated
    Then rule.cxx.library receives the defines ["JOLT_CLI", "OBJS"] and the sources ["cli/src/main.cpp"]

  @DSL-019-S04
  Scenario: A missing base is an error
    Given line 8 of "cli/jolt.build" is "task jolt.cli.objs : jolt.cly {"
    When the task "jolt.cli.objs" is evaluated
    Then evaluation fails with an error naming "jolt.cly" and "cli/jolt.build" line 8

  @DSL-019-S05
  Scenario: A cycle of inheriting tasks is an error
    Given task a : b { } and task b : a { }
    When the task "a" is evaluated
    Then evaluation fails with an error naming "a" and "b"

  @DSL-019-S06
  Scenario: An inherited path stays relative to the base task's recipe
    Given "analysis/jolt.build" contains task cli.objs : jolt.cli { use rule.cxx.library }
    When the task "cli.objs" is evaluated
    Then rule.cxx.library receives the sources "cli/src/*.cpp", not "analysis/src/*.cpp"

  @DSL-019-S07
  Scenario: Values inside the base task's use blocks aren't passed on
    Given the use line of jolt.cli is use rule.cxx.executable { defines += ["MAIN"] }
    When the task "jolt.cli.objs" is evaluated
    Then rule.cxx.library receives the defines ["JOLT_CLI"], without "MAIN"
