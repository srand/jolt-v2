@DSL-017
Feature: Keep every recipe in one canonical format, enforced by the build
  As a recipe author or reviewer
  I want every recipe in one layout that a tool produces
  So that nobody argues about style or reviews whitespace

  @DSL-017-S01
  Scenario: jolt fmt rewrites a recipe into canonical format
    Given "app/jolt.build" contains:
      """
      task   app{
          use    rule.cxx.executable
        requires=[lib]
           cxx.sources = [ "main.cpp" ]
      }
      """
    When the user runs "jolt fmt app/jolt.build"
    Then "app/jolt.build" contains:
      """
      task app {
        use rule.cxx.executable
        requires    = [lib]
        cxx.sources = ["main.cpp"]
      }
      """

  @DSL-017-S02
  Scenario: An unformatted recipe fails the build
    Given line 3 of "app/jolt.build" is "  requires=[lib]"
    When the user runs "jolt build app"
    Then the build fails
    And the error names "app/jolt.build", line 3 and says to run "jolt fmt"

  @DSL-017-S03
  Scenario: A blank line ends an alignment run
    Given "lib/jolt.build" contains:
      """
      task lib {
        cxx.sources = glob("src/*.cpp")
        cxx.incpaths = ["include"]

        cxx.defines += ["X"]
      }
      """
    When the user runs "jolt fmt lib/jolt.build"
    Then "lib/jolt.build" contains:
      """
      task lib {
        cxx.sources  = glob("src/*.cpp")
        cxx.incpaths = ["include"]

        cxx.defines += ["X"]
      }
      """

  @DSL-017-S04
  Scenario: The author's line breaks in a list are kept
    Given "lib/jolt.build" contains:
      """
      task lib {
        cxx.sources = ["a.cpp", "b.cpp"]
        cxx.headers = [
          "a.h",
          "b.h"
        ]
      }
      """
    When the user runs "jolt fmt lib/jolt.build"
    Then "lib/jolt.build" contains:
      """
      task lib {
        cxx.sources = ["a.cpp", "b.cpp"]
        cxx.headers = [
          "a.h",
          "b.h",
        ]
      }
      """

  @DSL-017-S05
  Scenario: Comments and single blank lines are kept
    Given "lib/jolt.build" contains:
      """
      # The core library.
      task lib {
        # Sources.
        cxx.sources = ["a.cpp"]  # just one for now



        cxx.defines = ["X"]
      }
      """
    When the user runs "jolt fmt lib/jolt.build"
    Then "lib/jolt.build" contains:
      """
      # The core library.
      task lib {
        # Sources.
        cxx.sources = ["a.cpp"] # just one for now

        cxx.defines = ["X"]
      }
      """

  @DSL-017-S06
  Scenario: Formatting twice changes nothing
    Given a recipe that "jolt fmt" has formatted
    When the user runs "jolt fmt" again
    Then no file changes

  @DSL-017-S07
  Scenario: jolt fmt --check lists unformatted files without changing them
    Given "a/jolt.build" is in canonical format and "b/jolt.build" isn't
    When the user runs "jolt fmt --check"
    Then it prints "b/jolt.build" and not "a/jolt.build"
    And no file changes
    And the command exits with exit code 1

  @DSL-017-S08
  Scenario: A file with a syntax error is left unchanged
    Given "app/jolt.build" has a syntax error on line 2
    When the user runs "jolt fmt app/jolt.build"
    Then the error names "app/jolt.build" and line 2
    And "app/jolt.build" is unchanged
    And the command exits with exit code 1

  @DSL-017-S09
  Scenario: jolt fmt writes abstract tasks, final presets and let lines with single spaces
    Given "app/jolt.build" contains:
      """
      abstract   task app.common:app.base {
        use  final   preset.abi
        let   v="1"
        cxx.defines=["V=${v}"]
      }
      """
    When the user runs "jolt fmt app/jolt.build"
    Then "app/jolt.build" contains:
      """
      abstract task app.common : app.base {
        use final preset.abi
        let v = "1"
        cxx.defines = ["V=${v}"]
      }
      """

  @DSL-017-S10
  Scenario: jolt fmt rewrites the old keyword provides to provide
    Given line 11 of "build/rules/pb.rules" is "  provides sources += outputs(\".pb.cc\")"
    When the user runs "jolt fmt build/rules/pb.rules"
    Then line 11 of "build/rules/pb.rules" is "  provide sources += outputs(\".pb.cc\")"
    And no other line of the file changes

  @DSL-017-S11
  Scenario: A rules file with the old keyword provides fails the build until it is formatted
    Given line 11 of "build/rules/pb.rules" is "  provides sources += outputs(\".pb.cc\")"
    When the user runs "jolt build app"
    Then the build fails
    And the error names "build/rules/pb.rules", line 11 and says to run "jolt fmt"

  @DSL-017-S12
  Scenario: A remote include that isn't in canonical format still builds
    Given jolt.workspace includes a remote workspace by url and sha256 (DSL-024), whose "rules/pb.rules" has the line "  provides sources += outputs(\".pb.cc\")"
    And the task "api" of the workspace uses rule.pb of that include
    When the user runs "jolt build api"
    Then the build doesn't fail for the format of "rules/pb.rules"
    And rule.pb provides sources as with provide
