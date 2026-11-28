@CXX-004
Feature: Translate toolchain-neutral compile, archive and link settings for gcc, clang and msvc
  As a rule author
  I want the C/C++ primitives to take toolchain-neutral settings
  So that one rule works with gcc, clang and msvc and builds reproducibly

  Background:
    Given a task "lib" that uses rule.cxx.library with the source "src/a.cpp"
    And it sets cxx.optimize = "speed", cxx.warnings = "error", cxx.defines = ["X=1"] and cxx.incpaths = ["include"]

  @CXX-004-S01
  Scenario Outline: The same settings become each toolchain's arguments
    When the compile job of "src/a.cpp" is evaluated for <config>
    Then its command runs <compiler> with, in order, <args>, and then any raw flags

    Examples:
      | config             | compiler | args                                                                |
      | linux-amd64-gcc    | g++      | "-std=c++20 -O2 -g -Wall -Wextra -Werror -DX=1 -Iinclude"            |
      | macos-arm64-clang  | clang++  | "-std=c++20 -O2 -g -Wall -Wextra -Werror -DX=1 -Iinclude"            |
      | windows-amd64-msvc | cl.exe   | "/TP /std:c++20 /O2 /Z7 /W4 /WX /DX=1 /Iinclude"                     |

  @CXX-004-S02
  Scenario: Raw flags come last and can override
    Given the task sets cxx.flags = ["-O3"]
    When the compile job of "src/a.cpp" is evaluated for linux-amd64-gcc
    Then "-O3" comes after "-O2" in its arguments

  @CXX-004-S03
  Scenario: Objects of same-named sources don't collide
    Given the task's sources are "src/net/util.cpp" and "src/io/util.cpp"
    When the task "lib" is built
    Then the objects are "src/net/util.cpp.o" and "src/io/util.cpp.o"

  @CXX-004-S04
  Scenario: msvc gets the SDK directories on the command line
    When the compile job of "src/a.cpp" is staged for windows-amd64-msvc
    Then its command names the Windows SDK and msvc include directories with /I
    And its environment has no INCLUDE or LIB variable

  @CXX-004-S05
  Scenario: /showIncludes lines aren't shown
    Given compiling "src/a.cpp" with msvc prints a warning
    When the user runs "jolt build lib@windows-amd64-msvc"
    Then the output shows the warning
    And no line starting with "Note: including file:" is shown or logged

  @CXX-004-S06
  Scenario: Archives are deterministic
    When "lib" is built twice, a minute apart, on machines with different users
    Then the two archives are byte-identical

  @CXX-004-S07
  Scenario: c23 with msvc is an error
    Given a task with a C source and cxx.c_std = "c23"
    When it is evaluated for windows-amd64-msvc
    Then evaluation fails with an error naming "c23" and msvc
