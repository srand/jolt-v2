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

  @DSL-010-S08
  Scenario: A use block's values reach the classes its class uses
    Given class.cxx_component uses class.cxx_flags, which declares param defines: list<string>
    And the component "net" has use class.cxx_component { defines += ["NET_API"] }
    When the workspace is evaluated
    Then the tasks that class.cxx_flags generates for "net" get defines containing "NET_API"

  @DSL-010-S09
  Scenario: A generated task's own params can't be assigned
    Given class.cxx_component generates task ${name} with param debug: bool = false
    And line 6 of "net/jolt.build" is "    debug = true" in the component's task net { ... } block
    When the workspace is evaluated
    Then evaluation fails with an error naming "debug" and "net/jolt.build" line 6

  @DSL-010-S10
  Scenario: A class use has no result
    Given line 2 of "libs/jolt.build" is "  x = use class.library" in component "net"
    When the user runs "jolt build net"
    Then evaluation fails with an error naming "libs/jolt.build" line 2 and saying that a class use has no result

  @DSL-010-S11
  Scenario: A class glob is relative to the component recipe
    Given class.example_component declares cxx.sources = glob("src/*.cpp")
    And "net/jolt.build" defines component "net" using class.example_component
    And "net/src/main.cpp" and "rules/src/ignored.cpp" exist
    When the workspace evaluates component "net"
    Then task "net.library" has source "net/src/main.cpp"
    And task "net.library" does not have source "rules/src/ignored.cpp"

  @DSL-010-S12
  Scenario: An exported path in a class is relative to the component recipe
    Given class.example_component's task exports headers with incpaths += ["include/"]
    And "net/jolt.build" defines component "net" using class.example_component
    When the workspace evaluates component "net"
    Then task "net.library" exports headers with incpath "net/include"
