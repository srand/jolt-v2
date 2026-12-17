@DSL-001
Feature: Parse recipe files and report syntax errors with their location
  As a recipe author
  I want syntax errors to point at the exact place to fix
  So that a broken recipe is quick to repair

  @DSL-001-S01
  Scenario: A well-formed recipe parses
    Given "app/jolt.build" contains:
      """
      # The application
      task app {
        cxx.sources = ["main.cpp"]
        cxx.defines = { LEVEL = "2" }
      }
      """
    When the user runs "jolt build app"
    Then no syntax error is reported for "app/jolt.build"

  @DSL-001-S02
  Scenario: A syntax error names the file, line and column
    Given line 3 of "app/jolt.build" is "  cxx.sources = [\"main.cpp\""
    When the user runs "jolt build app"
    Then the build fails
    And the error names "app/jolt.build", line 3 and the column where "]" was expected

  @DSL-001-S03
  Scenario: Syntax errors from several recipes are reported together
    Given "a/jolt.build" and "b/jolt.build" each contain a syntax error
    And the parse of "b/jolt.build" is running when the parse of "a/jolt.build" fails
    When the user runs "jolt build"
    Then the build fails
    And the errors for both "a/jolt.build" and "b/jolt.build" are reported

  @DSL-001-S04
  Scenario: A rule may not be defined in a recipe
    Given "app/jolt.build" contains a block "rule mine { }" on line 7
    When the user runs "jolt build app"
    Then the build fails
    And the error names "app/jolt.build", line 7 and says rules belong in a .rules file

  @DSL-001-S05
  Scenario: Two statements on one line are an error
    Given line 2 of "app/jolt.build" is "  cxx.sources = [\"main.cpp\"]  cxx.defines = [\"X\"]"
    When the user runs "jolt build app"
    Then the build fails
    And the error names "app/jolt.build", line 2 and the column of "cxx.defines", and says each statement needs its own line

  @DSL-001-S06
  Scenario: An unknown escape in a string is a syntax error
    Given line 3 of "app/jolt.build" is:
      """
        cxx.defines = ["A\qB"]
      """
    When the user runs "jolt build app"
    Then the build fails
    And the error names "app/jolt.build", line 3 and the column of "\q", and the escapes \", \\, \n, \t and \$

  @DSL-001-S07
  Scenario: A map key is a name, with "-" between its characters, or a string
    When a recipe evaluates { protoc-gen-cpp = "a", "x.y" = "b", "for" = "c" }
    Then the value is a map with the keys "for", "protoc-gen-cpp" and "x.y"

  @DSL-001-S08
  Scenario: A dotted map key written as a name is a syntax error
    Given line 4 of "app/jolt.build" is:
      """
        cxx.defines = ["X"] + [for k in { a.b = "1" }: k]
      """
    When the user runs "jolt build app"
    Then the build fails
    And the error names "app/jolt.build", line 4 and the column of ".", and says "=" was expected after "a"

  @DSL-001-S09
  Scenario: Escapes work in a quoted map key
    When a recipe evaluates { "a\"b" = "1" }
    Then the value is a map with the one key a"b

  @DSL-001-S10
  Scenario: An interpolation in a map key is a syntax error
    Given line 4 of "app/jolt.build" is:
      """
        cxx.defines = [for k in { "lib${name}" = "1" }: k]
      """
    When the user runs "jolt build app"
    Then the build fails
    And the error names "app/jolt.build", line 4 and the column of the key, and says that a computed key is written with a map comprehension
