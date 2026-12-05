@CXX-006
Feature: Build C++20 named modules, ordering compiles by what a scan of each source finds it imports
  As a recipe author
  I want to write C++20 modules without listing which source provides or imports which module
  So that compiles are ordered correctly and wait only for the interfaces they import

  Background:
    Given "net/jolt.build" contains:
      """
      task net {
        use rule.cxx.library
        cxx.modules = true
        cxx.sources = ["net.cppm", "socket.cpp", "util.cpp"]
      }
      """
    And "net/net.cppm" starts with "export module net;"
    And "net/socket.cpp" starts with "module net;" and "net/util.cpp" imports no module
    And the configuration "linux-amd64-gcc" uses a gcc that supports C++20 modules

  @CXX-006-S01
  Scenario: Sources are scanned and compiled in module order
    When the user runs "jolt build net@linux-amd64-gcc"
    Then there is one cxx.scan job for each of "net.cppm", "socket.cpp" and "util.cpp"
    And the compile of "socket.cpp" starts after the compile of "net.cppm" has succeeded
    And the compile of "util.cpp" doesn't wait for the compile of "net.cppm"
    And the modules artifact of "net" maps "net" to its BMI

  @CXX-006-S02
  Scenario: A dependent's compile waits only for the module it imports
    Given "app/jolt.build" has a task "app" with use rule.cxx.executable, cxx.modules = true, requires = [net] and cxx.sources = ["main.cpp"]
    And "app/main.cpp" contains "import net;"
    And no artifact of "net" is cached
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the compile of "main.cpp" starts after the compile of "net.cppm" and before the archive job of "net" has finished
    And the link of "app" uses the archive of "net"

  @CXX-006-S03
  Scenario: Module partitions
    Given "net/net.cppm" contains "export import :addr;" and "net/addr.cppm" starts with "export module net:addr;"
    And "net/addr.cppm" is among the sources of "net"
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the compile of "net.cppm" starts after the compile of "addr.cppm" has succeeded

  @CXX-006-S04
  Scenario: An unchanged source isn't scanned again
    Given "net@linux-amd64-gcc" has been built
    When the user runs "jolt build net@linux-amd64-gcc"
    Then no cxx.scan job runs

  @CXX-006-S05
  Scenario: A changed interface recompiles its importers
    Given "app@linux-amd64-gcc" has been built
    And "net/net.cppm" has been changed
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the compiles of "net.cppm", "socket.cpp" and "main.cpp" run again, with new fingerprints
    And the compile of "util.cpp" doesn't run

  @CXX-006-S06
  Scenario: Importing an unknown module fails
    Given "net/util.cpp" contains "import missing;"
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the build fails
    And the error names "net/util.cpp", the task "net" and the module "missing"

  @CXX-006-S07
  Scenario: Two sources providing the same module fail
    Given "net/other.cppm" starts with "export module net;" and is among the sources of "net"
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the build fails
    And the error names the module "net", "net/net.cppm" and "net/other.cppm"

  @CXX-006-S08
  Scenario: An import cycle fails
    Given "net/a.cppm" exports module "a" and imports "b", and "net/b.cppm" exports module "b" and imports "a"
    And both are among the sources of "net"
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the build fails
    And the error names the modules "a" and "b" and their sources

  @CXX-006-S09
  Scenario Outline: Header units and the std module aren't supported yet
    Given "net/util.cpp" contains "<import>"
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the build fails
    And the error names the cxx.scan job of "util.cpp" and "<named>"

    Examples:
      | import            | named    |
      | import <vector>;  | <vector> |
      | import std;       | std      |

  @CXX-006-S10
  Scenario: msvc isn't supported with modules
    Given the configuration "windows-amd64-msvc" has toolchain = "msvc"
    When the user runs "jolt build net@windows-amd64-msvc"
    Then the build fails before any job runs
    And the error names the task "net", the configuration "windows-amd64-msvc" and the toolchain "msvc"

  @CXX-006-S11
  Scenario: Modules need C++20 or later
    Given "net" sets cxx.std = "c++17"
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the build fails before any job runs
    And the error names the task "net" and cxx.std

  @CXX-006-S12
  Scenario: Importing a module built with another C++ standard fails
    Given "net" sets cxx.std = "c++23" and "app" imports "net" with cxx.std = "c++20"
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the build fails
    And the error names "app/main.cpp", the task "app", the module "net", the dependency "net", "c++23" and "c++20"

  @CXX-006-S13
  Scenario: Without modules nothing is scanned
    Given "lib/jolt.build" has a task "lib" with use rule.cxx.library and cxx.sources = ["a.cpp"], without modules
    When the user runs "jolt build lib@linux-amd64-gcc"
    Then no cxx.scan job is part of the build

  @CXX-006-S14
  Scenario: With clang and debug information, a compile that imports a partition may check the partition's source
    Given "net/net.cppm" is "export module net; export import :addr; ..." and "net/addr.cppm" provides the partition net:addr
    And the configuration's toolchain is clang, with clang-scan-deps, and compiles with -g
    When the user runs "jolt build net@linux-amd64-clang"
    Then "net cxx.compile net.cppm.o" succeeds and reports no violation
    And its inputs hold "net/addr.cppm"
