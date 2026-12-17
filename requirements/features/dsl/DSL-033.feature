@DSL-033
Feature: Declare optional values with T? types and the literal none
  As a recipe or rule author
  I want params and lets that may hold no value
  So that I don't invent sentinels and can clear a value a preset gave

  Background:
    Given a workspace rule "gen" declares param header: path? = none
    And its body is for each h in header != none ? [header] : [] { job { inputs = [h] outputs = ["x.txt"] run = ["${host.sh}", "-c", "cp ${h} ${out}/x.txt"] } }

  @DSL-033-S01
  Scenario: An optional param at its default none declares no job
    Given the task "t" uses rule.gen without setting gen.header
    When the user runs "jolt build t"
    Then the build succeeds and runs no job of t

  @DSL-033-S02
  Scenario: An optional param with a value is used as that value
    Given the task "t" sets gen.header = "h.txt"
    When the user runs "jolt build t"
    Then one job runs and writes x.txt with the content of h.txt

  @DSL-033-S03
  Scenario: Assigning none clears a value a preset gave
    Given the preset "with_header" sets gen.header = "h.txt"
    And the task "t" uses preset.with_header and then sets gen.header = none
    When the user runs "jolt build t"
    Then the build succeeds and runs no job of t

  @DSL-033-S04
  Scenario: none for a type that isn't optional is a type error
    Given the task "t" uses rule.cxx.library and sets cxx.name = none
    When the user runs "jolt build t"
    Then evaluation fails with an error at that assignment naming the expected type string and none

  @DSL-033-S05
  Scenario: Using a value that is none in a string is an error
    Given a rule whose job runs ["echo", "${header}"] with header: path? = none
    When the user runs "jolt build t" for a task using it with header unset
    Then evaluation fails with an error naming the location of the interpolation and saying the value is none

  @DSL-033-S06
  Scenario: ?? gives a fallback for none
    Given a let name: string = suffix ?? "default" where suffix: string? = none
    When the user runs "jolt inspect t"
    Then name is "default"

  @DSL-033-S07
  Scenario: An optional type inside a list is an error
    Given a rule declares param files: list<path?> = []
    When the user runs "jolt build t"
    Then evaluation fails with an error naming list<path?> and its location

  @DSL-033-S08
  Scenario: none is a reserved word
    Given a rule body holds let none = 1
    When the user runs "jolt build t"
    Then evaluation fails with an error naming none and its location

  @DSL-033-S09
  Scenario: A bare-metal configuration may write os = none
    Given the configuration "mcu" sets os = none and the configuration "mcu2" is the same with os = "none"
    When the user runs "jolt inspect fw@mcu" and "jolt inspect fw@mcu2"
    Then both show os "none" and the same fingerprints for fw's jobs

  @DSL-033-S10
  Scenario: none on the command line binds none to an optional param
    Given the task "app" declares param pch: path? = "src/pch.hpp"
    When the user runs "jolt build app:pch=none"
    Then the task instance is shown as app+pch=none and its compiles use no precompiled header

  @DSL-033-S11
  Scenario: none and the empty string are different task instances
    Given the task "t" declares param suffix: string? = none
    When the user runs "jolt build t" and then "jolt build \"t:suffix=''\""
    Then the second build is a different task instance and its jobs run, not found in the cache

  @DSL-033-S12
  Scenario: jolt inspect --json shows none as null
    Given the task "t" uses rule.gen without setting gen.header
    When the user runs "jolt inspect --json t"
    Then the param gen.header has the value null

  @DSL-033-S13
  Scenario: A Python job gets none as None
    Given a workspace rule "gen" with "param header: string? = none" whose job runs python { print(params.header is None) }
    And the task "t" uses rule.gen without setting gen.header
    When the user runs "jolt build t"
    Then the job prints "True"
