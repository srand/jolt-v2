@ENGINE-002
Feature: Instantiate the requested tasks and their dependencies
  As a developer or CI pipeline
  I want jolt to turn the tasks I ask for, and everything they require, into task instances
  So that the build reaches runnable work early and never builds the same thing twice

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And "ws/lib/jolt.build" contains:
      """
      task lib {
        param debug: bool = false
      }
      """
    And "ws/app/jolt.build" contains:
      """
      task app {
        requires = [lib]
      }
      """

  @ENGINE-002-S01
  Scenario: A requested task and its dependencies become task instances
    When the user runs "jolt build app" in "ws"
    Then the build has exactly these task instances:
      | task instance                     |
      | app@linux-amd64-gcc               |
      | lib@linux-amd64-gcc               |

  @ENGINE-002-S02
  Scenario: A bare jolt build builds the task named default
    Given "ws/jolt.build" contains:
      """
      task default {
        requires = [app]
      }
      """
    When the user runs "jolt build" in "ws"
    Then the build has exactly these task instances:
      | task instance                     |
      | default@linux-amd64-gcc           |
      | app@linux-amd64-gcc               |
      | lib@linux-amd64-gcc               |

  @ENGINE-002-S03
  Scenario: A bare jolt build without a default task fails after parsing
    Given no recipe in "ws" defines a task named "default"
    When the user runs "jolt build" in "ws"
    Then the build has a parse job for "ws/app/jolt.build" and "ws/lib/jolt.build"
    And the command exits with a non-zero exit code
    And the error is "no task given, and the workspace has no task named default"

  @ENGINE-002-S04
  Scenario: Instantiation starts before every recipe is parsed
    Given parsing "ws/huge/jolt.build" takes 10 seconds
    When the user runs "jolt build lib" in "ws"
    Then the job that instantiates "lib@linux-amd64-gcc" starts before the parse job for "ws/huge/jolt.build" finishes

  @ENGINE-002-S05
  Scenario: A duplicate task found after instantiation started still fails the build
    Given parsing "ws/huge/jolt.build" takes 10 seconds
    And "ws/huge/jolt.build" also defines a task "lib" on line 3
    When the user runs "jolt build lib" in "ws"
    Then the build fails
    And the error names "ws/lib/jolt.build" line 1 and "ws/huge/jolt.build" line 3

  @ENGINE-002-S06
  Scenario: An unknown task is an error
    When the user runs "jolt build ap" in "ws"
    Then the build fails
    And the error names the task "ap"

  @ENGINE-002-S07
  Scenario: An unknown parameter is an error that lists the declared ones
    When the user runs "jolt build lib:debgu=true" in "ws"
    Then the build fails
    And the error names the task "lib" and the parameter "debgu"
    And the error lists the parameter "debug"

  @ENGINE-002-S08
  Scenario: An evaluation error in a task no request reaches doesn't fail the build
    Given "ws/tool/jolt.build" defines a task "tool" whose evaluation has a type error
    And no requested task requires "tool"
    When the user runs "jolt build app" in "ws"
    Then the build has no task instance of "tool"
    And no error names "ws/tool/jolt.build"

  @ENGINE-002-S09
  Scenario: A parse error in any recipe fails the build
    Given "ws/tool/jolt.build" has a syntax error on line 2
    And no requested task requires a task from "ws/tool/jolt.build"
    When the user runs "jolt build app" in "ws"
    Then the build fails
    And the error names "ws/tool/jolt.build" line 2

  @ENGINE-002-S10
  Scenario: A task instance reached twice is instantiated once
    Given "ws/test/jolt.build" defines a task "test" with requires = [app, lib]
    When the user runs "jolt build test app" in "ws"
    Then the build has exactly one job that instantiates "lib@linux-amd64-gcc"
    And exactly one job that instantiates "app@linux-amd64-gcc"

  @ENGINE-002-S11
  Scenario: Task instances that require each other are each instantiated once
    Given the task "lib" has requires = [app]
    When the user runs "jolt build app" in "ws"
    Then the build succeeds
    And the build has exactly these task instances:
      | task instance       |
      | app@linux-amd64-gcc |
      | lib@linux-amd64-gcc |

  @ENGINE-002-S12
  Scenario: A dependent task's jobs don't wait for its dependency's jobs to run
    Given the cache is empty
    And the tasks "lib" and "app" each declare jobs that compile C++ files
    And each of the compile jobs of "lib" takes 10 seconds
    When the user runs "jolt build app" in "ws"
    Then the lookup jobs for the compile jobs of "app" are added to the build before any compile job of "lib" finishes
    And the compile jobs of "app" are added to the build before any compile job of "lib" finishes

  @ENGINE-002-S13
  Scenario: A dependency chain longer than 1000 task instances is an error
    Given "ws/gen/jolt.build" contains:
      """
      task gen {
        param n: string = ""
        requires = [gen { n = "${n}x" }]
      }
      """
    When the user runs "jolt build gen" in "ws"
    Then the build fails
    And the error names the requested task instance "gen@linux-amd64-gcc"
    And the error names the task instance at which the chain passed 1000 task instances

  @ENGINE-002-S14
  Scenario: A printed task instance shows the parameters bound to values other than their default
    Given "ws/app/jolt.build" has requires = [lib { debug = true }]
    When the user runs "jolt build app" in "ws"
    Then the build has exactly these task instances:
      | task instance                 |
      | app@linux-amd64-gcc           |
      | lib:debug=true@linux-amd64-gcc |

  @ENGINE-002-S15
  Scenario: A printed value that holds a colon is quoted as in a request
    Given the task "lib" also has param tag: string = ""
    And "ws/app/jolt.build" has requires = [lib { tag = "a:b" }]
    When the user runs "jolt build app" in "ws"
    Then the build has exactly these task instances:
      | task instance                  |
      | app@linux-amd64-gcc            |
      | lib:tag='a:b'@linux-amd64-gcc  |
