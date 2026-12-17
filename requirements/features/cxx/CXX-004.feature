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

  @CXX-004-S08
  Scenario Outline: gcc and clang link a dependency's archives and libs in a link group except on macOS
    Given a task "app" that uses rule.cxx.executable with the source "main.cpp", requires "lib" and sets cxx.libs = ["z"]
    When the link job of "app" is evaluated for <config>
    Then its arguments after the object "main.cpp.o" (main.cpp.obj with msvc) are <args>, in that order

    Examples:
      | config             | args                                               |
      | linux-amd64-gcc    | "-Wl,--start-group liblib.a -lz -Wl,--end-group"   |
      | linux-amd64-clang  | "-Wl,--start-group liblib.a -lz -Wl,--end-group"   |
      | windows-amd64-gcc  | "-Wl,--start-group liblib.a -lz -Wl,--end-group"   |
      | macos-arm64-clang  | "liblib.a -lz"                                     |
      | windows-amd64-msvc | "lib.lib z.lib"                                    |

  @CXX-004-S09
  Scenario: The link group is passed whichever linker the driver runs
    Given a task "app" that uses rule.cxx.executable with the source "main.cpp", requires "lib" and sets cxx.ldflags = ["-fuse-ld=lld"]
    When the user runs "jolt build app@linux-amd64-clang"
    Then the link of "app" uses "-Wl,--start-group", "liblib.a", "-Wl,--end-group", then "-fuse-ld=lld", in that order
    And the link succeeds

  @CXX-004-S10
  Scenario: A link without archives, shared libraries or libs has no link group
    Given a task "solo" that uses rule.cxx.executable with the source "main.cpp", no requires and no cxx.libs
    When the link job of "solo" is evaluated for linux-amd64-gcc
    Then its arguments have neither "-Wl,--start-group" nor "-Wl,--end-group"

  @CXX-004-S11
  Scenario: clang-cl gets the SDK directories as system headers
    Given the configuration "windows-amd64-msvc" uses an msvc toolchain from a task whose cl is clang-cl
    And the task "lib" has the incpath "include"
    When the compile job of "src/a.cpp" is staged for windows-amd64-msvc
    Then its command names the Windows SDK and msvc include directories with /imsvc
    And it names "include" with /I
