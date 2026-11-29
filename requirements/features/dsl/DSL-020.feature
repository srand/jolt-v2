@DSL-020
Feature: Define a group of values once with preset and apply it to several tasks with use preset
  As a recipe author
  I want to keep shared settings such as C++ flags in one preset
  So that changing them once changes every task that uses them

  Background:
    Given "jolt.build" contains:
      """
      preset jolt.cxx {
        cxx.std      = "c++26"
        cxx.optimize = "speed"
        cxx.flags    = ["-freflection"]
      }

      task jolt.lib {
        use rule.cxx.library
        use preset.jolt.cxx
        cxx.sources = ["a.cpp"]
      }

      task jolt.cli {
        use rule.cxx.executable
        use preset.jolt.cxx
        cxx.sources = ["main.cpp"]
        cxx.flags  += ["-pedantic"]
      }
      """

  @DSL-020-S01
  Scenario: Tasks get the preset's values
    When the task "jolt.lib" is evaluated
    Then its compile of "a.cpp" has std "c++26", optimize "speed" and the flags ["-freflection"]

  @DSL-020-S02
  Scenario: A task's own values replace or append to the preset's
    When the task "jolt.cli" is evaluated
    Then its compile of "main.cpp" has the flags ["-freflection", "-pedantic"]

  @DSL-020-S03
  Scenario: A preset isn't a task
    When the user runs "jolt build jolt.cxx"
    Then the build fails before any job runs
    And the error says there is no task named "jolt.cxx"
    And "jolt list" doesn't show "jolt.cxx"

  @DSL-020-S04
  Scenario: Changing a preset rebuilds the tasks that use it
    Given "jolt.lib" and "jolt.cli" have been built
    And the preset "jolt.cxx" sets cxx.optimize = "size"
    When the user runs "jolt build jolt.lib jolt.cli"
    Then the compiles of "a.cpp" and "main.cpp" run again, with new fingerprints

  @DSL-020-S05
  Scenario: A preset used from another directory keeps its paths
    Given the preset "jolt.cxx" also sets cxx.incpaths = ["include"]
    And "third_party/jolt.build" has a task "gopp" with use rule.cxx.library and use preset.jolt.cxx
    When the task "gopp" is evaluated
    Then its compiles get the include path "include", relative to the workspace root, not "third_party/include"

  @DSL-020-S06
  Scenario: Presets apply in order and can use presets
    Given a preset "jolt.strict" with use preset.jolt.cxx and cxx.flags += ["-Werror"]
    And "jolt.lib" uses preset.jolt.strict instead of preset.jolt.cxx
    When the task "jolt.lib" is evaluated
    Then its compile of "a.cpp" has std "c++26" and the flags ["-freflection", "-Werror"]

  @DSL-020-S07
  Scenario: An unknown preset is an error
    Given "jolt.lib" has use preset.jolt.cxxx on line 9
    When the task "jolt.lib" is evaluated
    Then evaluation fails with an error naming "preset.jolt.cxxx" and "jolt.build" line 9

  @DSL-020-S08
  Scenario: Two presets with the same name are an error
    Given "lib/jolt.build" also defines preset jolt.cxx on line 1
    When the user runs "jolt build jolt.lib"
    Then the build fails before any job runs
    And the error names "jolt.build" line 1 and "lib/jolt.build" line 1

  @DSL-020-S09
  Scenario: A preset value no rule of the task declares is ignored
    Given the preset "jolt.cxx" also sets cxx_sdt = "c++23", which no rule declares
    When the task "jolt.lib" is evaluated
    Then evaluation succeeds without an error
    And its compile of "a.cpp" has std "c++26"

  @DSL-020-S10
  Scenario: A preset holds only values
    Given the preset "jolt.cxx" also has use rule.cxx.library
    When the user runs "jolt build jolt.lib"
    Then the build fails before any job runs
    And the error names the use rule line and its location

  @DSL-020-S11
  Scenario: A preset in a use block applies to that rule only
    Given the preset "jolt.std" sets cxx.std = "c++26"
    And the task "app" has a use rule.cxx.library block with the lines use preset.jolt.std and sources = ["a.cpp"]
    And has use rule.cxx.executable { sources = ["main.cpp"] }, and sets no cxx.std
    When the task "app" is evaluated
    Then its compile of "a.cpp" has std "c++26"
    And its compile of "main.cpp" has std "c++20", the default of the param std

  @DSL-020-S12
  Scenario: A preset value of another family is ignored in a use block
    Given the preset "mixed" sets cxx.std = "c++26" and cmake.shared = true
    And the task "jolt.lib" has a use rule.cxx.library block with the lines use preset.mixed and sources = ["a.cpp"]
    When the task "jolt.lib" is evaluated
    Then evaluation succeeds without an error
    And its compile of "a.cpp" has std "c++26"
