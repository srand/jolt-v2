@ENGINE-010
Feature: Build a single job of a task, such as one compile, with jolt build
  As a developer
  I want to compile just the file I'm working on
  So that each iteration takes seconds instead of a whole build

  Background:
    Given a task "jolt.lib" that uses rule.cxx.library with the sources "src/cli/main.cpp" and "src/cli/fmt.cpp"

  @ENGINE-010-S01
  Scenario: Only the named compile runs
    When the user runs "jolt build jolt.lib@linux-amd64-gcc:src/cli/main.cpp.o"
    Then the compile of "src/cli/main.cpp" is executed
    And no other job of "jolt.lib" is executed

  @ENGINE-010-S02
  Scenario: The jobs it reads run first
    Given the compile of "src/a.cpp" reads a header that a job of "jolt.lib" generates
    When the user runs "jolt build jolt.lib:src/a.cpp.o"
    Then the generating job is executed before the compile

  @ENGINE-010-S03
  Scenario: A cached job says so
    Given "jolt build jolt.lib:src/cli/main.cpp.o" has succeeded
    When the user runs it again
    Then no job is executed
    And the output has a line naming the compile of "src/cli/main.cpp.o" as found in the cache

  @ENGINE-010-S04
  Scenario: An output no job declares is an error
    When the user runs "jolt build jolt.lib:src/cli/nosuch.cpp.o"
    Then the command exits with exit code 1 before any job runs
    And the error names "src/cli/nosuch.cpp.o" and the task instance "jolt.lib@linux-amd64-gcc"
