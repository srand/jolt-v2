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
    When the user runs "jolt build lib:backend=epoll:debug=true"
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
