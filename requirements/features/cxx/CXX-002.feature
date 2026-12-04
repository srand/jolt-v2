@CXX-002
Feature: Build a static or shared C/C++ library with rule.cxx.library
  As a recipe author
  I want to describe a library once with toolchain-neutral settings
  So that gcc, clang and msvc build the same library and dependents can start early

  Background:
    Given "lib/jolt.build" contains:
      """
      task lib {
        use rule.cxx.library
        cxx.sources = glob("src/*.cpp")
        cxx.headers = glob("include/**/*.h")
        export headers {
          incpaths = ["include"]
          defines  = ["LIB_API=1"]
        }
      }
      """
    And "lib/src" contains "a.cpp" and "b.cpp"

  @CXX-002-S01
  Scenario Outline: A static library is built with each toolchain
    When the user runs "jolt build lib@<config>"
    Then there is one cxx.compile job for each of "a.cpp" and "b.cpp"
    And the archive artifact of "lib" holds "<file>"

    Examples:
      | config              | file    |
      | linux-amd64-gcc     | liblib.a |
      | macos-arm64-clang   | liblib.a |
      | windows-amd64-msvc  | lib.lib  |

  @CXX-002-S02
  Scenario: A shared library is built when cxx.shared = true
    Given the task "lib" also sets cxx.shared = true
    When the user runs "jolt build lib@linux-amd64-gcc"
    Then the shared artifact of "lib" holds "liblib.so" with soname "liblib.so"
    And every compile of "lib" is position-independent

  @CXX-002-S03
  Scenario: A shared library on Windows exports every symbol by default
    Given the task "lib" also sets cxx.shared = true and its code has no export markers
    When the user runs "jolt build lib@windows-amd64-msvc"
    Then the shared artifact of "lib" holds "lib.dll" and its import library "lib.lib"
    And "lib.dll" exports every global function of "a.cpp" and "b.cpp"

  @CXX-002-S04
  Scenario: Dependents get the exported include paths and defines
    Given a task "app" that requires "lib"
    When the task "app" is evaluated
    Then each compile of "app" gets the include path "lib/include" and the define "LIB_API=1"

  @CXX-002-S05
  Scenario: The library's own compiles see its exported include paths
    When the task "lib" is evaluated
    Then the compile of "a.cpp" gets the include path "lib/include"

  @CXX-002-S06
  Scenario: The language follows the extension unless a file block sets it
    Given "lib/src" also contains "c.c" and "gen.inc"
    And the task "lib" has file "src/gen.inc" { cxx.language = "c++" }
    When the task "lib" is evaluated
    Then "c.c" is compiled as C with -std=c17 and "gen.inc" as C++ with -std=c++20

  @CXX-002-S07
  Scenario: A source with an unknown extension is an error
    Given "lib/src" also contains "notes.txt" and the task's sources include it
    When the task "lib" is evaluated
    Then evaluation fails with an error naming "lib/src/notes.txt"

  @CXX-002-S08
  Scenario: A shared library hides its static dependencies
    Given the task "lib" sets cxx.shared = true and requires a static library "base"
    And a task "app" that requires "lib"
    When the task "app" is evaluated
    Then "app" sees the shared artifact of "lib"
    And "app" doesn't see the archive artifact of "base"

  @CXX-002-S09
  Scenario: A shared library names the shared libraries it needs at run time
    Given the task "lib" sets cxx.shared = true and requires a shared library "net", which requires a shared library "zip"
    When the task "lib" is evaluated
    Then the runtime of the shared artifact of "lib" is "libnet.so" and "libzip.so"

  @CXX-002-S10
  Scenario: A library can be named apart from its task
    Given the task "jolt.lib" uses rule.cxx.library and sets name = "jolt"
    When the user runs "jolt build jolt.lib@linux-amd64-gcc"
    Then the archive artifact of "jolt.lib" holds "libjolt.a"

  @CXX-002-S11
  Scenario: On Windows a shared library's result is its DLL and its import library
    Given the task "lib" sets cxx.shared = true and assigns its use to a result, as out = use rule.cxx.library
    When the task "lib" is evaluated for windows-amd64-gcc
    Then out.library is ["lib.dll", "lib.lib"], the files of the shared artifact of "lib", in that order
