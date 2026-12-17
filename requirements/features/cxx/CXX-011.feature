@CXX-011
Feature: Compile with strict warnings and with sanitizers through typed params, and apply them with builtin presets
  As a C/C++ developer
  I want strict warnings and sanitizers from one portable setting or preset
  So that whole configurations are checked consistently and sanitizer reports fail tests

  Background:
    Given the configuration "linux-amd64-gcc" names the gcc toolchain
    And "lib" is a C++ library, "lib.tests" a googletest program that requires it, and "unittests" runs it with rule.googletest.run

  @CXX-011-S01
  Scenario: preset.cxx.strict compiles with the strict warnings
    Given the task "lib" applies preset.cxx.strict
    When the user runs "jolt build lib"
    Then each compile of lib gets -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wsign-conversion and the C++-only flags

  @CXX-011-S02
  Scenario: A strict warning fails the compile
    Given "lib/src/parse.cpp" assigns a long to an int, and "lib" applies preset.cxx.strict
    When the user runs "jolt build lib"
    Then the compile of parse.cpp fails with gcc's -Wconversion error

  @CXX-011-S03
  Scenario: A configuration builds and tests everything with AddressSanitizer
    Given a configuration "asan" whose config block holds "use preset.cxx.asan"
    When the user runs "jolt build unittests@asan"
    Then every compile and link gets -fsanitize=address -fsanitize=undefined, and the test jobs run with ASAN_OPTIONS=halt_on_error=1:detect_leaks=1

  @CXX-011-S04
  Scenario: A sanitizer report fails the test
    Given a test of "lib.tests" reads one element past the end of an array
    When the user runs "jolt build unittests@asan"
    Then the googletest job fails, and AddressSanitizer's report follows its line

  @CXX-011-S05
  Scenario: Undefined behavior fails the test
    Given a test of "lib.tests" overflows a signed int, and the configuration applies preset.cxx.ubsan
    When the user runs "jolt build unittests@ubsan"
    Then the googletest job fails with UndefinedBehaviorSanitizer's report and its stack trace

  @CXX-011-S06
  Scenario: Incompatible sanitizers are an error
    Given the task "lib" sets cxx.sanitizers = ["address", "thread"]
    When the user runs "jolt build lib"
    Then the build fails with an evaluation error naming "lib", "address", "thread" and the gcc toolchain

  @CXX-011-S07
  Scenario: Sanitized and unsanitized builds don't share objects
    Given "jolt build lib" succeeded
    When the user runs "jolt build lib@asan"
    Then every compile of lib runs again

  @CXX-011-S08
  Scenario: MemorySanitizer needs clang on Linux
    Given the configuration "linux-amd64-gcc" applies preset.cxx.msan
    When the user runs "jolt build lib"
    Then the build fails with an evaluation error naming "lib", "memory" and the gcc toolchain

  @CXX-011-S09
  Scenario: A read of uninitialized memory fails the test with MemorySanitizer
    Given the configuration "msan" names the clang toolchain on linux and amd64 and applies preset.cxx.msan
    And a test of "lib.tests" branches on an uninitialized int
    When the user runs "jolt build unittests@msan"
    Then every compile and link gets -fsanitize=memory, and the googletest job, run with MSAN_OPTIONS=halt_on_error=1, fails with MemorySanitizer's report
