@CXX-019
Feature: Test the toolchain with the check functions cc.* and cxx.*
  As a recipe author porting a project from a configure script or Meson
  I want to ask whether a header, function, type, flag or library is there, and how large a type is
  So that the recipe decides from the answers, for the configuration's target, without running a program

  Background:
    Given a workspace whose configuration "linux-amd64-gcc" has the toolchain gcc for x86-64 Linux with glibc
    And its configuration "windows-amd64-gcc" has a MinGW-w64 gcc that cross-compiles for x86-64 Windows
    And "probe/jolt.build" defines a task "probe" whose export block has the field "answer", set to the check each scenario names

  @CXX-019-S01
  Scenario: A header is found by the preprocessor
    Given the check is cc.has_header("unistd.h")
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is true

  @CXX-019-S02
  Scenario: A header of another platform is not found
    Given the check is cc.has_header("windows.h")
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is false

  @CXX-019-S03
  Scenario: The answer is the target's when cross-compiling
    Given the check is cc.has_header("windows.h")
    When the user runs "jolt inspect probe@windows-amd64-gcc"
    Then "answer" is true

  @CXX-019-S04
  Scenario: A symbol that a header declares
    Given the check is cc.has_header_symbol("fcntl.h", "O_CLOEXEC")
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is true

  @CXX-019-S05
  Scenario: A function the libraries have, and one they lack
    Given the check is cc.has_function("strlcpy_does_not_exist")
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is false
    And for the check cc.has_function("memcpy") "answer" is true

  @CXX-019-S06
  Scenario: A function in a system library given with requires
    Given "rules/system.rules" contains:
      """
      syslib z { libs = ["z"] }
      """
    And the check is cc.has_function("deflate", requires = [syslib.z])
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is true
    And for the check cc.has_function("deflate") "answer" is false

  @CXX-019-S07
  Scenario: A type and a member of a struct
    Given the check is cc.has_member("struct stat", "st_mtim", includes = ["sys/stat.h"])
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is true
    And for the check cc.has_type("struct no_such_type") "answer" is false

  @CXX-019-S08
  Scenario: The size and alignment of a type are the target's, without running a program
    Given the check is cc.sizeof("long")
    When the user runs "jolt inspect probe@windows-amd64-gcc"
    Then "answer" is 4
    And no job runs a program that a check built
    And for the same check "jolt inspect probe@linux-amd64-gcc" shows "answer" as 8
    And for the check cc.alignment("double") it shows "answer" as 8
    And for the check cc.sizeof("struct no_such_type") it shows "answer" as -1

  @CXX-019-S09
  Scenario: The byte order of the target
    Given the check is cc.endian()
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is "little"

  @CXX-019-S10
  Scenario: A source of the recipe compiles as C++ and links
    Given "probe/atomic.cpp" contains:
      """
      #include <atomic>
      int main() { std::atomic<long long> v{0}; return static_cast<int>(v.load()); }
      """
    And the task has a local "src" of type path with the value "atomic.cpp"
    And the check is cxx.links(src)
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is true
    And for the check cxx.compiles("int main() { return no_such_name; }") "answer" is false

  @CXX-019-S11
  Scenario: A flag the compiler accepts, and one it doesn't know
    Given the check is cc.has_argument("-Wno-such-warning-exists")
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is false
    And for the check cc.has_argument("-fno-strict-aliasing") "answer" is true
    And for the check cc.has_link_argument("-Wl,--no-such-option") "answer" is false

  @CXX-019-S12
  Scenario: A library the linker finds
    Given the check is cc.has_library("m")
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then "answer" is true
    And for the check cc.has_library("no_such_library") "answer" is false

  @CXX-019-S13
  Scenario: A named argument the function doesn't have is an evaluation error
    Given the check is cc.has_header("unistd.h", ldflags = ["-static"])
    When the user runs "jolt inspect probe@linux-amd64-gcc"
    Then the command fails with an evaluation error naming "ldflags" and its location in "probe/jolt.build"
    And the error says that cc.has_header doesn't link
