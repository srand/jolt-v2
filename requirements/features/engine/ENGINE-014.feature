@ENGINE-014
Feature: Build the jobs whose outputs match a glob pattern with jolt build
  As a developer
  I want to build every job of one directory with one request
  So that I don't have to name each output when iterating on part of a task

  Background:
    Given a task "jolt.lib" that uses rule.cxx.library with the sources "src/dsl/parse.cpp", "src/dsl/eval.cpp", "src/dsl/sub/lex.cpp" and "src/cli/main.cpp"
    And its compiles declare the outputs "src/dsl/parse.cpp.o", "src/dsl/eval.cpp.o", "src/dsl/sub/lex.cpp.o" and "src/cli/main.cpp.o"

  @ENGINE-014-S01
  Scenario: '*' names the jobs of one directory
    When the user runs "jolt build jolt.lib@linux-amd64-gcc:src/dsl/*"
    Then the compiles of "src/dsl/parse.cpp" and "src/dsl/eval.cpp" are executed
    And the compiles of "src/dsl/sub/lex.cpp" and "src/cli/main.cpp" and the archive job are not executed
    And the command exits with exit code 0

  @ENGINE-014-S02
  Scenario: '*' doesn't match '/'
    When the user runs "jolt build jolt.lib:src/*/*.o"
    Then the compiles of "src/dsl/parse.cpp", "src/dsl/eval.cpp" and "src/cli/main.cpp" are executed
    And the compile of "src/dsl/sub/lex.cpp" is not executed

  @ENGINE-014-S03
  Scenario: '?' matches one character
    When the user runs "jolt build jolt.lib:src/dsl/????.cpp.o"
    Then the compile of "src/dsl/eval.cpp" is executed
    And no other compile is executed

  @ENGINE-014-S04
  Scenario: A pattern that matches nothing is an error
    When the user runs "jolt build jolt.lib:src/net/*"
    Then the command exits with exit code 1 before any job runs
    And the error names the pattern "src/net/*" and the task instance "jolt.lib@linux-amd64-gcc"

  @ENGINE-014-S05
  Scenario: Cached jobs say so, each of them
    Given "jolt build jolt.lib:src/dsl/*" has succeeded
    When the user runs it again
    Then no job is executed
    And the output has one line naming the compile of "src/dsl/parse.cpp.o" and one naming the compile of "src/dsl/eval.cpp.o" as found in the cache

  @ENGINE-014-S06
  Scenario: Created jobs are matched after the creating jobs ran
    Given a task "mods" that uses rule.cxx.library with the module sources "src/a.cppm" and "src/b.cppm", whose compiles cxx.scan creates
    When the user runs "jolt build mods:src/*.o"
    Then the cxx.scan jobs of both sources are executed, then the compiles of "src/a.cppm" and "src/b.cppm"
    And the command exits with exit code 0

  @ENGINE-014-S07
  Scenario: A pattern and a plain output in one build
    When the user runs "jolt build jolt.lib:src/dsl/* jolt.lib:src/cli/main.cpp.o"
    Then the compiles of "src/dsl/parse.cpp", "src/dsl/eval.cpp" and "src/cli/main.cpp" are executed, each once
    And the archive job is not executed

  @ENGINE-014-S08
  Scenario: '**' names the jobs of a directory and its subdirectories
    When the user runs "jolt build jolt.lib:src/dsl/**/*.o"
    Then the compiles of "src/dsl/parse.cpp", "src/dsl/eval.cpp" and "src/dsl/sub/lex.cpp" are executed
    And the compile of "src/cli/main.cpp" is not executed
