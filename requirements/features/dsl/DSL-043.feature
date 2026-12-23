@DSL-043
Feature: Limit the values of an int param with a range, as in param repeat: int in 1..
  As a recipe or rule author
  I want to declare the limits of an int param on the param
  So that a value outside them is an error where the value was given, naming the limits

  Background:
    Given "lib/jolt.build" contains:
      """
      task lib {
        param jobs: int in 1..64 = 4
        param level: int in ..9 = 6
        param retries: int? in 1.. = none
      }
      """
    And "rules/gen.rules" defines rule gen.run, whose line 2 is "  param repeat: int in 1.. = 1"

  @DSL-043-S01
  Scenario Outline: A value within the range is accepted, both ends included
    When the user runs "jolt build lib:<binding>"
    Then the build has a task instance of "lib" with <param> = <value>

    Examples:
      | binding     | param   | value |
      | jobs=1      | jobs    | 1     |
      | jobs=64     | jobs    | 64    |
      | level=0     | level   | 0     |
      | level=9     | level   | 9     |
      | retries=1   | retries | 1     |
      | retries=500 | retries | 500   |

  @DSL-043-S02
  Scenario Outline: A value outside the range given in a request is an error naming the limit
    When the user runs "jolt build lib:<binding>"
    Then the build fails
    And the error names the parameter "<param>" of "lib", the value <value> and the limit "<limit>"

    Examples:
      | binding   | param   | value | limit        |
      | jobs=0    | jobs    | 0     | from 1 to 64 |
      | jobs=65   | jobs    | 65    | from 1 to 64 |
      | level=10  | level   | 10    | at most 9    |
      | retries=0 | retries | 0     | at least 1   |

  @DSL-043-S03
  Scenario: A value outside the range given in a requires entry is an error at that value
    Given line 4 of "app/jolt.build" is "  requires = [lib { jobs = 65 }]"
    When the user runs "jolt build app"
    Then the build fails
    And the error names "app/jolt.build" line 4 at the column of "65", the parameter "jobs", the value 65 and the limit "from 1 to 64"
    And the language server shows that error at "app/jolt.build" line 4, not at the declaration of jobs in "lib/jolt.build"

  @DSL-043-S04
  Scenario: A default outside the range is an error at the default
    Given line 2 of "lib/jolt.build" is "  param jobs: int in 1..64 = 128"
    When the user runs "jolt build lib"
    Then the build fails
    And the error names "lib/jolt.build" line 2 at the column of "128", the parameter "jobs", the value 128 and the limit "from 1 to 64"

  @DSL-043-S05
  Scenario: A -d value outside the range ends the command before any task instance is instantiated
    When the user runs "jolt build -d lib:jobs=0 lib"
    Then the command exits with exit code 2
    And no task instance is instantiated
    And the error names the option "-d lib:jobs=0" and the limit "from 1 to 64"

  @DSL-043-S06
  Scenario: none isn't checked against the range of an optional param
    When the user runs "jolt build lib:retries=none"
    Then the build has a task instance of "lib" with retries = none

  @DSL-043-S07
  Scenario: A rule param's value outside the range, set in task scope, is an error at that assignment
    Given "gen/jolt.build" defines task gen with use rule.gen.run
    And line 3 of "gen/jolt.build" is "  gen.repeat = 0"
    When the user runs "jolt build gen"
    Then evaluation fails with an error at "gen/jolt.build" line 3, not at a line of "rules/gen.rules"
    And the error names the task "gen", the param "gen.repeat", the value 0 and the limit "at least 1"

  @DSL-043-S08
  Scenario: A rule param's value outside the range, set in the use block, is an error at that assignment
    Given "gen/jolt.build" defines task gen, whose line 3 is "  use rule.gen.run { repeat = 0 }"
    When the user runs "jolt build gen"
    Then evaluation fails with an error at "gen/jolt.build" line 3 at the column of "0"
    And the error names the task "gen", the param "repeat", the value 0 and the limit "at least 1"

  @DSL-043-S09
  Scenario Outline: A range that can't be one is an error of the declaration
    Given line 2 of "lib/jolt.build" is "  param jobs: <declaration>"
    When the user runs "jolt build lib"
    Then evaluation fails with an error naming the param "jobs" and "lib/jolt.build" line 2
    And the error <detail>

    Examples:
      | declaration             | detail                                                             |
      | int in 9..0 = 4         | names the bounds 9 and 0                                           |
      | string in 1..9 = "4"    | names the type string and says that a range is for an int param    |
      | size in 1..9 = 4 MiB    | names the type size and says that a range is for an int param      |
      | list<int> in 1..9 = [4] | names the type list<int> and says that a range is for an int param |

  @DSL-043-S10
  Scenario Outline: A malformed range, or a range outside a param's declaration, is a syntax error
    Given line 2 of "lib/jolt.build" is "<line>"
    When the user runs "jolt build lib"
    Then the build fails with a syntax error naming "lib/jolt.build" line 2

    Examples:
      | line                       |
      | param jobs: int in .. = 4  |
      | param jobs: int in 1..cpus |
      | let small = level in 1..9  |

  @DSL-043-S11
  Scenario: A range with equal bounds allows that one value
    Given line 2 of "lib/jolt.build" is "  param jobs: int in 4..4 = 4"
    When the user runs "jolt build lib:jobs=5"
    Then the build fails
    And the error names the parameter "jobs", the value 5 and the limit "from 4 to 4"

  @DSL-043-S12
  Scenario: A derived task declares an inherited param again with another range
    Given "lib/jolt.build" also contains:
      """
      task biglib : lib {
        param jobs: int in 1..256 = 4
      }
      """
    When the user runs "jolt build biglib:jobs=128 lib:jobs=128"
    Then the build fails
    And the error names the parameter "jobs" of "lib", the value 128 and the limit "from 1 to 64"
    And no error names "biglib"

  @DSL-043-S13
  Scenario: A switch case value outside the subject's range is an error
    Given the task "lib" also has, on line 6, "  switch level { case 12 { } }"
    When the user runs "jolt build lib"
    Then evaluation fails with an error naming the value 12, the subject "level" and "lib/jolt.build" line 6

  @DSL-043-S14
  Scenario: jolt inspect shows the range of a task's param
    When the user runs "jolt inspect lib"
    Then the output shows the parameters as "jobs: int in 1..64 = 4", "level: int in ..9 = 6" and "retries: int? in 1.. = none"
    And the language server's hover over jobs in "lib/jolt.build" shows "int in 1..64"

  @DSL-043-S15
  Scenario: jolt inspect --json gives the bounds as min and max
    When the user runs "jolt inspect --json lib"
    Then the parameter jobs in the output has "min" 1 and "max" 64, and no "allowed"
    And the parameter level has "max" 9 and no "min"
    And the parameter retries has "min" 1 and no "max"
    And the output is valid against "contracts/inspect.schema.json"

  @DSL-043-S16
  Scenario: jolt fmt writes a range without white space around ..
    Given line 2 of "lib/jolt.build" is "  param jobs: int in 1 .. 64 = 4"
    When the user runs "jolt fmt lib/jolt.build"
    Then line 2 of "lib/jolt.build" is "  param jobs: int in 1..64 = 4"

  @DSL-043-S17
  Scenario: jolt inspect shows the range of a rule's param
    When the user runs "jolt inspect rule.gen.run"
    Then the output shows the param as "repeat: int in 1.. = 1"
