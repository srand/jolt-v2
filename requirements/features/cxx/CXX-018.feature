@CXX-018
Feature: Keep only the debug information a traceback needs
  As a C/C++ developer
  I want optimized programs whose tracebacks name functions, files and lines
  So that a hung or crashing program in production can be diagnosed without shipping full debug information

  Background:
    Given a workspace with the configuration "linux-amd64-gcc" as its default
    And "app/jolt.build" defines a task "app" that uses rule.cxx.executable with cxx.sources = ["main.cpp"], a go++ program whose function "wait_forever" in main.cpp line 12 blocks

  @CXX-018-S01
  Scenario: A release_traceback program names functions, files and lines on SIGQUIT
    Given "app" has "use preset.cxx.release_traceback"
    When the user builds "app", runs ".jolt/out/linux-amd64-gcc/app/bin/app" and sends it SIGQUIT while it waits
    Then its traceback names the function "wait_forever" and "main.cpp:12"
    And the compile of "main.cpp" ran with "-O2" and "-g1" and without "-g"

  @CXX-018-S02
  Scenario: Line tables are smaller than full debug information
    Given "app" built once with "use preset.cxx.release_debug_info" and once with "use preset.cxx.release_traceback"
    When the user compares the two programs' debug sections
    Then those of the release_traceback program are smaller, and hold no information about local variables

  @CXX-018-S03
  Scenario: clang keeps line tables only
    When the user builds "app@linux-amd64-clang" with "use preset.cxx.release_traceback"
    Then the compile of "main.cpp" ran with "-gline-tables-only" and without "-g"

  @CXX-018-S04
  Scenario: min_size_traceback optimizes for size and keeps line tables
    Given "app" has "use preset.cxx.min_size_traceback"
    When the user builds "app"
    Then the compile of "main.cpp" ran with "-Os", "-g1" and "-DNDEBUG"

  @CXX-018-S05
  Scenario: preset.cxx.traceback changes an earlier preset to keep line tables, and a later one changes it back
    Given a configuration "rel" whose config block has "use preset.cxx.release" and then "use preset.cxx.traceback", and a configuration "dbg" whose config block has "use preset.cxx.traceback" and then "use preset.cxx.debug"
    When the user builds "app@rel" and "app@dbg"
    Then the compile of "main.cpp" in "rel" ran with "-O2", "-DNDEBUG" and "-g1"
    And the compile of "main.cpp" in "dbg" ran with "-g" and without "-g1"

  @CXX-018-S06
  Scenario: debug_level is ignored without debug information, and with msvc lines are full
    Given "app" sets cxx.debug_level = "lines" and cxx.debug_info = false
    When the user builds "app" and "app@windows-amd64-msvc" with cxx.debug_info = true
    Then the first compile ran with no -g option and no error
    And the msvc compile ran with "/Z7" and its link with "/DEBUG"
