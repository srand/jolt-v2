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

  @DSL-020-S13
  Scenario: A task's = doesn't drop a final preset's += values
    Given the preset "abi" sets cxx.defines += ["ABI=2"]
    And the task "jolt.lib" also has use final preset.abi and cxx.defines = ["LIB"]
    When the task "jolt.lib" is evaluated
    Then its compile of "a.cpp" has the defines ["LIB", "ABI=2"]

  @DSL-020-S14
  Scenario: Setting with = an address a final preset sets with = is an error
    Given line 2 of "abi/jolt.build" is "  cxx.std = \"c++23\"", in the preset "abi"
    And line 10 of "jolt.build" is "  use final preset.abi" and line 12 is "  cxx.std = \"c++20\"", in the task "jolt.lib"
    When the task "jolt.lib" is evaluated
    Then evaluation fails with an error naming cxx.std, "abi/jolt.build" line 2, "jolt.build" line 10 and "jolt.build" line 12

  @DSL-020-S15
  Scenario: A final preset's = replaces a value set before it
    Given the preset "abi" sets cxx.std = "c++23"
    And the task "jolt.lib" has use preset.jolt.cxx and, after it, use final preset.abi
    When the task "jolt.lib" is evaluated
    Then evaluation succeeds without an error
    And its compile of "a.cpp" has std "c++23"

  @DSL-020-S16
  Scenario: A task derived from a task with a final preset can't replace its values
    Given the preset "abi" sets cxx.std = "c++23" on line 2 of "abi/jolt.build"
    And the task "jolt.lib" has use final preset.abi on line 10 of "jolt.build"
    And line 15 of "jolt.build" is "  cxx.std = \"c++20\"", in the task "jolt.lib.old : jolt.lib"
    When the task "jolt.lib.old" is evaluated
    Then evaluation fails with an error naming cxx.std, "abi/jolt.build" line 2, "jolt.build" line 10 and "jolt.build" line 15

  @DSL-020-S17
  Scenario: The += values of several final presets come last, in the order of their use lines
    Given the preset "abi" sets cxx.defines += ["ABI=2"] and the preset "hardening" sets cxx.defines += ["FORTIFY=3"]
    And the task "jolt.lib" has, in this order, use final preset.abi, use final preset.hardening and cxx.defines += ["LIB"]
    When the task "jolt.lib" is evaluated
    Then its compile of "a.cpp" has the defines ["LIB", "ABI=2", "FORTIFY=3"]

  @DSL-020-S18
  Scenario: A final preset in a use block applies after the block's own values
    Given the preset "abi" sets cxx.defines += ["ABI=2"]
    And the task "app" has a use rule.cxx.library block with the lines use final preset.abi, sources = ["a.cpp"] and defines = ["X"]
    When the task "app" is evaluated
    Then its compile of "a.cpp" has the defines ["X", "ABI=2"]

  @DSL-020-S19
  Scenario: Only a preset can be final
    Given line 9 of "jolt.build" is "  use final rule.cxx.library", in the task "jolt.lib"
    When the task "jolt.lib" is evaluated
    Then evaluation fails with an error naming "jolt.build" line 9 and saying that only a preset can be final

  @DSL-020-S20
  Scenario: A use block's = for a param a final preset sets is an error
    Given line 2 of "abi/jolt.build" is "  cxx.defines += [\"ABI=2\"]", in the preset "abi"
    And the task "jolt.lib" has use final preset.abi on line 10 of "jolt.build"
    And line 8 of "jolt.build", the use line of the task "jolt.lib", is "  use rule.cxx.library { defines = [\"LIB\"] }"
    When the task "jolt.lib" is evaluated
    Then evaluation fails with an error naming the param defines, "jolt.build" line 8, "abi/jolt.build" line 2 and "jolt.build" line 10

  @DSL-020-S21
  Scenario: An inherit statement that keeps a final preset's value from a rule is an error
    Given line 2 of "abi/jolt.build" is "  cxx.defines += [\"ABI=2\"]", in the preset "abi"
    And the task "jolt.lib" has use final preset.abi on line 10 of "jolt.build"
    And line 8 of "jolt.build", the use line of the task "jolt.lib", is "  use rule.cxx.library { inherit [std] }"
    When the task "jolt.lib" is evaluated
    Then evaluation fails with an error naming the param defines, "jolt.build" line 8, "abi/jolt.build" line 2 and "jolt.build" line 10

  @DSL-020-S22
  Scenario: A preset applied as final isn't applied again
    Given the preset "abi" sets cxx.std = "c++23" and cxx.defines += ["ABI=2"]
    And the task "jolt.lib" has, in this order, use final preset.abi and use preset.abi
    When the task "jolt.lib" is evaluated
    Then evaluation succeeds without an error
    And its compile of "a.cpp" has std "c++23" and the define "ABI=2" once
