@DSL-042
Feature: The builtin rules' params whose values are a fixed set of names are enums, written without quotes
  As a recipe author
  I want to set a builtin param's named choice as a name
  So that builtin params are written like enum params of my own rules

  Background:
    Given the task "lib" uses rule.cxx.library with cxx.sources = ["a.cpp"]

  @DSL-042-S01
  Scenario: A builtin enum param is set with a bare name
    Given the task "lib" sets cxx.warnings = error
    When the user runs "jolt build lib"
    Then the compile of a.cpp gets -Wall -Wextra -Werror

  @DSL-042-S02
  Scenario: The quoted form is a type error that says to drop the quotes
    Given the task "lib" sets cxx.warnings = "all" at line 5 of lib/jolt.build
    When the user runs "jolt build lib"
    Then evaluation fails with an error at lib/jolt.build line 5 naming the expected type enum { default, all, error, strict } and the actual type string
    And the error says to write all without the quotes

  @DSL-042-S03
  Scenario: A name the param doesn't list is an error naming its names
    Given the task "lib" sets cxx.visibility = internal
    When the user runs "jolt build lib"
    Then evaluation fails with an error at that assignment naming cxx.visibility, internal and the names default and hidden

  @DSL-042-S04
  Scenario: A param whose values aren't all names stays a quoted string
    Given the task "lib" sets cxx.std = "c++23", cxx.c_std = "c17" and cxx.language = "c++"
    When the user runs "jolt build lib"
    Then the build succeeds and the compile of a.cpp gets -std=c++23

  @DSL-042-S05
  Scenario: A builtin preset sets an enum param
    Given the task "lib" uses preset.cxx.strict
    When the user runs "jolt inspect lib"
    Then cxx.warnings is strict, from preset.cxx.strict

  @DSL-042-S06
  Scenario: A request binds a builtin enum param by name
    Given the task "lib" declares param level: enum { default, all, error, strict } = default and sets cxx.warnings = level
    When the user runs "jolt build lib:level=all"
    Then the compile of a.cpp gets -Wall -Wextra and not -Werror

  @DSL-042-S07
  Scenario: jolt inspect --json shows the enum type and the value as a string
    Given the task "lib" sets cxx.warnings = all
    When the user runs "jolt inspect --json lib"
    Then the param cxx.warnings has the type "enum { default, all, error, strict }", the value "all" and the allowed values "default", "all", "error" and "strict"

  @DSL-042-S08
  Scenario: cxx.optimize takes off where it took "none"
    Given the task "lib" sets cxx.optimize = off
    When the user runs "jolt build lib"
    Then the compile of a.cpp gets -O0

  @DSL-042-S09
  Scenario: The old name none is no value of cxx.optimize
    Given the task "lib" sets cxx.optimize = "none"
    When the user runs "jolt build lib"
    Then evaluation fails with an error at that assignment naming the expected type enum { off, debug, speed, size } and the actual type string
