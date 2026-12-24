@DSL-041
Feature: Declare a param or let whose values are a fixed set of names with the type enum { a, b, ... }
  As a recipe or rule author
  I want a param's named choices to be its type
  So that recipes write them as names and a wrong one is an error naming the choices

  Background:
    Given a workspace rule "lint" declares param warnings: enum { default, all, extra } = default
    And its job runs ["${host.sh}", "-c", "echo -W${warnings} > ${out}/flags.txt"] with outputs = ["flags.txt"]

  @DSL-041-S01
  Scenario: An enum param takes one of its names, written bare
    Given the task "t" uses rule.lint and sets lint.warnings = extra
    When the user runs "jolt build t"
    Then the build succeeds and flags.txt holds "-Wextra"

  @DSL-041-S02
  Scenario: An enum param at its default has the default's name
    Given the task "t" uses rule.lint without setting lint.warnings
    When the user runs "jolt build t"
    Then the build succeeds and flags.txt holds "-Wdefault"

  @DSL-041-S03
  Scenario: A name the type doesn't list is an error naming the type's names
    Given the task "t" uses rule.lint and sets lint.warnings = pedantic at line 4 of t/jolt.build
    When the user runs "jolt build t"
    Then evaluation fails with an error at t/jolt.build line 4 naming lint.warnings, pedantic and the names default, all and extra

  @DSL-041-S04
  Scenario: A string where an enum value is expected is a type error with a hint
    Given the task "t" uses rule.lint and sets lint.warnings = "extra"
    When the user runs "jolt build t"
    Then evaluation fails with an error at that assignment naming the expected type enum { default, all, extra } and the actual type string
    And the error says to write extra without the quotes

  @DSL-041-S05
  Scenario: A request binds an enum param by name
    Given the task "t" declares param level: enum { default, all, extra } = default and sets lint.warnings = level
    When the user runs "jolt build t:level=all"
    Then the task instance is shown as t:level=all and flags.txt holds "-Wall"

  @DSL-041-S06
  Scenario: A request with a name the type doesn't list is an error
    Given the task "t" declares param level: enum { default, all, extra } = default
    When the user runs "jolt build t:level=pedantic"
    Then the build fails with an error naming the parameter level, the value pedantic and the names default, all and extra

  @DSL-041-S07
  Scenario: A switch on an enum value takes its names as case values
    Given a workspace rule "pick" declares param warnings: enum { default, all, extra } = default
    And its body is a switch on warnings whose case all, extra declares a job that writes "strict" to mode.txt and whose default declares one that writes "lax"
    And the task "t" uses rule.pick and sets pick.warnings = all
    When the user runs "jolt build t"
    Then mode.txt holds "strict"

  @DSL-041-S08
  Scenario: A case value that isn't a name of the subject's type is an error
    Given a workspace rule whose body holds switch warnings { case pedantic { } } with warnings: enum { default, all, extra }
    When the user runs "jolt build t" for a task using it
    Then evaluation fails with an error naming pedantic, the subject warnings and the location of the case

  @DSL-041-S09
  Scenario: Enum names have no order
    Given a workspace rule whose body holds let strict = warnings >= all with warnings: enum { default, all, extra }
    When the user runs "jolt build t" for a task using it
    Then evaluation fails with a type error at the location of >=

  @DSL-041-S10
  Scenario: An enum name is that value even when a local has the same name
    Given the task "t" uses rule.lint and holds let all = "something else" before lint.warnings = all
    When the user runs "jolt build t"
    Then the build succeeds and flags.txt holds "-Wall"

  @DSL-041-S11
  Scenario Outline: A malformed enum type is an error at the type
    Given a workspace rule declares param p: <type>
    When the user runs "jolt build t" for a task using it
    Then evaluation fails with an error at the type's location naming <named>

    Examples:
      | type                         | named                         |
      | enum {}                      | the type, which lists no name |
      | enum { all, all }              | all                           |
      | enum { all, none }             | none as a reserved word       |
      | enum { all, extra } in [all]   | in, which an enum doesn't take |

  @DSL-041-S12
  Scenario: A list of enum values checks each element
    Given a workspace rule declares param checks: list<enum { address, undefined, thread }> = []
    And the task "t" sets checks = [address, memory]
    When the user runs "jolt build t"
    Then evaluation fails with an error at memory naming checks, memory and the names address, undefined and thread

  @DSL-041-S13
  Scenario: jolt inspect --json shows an enum value as a string and the type as written
    Given the task "t" uses rule.lint and sets lint.warnings = extra
    When the user runs "jolt inspect --json t"
    Then the param lint.warnings has the value "extra", the type "enum { default, all, extra }" and the allowed values "default", "all" and "extra"

  @DSL-041-S14
  Scenario: A configuration's own attribute holds an enum value that a task passes to a param
    Given the configuration "quiet" sets level = default and the configuration "loud" sets level = extra
    And the task "t" uses rule.lint and sets lint.warnings = config.level
    When the user runs "jolt build t@loud"
    Then the build succeeds and flags.txt holds "-Wextra"

  @DSL-041-S15
  Scenario: A switch on a configuration's attribute takes the names its configurations give it
    Given the configuration "quiet" sets level = default and the configuration "loud" sets level = extra
    And the task "t" has switch config.level { case extra { ... } case all { ... } }
    When the user runs "jolt build t@loud"
    Then evaluation fails with an error at all naming all, config.level and the names default and extra

  @DSL-041-S18
  Scenario: Comparing a configuration's attribute with a name no configuration gives it is an error
    Given the configuration "quiet" sets level = default and the configuration "loud" sets level = extra
    And the task "t" uses rule.lint and sets lint.warnings = config.level == exta ? extra : all
    When the user runs "jolt build t@loud"
    Then evaluation fails with an error at exta naming exta and the names default and extra

  @DSL-041-S16
  Scenario: A configuration's attribute holds a list of enum values
    Given a workspace rule declares param checks: list<enum { address, undefined, thread }> = []
    And the configuration "checked" sets checks = [address, thread]
    And the task "t" uses that rule and sets its checks = config.checks
    When the user runs "jolt build t@checked"
    Then the build succeeds and the rule's job gets address and thread

  @DSL-041-S17
  Scenario: A configuration's name that the param's type doesn't list is an error naming the type's names
    Given the configuration "loudest" sets level = everything
    And the task "t" uses rule.lint and sets lint.warnings = config.level
    When the user runs "jolt build t@loudest"
    Then evaluation fails with an error naming everything and the names default, all and extra
