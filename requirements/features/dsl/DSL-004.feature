@DSL-004
Feature: Define tasks with typed parameters and unique names
  As a recipe author
  I want tasks with parameters that can be bound
  So that one recipe serves several variants

  Background:
    Given "lib/jolt.build" contains:
      """
      task lib {
        param debug: bool = false
        param backend: string in ["epoll", "iocp"]
      }
      """

  @DSL-004-S01
  Scenario: Parameters are bound from the command line
    When the user runs "jolt build lib:backend=epoll,debug=true"
    Then the build has a task instance of "lib" with debug = true and backend = "epoll"

  @DSL-004-S02
  Scenario: An unbound parameter without a default is an error
    When the user runs "jolt build lib"
    Then the build fails
    And the error names the task "lib" and the parameter "backend"

  @DSL-004-S03
  Scenario: A value outside the allowed values is an error
    When the user runs "jolt build lib:backend=kqueue"
    Then the build fails
    And the error names the parameter "backend", the value "kqueue" and the allowed values "epoll" and "iocp"

  @DSL-004-S04
  Scenario: Duplicate task names are an error
    Given "other/jolt.build" also defines a task "lib" on line 2
    When the user runs "jolt build"
    Then the build fails
    And the error names "lib/jolt.build" line 1 and "other/jolt.build" line 2

  @DSL-004-S05
  Scenario: The same task instance reached twice is built once
    Given tasks "app" and "tool" both require "lib" with backend = "epoll"
    When the user runs "jolt build app tool"
    Then the build has exactly one task instance of "lib"

  @DSL-004-S06
  Scenario: A dotted task name is required and built by its full name
    Given "cli/jolt.build" defines task jolt.cli with requires = [jolt.lib]
    And "lib/jolt.build" defines task jolt.lib
    When the user runs "jolt build jolt.cli"
    Then the task instances "jolt.cli@linux-amd64-gcc" and "jolt.lib@linux-amd64-gcc" are built

  @DSL-004-S07
  Scenario: A task name may hold letters, digits and underscores
    Given "gen/jolt.build" defines task gopp.protoc_gen_gopp
    When the user runs "jolt build gopp.protoc_gen_gopp"
    Then the task "gopp.protoc_gen_gopp" is built

  @DSL-004-S08
  Scenario: A hyphen in a task name is an error
    Given line 1 of "net/jolt.build" is "task net-utils {"
    When the user runs "jolt build lib"
    Then evaluation fails with an error naming "net-utils", the part "net-utils" and "net/jolt.build" line 1

  @DSL-004-S09
  Scenario: A part of a name that starts with a digit is an error
    Given line 1 of "gfx/jolt.build" is "task gfx.2d {"
    When the user runs "jolt build lib"
    Then evaluation fails with an error naming "gfx.2d", the part "2d" and "gfx/jolt.build" line 1

  @DSL-004-S10
  Scenario: A task name a class generates must follow the rule
    Given "classes/lib.classes" has class library with the task block "task ${name}.test { ... }" on line 4
    And line 1 of "net/jolt.build" is "component net-utils {", which uses class.library
    When the user runs "jolt build lib"
    Then evaluation fails with an error naming "net-utils.test", "net/jolt.build" line 1 and "classes/lib.classes" line 4

  @DSL-004-S11
  Scenario: A quoted value holds commas, colons and at signs
    Given the task "lib" also has param pattern: string = "*"
    When the user runs "jolt build \"lib:backend=epoll,pattern='A*:B*,C@D'\""
    Then the build has a task instance of "lib" with backend = "epoll" and pattern = "A*:B*,C@D"

  @DSL-004-S12
  Scenario: One colon per parameter is an error with a hint
    When the user runs "jolt build lib:backend=epoll:debug=true"
    Then the build fails with an error saying "params are separated by ',': lib:backend=epoll,debug=true"
