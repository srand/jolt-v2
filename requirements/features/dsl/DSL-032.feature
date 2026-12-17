@DSL-032
Feature: Apply presets shipped with Jolt, such as preset.release and preset.debug, without defining them in the workspace
  As a recipe writer
  I want common build profiles shipped with Jolt
  So that one line gives every language of a configuration its release or debug settings

  Background:
    Given "jolt.workspace" defines the configurations "debug" and "release"
    And the workspace has a C++ executable "app" and a Rust executable "tool"

  @DSL-032-S01
  Scenario: A configuration applies preset.release to every task
    Given the config block of "release" holds "use preset.release"
    When the user runs "jolt build app@release tool@release"
    Then app's compiles get -O2 and -DNDEBUG and no -g, and tool is built with cargo's release profile

  @DSL-032-S02
  Scenario: preset.debug compiles with debug information
    Given the config block of "debug" holds "use preset.debug"
    When the user runs "jolt build app@debug tool@debug"
    Then app's compiles get -Og and -g, and tool is built with cargo's dev profile

  @DSL-032-S03
  Scenario: A task overrides a preset's value
    Given the task "app" applies preset.release_debug_info and sets cxx.optimize = "size"
    When the user runs "jolt build app@release"
    Then app's compiles get -Os, -g and -DNDEBUG

  @DSL-032-S04
  Scenario: Values of a family the task doesn't use are ignored
    Given a task "notes" that only uses rule.archive applies preset.release
    When the user runs "jolt build notes@release"
    Then the build succeeds

  @DSL-032-S05
  Scenario: A workspace preset may not take a builtin name
    Given line 3 of "jolt.build" defines "preset release { cxx.optimize = \"speed\" }"
    When the user runs "jolt build app"
    Then the build fails with an evaluation error naming preset.release, "jolt.build" line 3 and the builtin preset

  @DSL-032-S06
  Scenario: A workspace preset may not use a builtin family's prefix
    Given line 5 of "jolt.build" defines "preset cxx.mine { cxx.std = \"c++26\" }"
    When the user runs "jolt build app"
    Then the build fails with an evaluation error naming preset.cxx.mine, "jolt.build" line 5 and the family cxx
