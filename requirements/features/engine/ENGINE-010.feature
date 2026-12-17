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

  @ENGINE-010-S05
  Scenario: A compile that cxx.scan creates is named by its output
    Given a task "mods" that uses rule.cxx.library with the module sources "src/a.cppm", "src/b.cppm" and "src/c.cppm", where "src/a.cppm" imports "b" and nothing imports "c"
    When the user runs "jolt build mods@linux-amd64-gcc:src/a.cppm.o"
    Then the cxx.scan jobs of the three sources are executed, then the compile of "src/b.cppm", then the compile of "src/a.cppm"
    And the compile of "src/c.cppm" is not executed
    And the command exits with exit code 0

  @ENGINE-010-S06
  Scenario: A declared job wins without running any creating job
    Given "mods" also declares a job with the output "gen/version.h"
    When the user runs "jolt build mods:gen/version.h"
    Then that job is executed
    And no cxx.scan job is executed

  @ENGINE-010-S07
  Scenario: An output that neither a declared nor a created job has
    When the user runs "jolt build mods:src/nosuch.cppm.o"
    Then the cxx.scan jobs of "mods" are executed
    And the command exits with exit code 1, with an error naming "src/nosuch.cppm.o" and the task instance "mods@linux-amd64-gcc"
    And running the same command again executes no job and ends with the same error

  @ENGINE-010-S08
  Scenario: A failing creating job fails the build
    Given "src/c.cppm" has a syntax error that its cxx.scan job reports
    When the user runs "jolt build mods:src/a.cppm.o"
    Then the command exits with exit code 1, reporting the failed cxx.scan job of "src/c.cppm"
    And no error says that "src/a.cppm.o" isn't an output

  @ENGINE-010-S09
  Scenario: A cached created job says so
    Given "jolt build mods:src/a.cppm.o" has succeeded
    When the user runs it again
    Then no job is executed
    And the output has a line naming the compile of "src/a.cppm.o" as found in the cache
