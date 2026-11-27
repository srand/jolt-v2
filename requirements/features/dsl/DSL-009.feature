@DSL-009
Feature: Export named artifacts and read dependencies' artifacts
  As a developer
  I want my compiles to wait only for the headers they need
  So that dependent tasks build in parallel

  Background:
    Given the task "lib" uses rule.cxx.library and has export headers { incpaths = ["include"] }
    And the task "app" uses rule.cxx.executable and has requires = [lib]

  @DSL-009-S01
  Scenario: A consumer sees a dependency's exported fields
    When the task "app" is evaluated
    Then deps.headers.incpaths for "app" contains "lib/include"

  @DSL-009-S02
  Scenario: Compiles wait for headers, not for the archive
    Given no artifact of "lib" is cached
    When the user runs "jolt build app"
    Then a compile job of "app" starts before the archive job of "lib" has finished

  @DSL-009-S03
  Scenario: Headers are transitive
    Given the task "lib" has requires = [base]
    And the task "base" exports headers with incpaths ["include"]
    When the task "app" is evaluated
    Then deps.headers.incpaths for "app" contains "base/include"

  @DSL-009-S04
  Scenario: A private dependency is not passed up
    Given the task "lib" has requires = [private zlib]
    When the task "app" is evaluated
    Then deps.headers.incpaths for "app" doesn't contain any path of "zlib"

  @DSL-009-S05
  Scenario: A task's export values take the type the rule declares
    Given a rule with export headers { incpaths: list<path> = [] }
    And the task "lib" uses it and has export headers { incpaths = ["include"] }
    When the task "lib" is evaluated
    Then the incpaths of its headers artifact are the path "lib/include"

  @DSL-009-S06
  Scenario: A rule reads its own task's artifact
    Given the task "lib" has export headers { incpaths = ["include"] }
    When rule.cxx.library compiles "lib/src/a.cpp"
    Then the compile gets the include path "lib/include"
