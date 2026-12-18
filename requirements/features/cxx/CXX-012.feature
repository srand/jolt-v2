@CXX-012
Feature: Accept C and C++ headers in cxx.sources without compiling them
  As a C/C++ developer
  I want to list private headers beside the sources of a task
  So that file lists and globs work and the headers are still indexed

  Background:
    Given the task "parser" uses rule.cxx.library with cxx.sources = ["src/parse.cpp", "src/lex.cpp", "src/token.hpp"]
    And "src/parse.cpp" and "src/lex.cpp" include "token.hpp"

  @CXX-012-S01
  Scenario: A header in sources is no error and isn't compiled
    When the user runs "jolt build parser"
    Then the build succeeds with two compiles, of parse.cpp and lex.cpp, and no compile of token.hpp

  @CXX-012-S02
  Scenario: A header in sources is readable by the task's compiles
    Given cxx.candidates doesn't name "src/token.hpp"
    When the user runs "jolt build parser"
    Then both compiles read "src/token.hpp" and succeed

  @CXX-012-S03
  Scenario: A header in sources isn't exported to dependent tasks
    Given the task "app" requires "parser" and its "main.cpp" includes "token.hpp" by the incpaths of parser's headers artifact
    When the user runs "jolt build app"
    Then the compile of main.cpp fails because it can't find "token.hpp"

  @CXX-012-S04
  Scenario: A header with cxx.language set is compiled
    Given a file block of "src/token.hpp" sets cxx.language = "c++"
    When the user runs "jolt build parser"
    Then the build has three compiles, one of them of token.hpp

  @CXX-012-S05
  Scenario: rule.cxx.tidy gives a header source no job
    Given "parser" also uses rule.cxx.tidy
    When the user runs "jolt build parser"
    Then there are cxx.tidy jobs for parse.cpp and lex.cpp only

  @CXX-012-S06
  Scenario: The compilation database indexes a header source
    When the user runs "jolt generate compdb parser"
    Then compile_commands.json holds three entries, the third for "src/token.hpp" with parse.cpp's arguments, -x c++-header and no -o
