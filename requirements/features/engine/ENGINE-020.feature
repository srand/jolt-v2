@ENGINE-020
Feature: Use a task instance's kept evaluation while what the evaluation read is unchanged
  As a developer who builds again after changing little
  I want only the tasks whose recipes or inputs changed to be evaluated again
  So that the time before a build's first command doesn't grow with the workspace

  Background:
    Given a workspace whose default configuration is "linux-amd64-gcc"
    And a task "lib" that uses rule.cxx.library with cxx.sources = glob("src/*.cpp") and the header "include/lib.h"
    And a task "app" that requires "lib" and uses rule.cxx.executable with the source "main.cpp"
    And "jolt build app" has succeeded

  @ENGINE-020-S01
  Scenario: A build with nothing changed evaluates no task
    When the user runs "jolt build -vv app"
    Then the debug output says that the kept evaluations of "lib" and "app" are used
    And no command is executed

  @ENGINE-020-S02
  Scenario: An edited source file changes no evaluation
    When "src/a.cpp" of "lib" is edited and the user runs "jolt build -vv app"
    Then the debug output says that the kept evaluations of "lib" and "app" are used
    And the compile of "src/a.cpp" is executed

  @ENGINE-020-S03
  Scenario: A file that a glob newly matches evaluates its task again
    When the file "src/new.cpp" is added to "lib" and the user runs "jolt build -vv app"
    Then the debug output says that "lib" is evaluated because glob("src/*.cpp") matches other files
    And the compile of "src/new.cpp" is executed

  @ENGINE-020-S04
  Scenario: A changed recipe evaluates its task and those that get something else from it
    When "lib"'s recipe adds "LIB_NEW" to the defines of its headers artifact and the user runs "jolt build -vv app"
    Then the debug output says that "lib" is evaluated because its recipe file changed
    And the debug output says that "app" is evaluated because "lib" gives it something else
    And the compile of "main.cpp" is executed with "-DLIB_NEW"

  @ENGINE-020-S05
  Scenario: A changed recipe that gives the same leaves the tasks above it kept
    When a comment is added to "lib"'s recipe and the user runs "jolt build -vv app"
    Then the debug output says that "lib" is evaluated because its recipe file changed
    And the debug output says that the kept evaluation of "app" is used
    And no command is executed

  @ENGINE-020-S06
  Scenario: Another parameter value or configuration is another kept evaluation
    When the user runs "jolt build -vv app@linux-amd64-clang"
    Then the debug output says that "app@linux-amd64-clang" and "lib@linux-amd64-clang" are evaluated
    And a following "jolt build -vv app" uses the kept evaluations of "lib" and "app"

  @ENGINE-020-S07
  Scenario: The option to evaluate again ignores the kept evaluations
    When the user runs "jolt build -vv --evaluate app"
    Then the debug output says that "lib" and "app" are evaluated because of --evaluate
    And no command is executed

  @ENGINE-020-S08
  Scenario: Task instances that require each other are kept together
    Given a task "a" and a task "b" that use rule.cxx.library and require each other
    And "jolt build a" has succeeded
    When "b"'s recipe adds a define to its headers artifact and the user runs "jolt build -vv a"
    Then the debug output says that "a" and "b" are evaluated

  @ENGINE-020-S09
  Scenario: A kept evaluation that can't be read is replaced
    Given the kept evaluation of "lib" in the local cache has been overwritten with other bytes
    When the user runs "jolt build -vv app"
    Then the debug output says that "lib" is evaluated because its kept evaluation can't be read
    And the build succeeds
    And a following "jolt build -vv app" uses the kept evaluation of "lib"

  @ENGINE-020-S10
  Scenario: The check finds a kept evaluation that differs from evaluating
    Given the kept evaluation of "lib" has been changed so that its headers artifact has another define
    When the user runs "jolt build app" with JOLT_CHECK_KEPT=1 in the environment
    Then the command fails with an error that names "lib" and the define that differs
