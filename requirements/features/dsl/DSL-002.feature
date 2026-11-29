@DSL-002
Feature: Check types during evaluation
  As a recipe author
  I want type mistakes reported where I made them
  So that I don't find them through a wrong build

  @DSL-002-S01
  Scenario: A value of the wrong type is rejected
    Given a task "lib" that uses a rule whose param "sources" has type list<path>
    And line 4 of "lib/jolt.build" is "  cxx.sources = true"
    When the user runs "jolt build lib"
    Then the build fails
    And the error names "lib/jolt.build", line 4, the expected type "list<path>" and the actual type "bool"

  @DSL-002-S02
  Scenario: Paths are relative to the file they are written in
    Given "lib/jolt.build" sets sources to ["src/a.cpp"]
    When the task "lib" is evaluated
    Then its sources are the workspace path "lib/src/a.cpp"

  @DSL-002-S03
  Scenario: A path that escapes the workspace is rejected
    Given line 5 of "lib/jolt.build" is "  cxx.sources = [\"../../outside.cpp\"]"
    And "lib" is directly below the workspace root
    When the user runs "jolt build lib"
    Then the build fails
    And the error names the path "../../outside.cpp" and "lib/jolt.build" line 5

  @DSL-002-S04
  Scenario Outline: Path members
    Given a path value "src/net/socket.cpp"
    When a recipe reads its member "<member>"
    Then the value is "<value>"

    Examples:
      | member | value      |
      | stem   | socket     |
      | ext    | .cpp       |
      | name   | socket.cpp |
      | dir    | src/net    |

  @DSL-002-S05
  Scenario: A path default of a builtin rule is relative to the task's recipe directory
    Given "third_party/top/jolt.build" defines a task "top" that uses rule.cmake without setting cmake.srcdir
    And "third_party/top/CMakeLists.txt" is a CMake project
    When the user runs "jolt build top"
    Then the build succeeds, configuring the project in "third_party/top"
