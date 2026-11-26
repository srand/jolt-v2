@DSL-010
Feature: Reuse sets of tasks with classes and components
  As a recipe author
  I want to apply several classes to a component
  So that I write the shared values once

  Background:
    Given class "cxx_component" generates tasks "${name}" and "${name}.test"
    And class "clang_tidy" generates task "${name}.tidy" and declares params sources and defines
    And "net/jolt.build" contains:
      """
      component net {
        use class.cxx_component
        use class.clang_tidy { defines += ["TIDY"] }
        sources = glob("src/*.cpp")
        defines = ["NET_STATIC"]
      }
      """

  @DSL-010-S01
  Scenario: A component stamps out the tasks of its classes
    When the workspace is evaluated
    Then it has tasks "net", "net.test" and "net.tidy"

  @DSL-010-S02
  Scenario: Shared values reach every class
    When the workspace is evaluated
    Then the task "net" and the task "net.tidy" have the same sources

  @DSL-010-S03
  Scenario: A use block applies to its class only
    When the workspace is evaluated
    Then the task "net.tidy" has defines ["NET_STATIC", "TIDY"]
    And the task "net" has defines ["NET_STATIC"]

  @DSL-010-S04
  Scenario: A generated task can be extended
    Given "net/jolt.build" also contains task net.test { env += ["NET_TEST_PORT"] } inside the component
    When the workspace is evaluated
    Then the task "net.test" declares env "NET_TEST_PORT"

  @DSL-010-S05
  Scenario: Order of classes doesn't matter
    Given the use class lines of "net" are swapped
    When the workspace is evaluated
    Then the tasks "net", "net.test" and "net.tidy" are the same as before

  @DSL-010-S06
  Scenario: A generated name clash is an error
    Given "misc/jolt.build" defines a task "net.tidy"
    When the user runs "jolt build"
    Then the build fails
    And the error names the component "net" in "net/jolt.build" and the task in "misc/jolt.build"

  @DSL-010-S07
  Scenario: A cycle between classes is an error
    Given class "a" uses class "b" and class "b" uses class "a"
    When a component uses class "a"
    Then the build fails
    And the error names the classes "a" and "b"
