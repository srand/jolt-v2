@CXX-010
Feature: Check C/C++ sources with the toolchain's clang-tidy using rule.cxx.tidy, failing on any diagnostic
  As a developer or CI pipeline
  I want to check a task's C and C++ sources with clang-tidy, with the settings they are compiled with
  So that every diagnostic fails the build, and a clean source isn't checked again until something it reads changes

  Background:
    Given the configuration "linux-amd64" names a clang toolchain whose driver's directory holds clang-tidy
    And ".clang-tidy" in the workspace root contains "Checks: '-*,bugprone-*'"
    And "lib/jolt.build" contains:
      """
      task lib {
        cxx.sources = ["parser.cpp", "lexer.cpp"]
        cxx.headers = ["parser.hpp"]
        cxx.defines = ["LIB_API=1"]
        cxx.std = "c++23"
        use rule.cxx.library
        use rule.cxx.tidy
      }
      """

  @CXX-010-S01
  Scenario: Clean sources pass and are found in the cache the next time
    Given neither source has a bugprone diagnostic
    When the user runs "jolt build lib"
    Then one cxx.tidy job runs for "lib/parser.cpp" and one for "lib/lexer.cpp", each with -std=c++23 and -DLIB_API=1
    And the tidy artifact of "lib" holds "lib/parser.cpp.tidy" and "lib/lexer.cpp.tidy"
    And the build succeeds
    And when the user runs "jolt build lib" again, both cxx.tidy jobs are found in the cache and clang-tidy doesn't run

  @CXX-010-S02
  Scenario: A warning fails the build and names the source
    Given "lib/parser.cpp" line 12 has 1 bugprone-integer-division warning
    When the user runs "jolt build lib"
    Then the cxx.tidy job of "lib/parser.cpp" fails and its line is followed by clang-tidy's warning for line 12
    And the build's error names "lib", "lib/parser.cpp" and 1 diagnostic
    And when the user runs "jolt build lib" again, that job runs again and fails again

  @CXX-010-S03
  Scenario: Editing a .clang-tidy file runs the checks again
    Given "jolt build lib" succeeded
    And ".clang-tidy" in the workspace root is changed to "Checks: '-*,bugprone-*,performance-*'"
    When the user runs "jolt build lib"
    Then both cxx.tidy jobs run

  @CXX-010-S04
  Scenario: The nearest .clang-tidy applies, never one outside the workspace
    Given "lib/.clang-tidy" contains "Checks: '-*,modernize-use-nullptr'"
    And a ".clang-tidy" file enabling every check is in the parent directory of the workspace root
    And "lib/lexer.cpp" line 7 compares a pointer with 0
    When the user runs "jolt build lib"
    Then only modernize-use-nullptr runs, and the build fails naming "lib/lexer.cpp" and 1 diagnostic

  @CXX-010-S05
  Scenario: cxx.checks is applied after the files' checks
    Given the task body of "lib" also has cxx.checks = ["-bugprone-integer-division"]
    And "lib/parser.cpp" line 12 has 1 bugprone-integer-division warning and no other diagnostic
    When the user runs "jolt build lib"
    Then the cxx.tidy jobs run with --checks=-bugprone-integer-division
    And the build succeeds

  @CXX-010-S06
  Scenario: Diagnostics in the workspace's headers are reported, others aren't
    Given "lib/parser.hpp" has 1 bugprone diagnostic
    And a header of the dependency artifact of "zlib", which "lib" requires, has a bugprone diagnostic
    When the user runs "jolt build lib"
    Then the cxx.tidy job of "lib/parser.cpp", which includes "lib/parser.hpp", fails reporting "lib/parser.hpp"
    And no diagnostic is reported for the header of "zlib"

  @CXX-010-S07
  Scenario: A file block's per-file value reaches the check of that source
    Given "lib/jolt.build" also has a file block for "lexer.cpp" that adds "LEXER=1" to cxx.defines
    When the user runs "jolt build lib"
    Then the cxx.tidy job of "lib/lexer.cpp" runs with -DLEXER=1, and the one of "lib/parser.cpp" without it

  @CXX-010-S08
  Scenario: With a gcc toolchain, clang-tidy reads the toolchain's headers
    Given the configuration "linux-musl" names a gcc toolchain that reports the target "x86_64-unknown-linux-musl"
    And a clang-tidy is on PATH and none is in the directory of the gcc driver
    When the user runs "jolt build lib@linux-musl"
    Then each cxx.tidy job runs the clang-tidy found on PATH with --target=x86_64-unknown-linux-musl and -nostdlibinc
    And with -isystem for each system include directory of the gcc toolchain, in its search order

  @CXX-010-S09
  Scenario: A toolchain definition names its clang-tidy
    Given "rules/toolchains.rules" has "toolchain clang19 : clang { clang_tidy = \"/opt/llvm-19/bin/clang-tidy\" }"
    And the configuration "linux-amd64" names "clang19"
    When the user runs "jolt build lib"
    Then each cxx.tidy job runs "/opt/llvm-19/bin/clang-tidy"

  @CXX-010-S10
  Scenario: A toolchain task exports its clang-tidy
    Given the task "llvm_sdk" exports toolchain { kind = "clang" cc = "bin/clang" cxx = "bin/clang++" ar = "bin/llvm-ar" clang_tidy = "bin/clang-tidy" }
    And the configuration "sdk" names a toolchain with task = "llvm_sdk"
    When the user runs "jolt build lib@sdk"
    Then each cxx.tidy job runs the "bin/clang-tidy" of the toolchain artifact of "llvm_sdk"

  @CXX-010-S11
  Scenario: A toolchain without a clang-tidy is an error
    Given the configuration "linux-musl" names a gcc toolchain with no clang-tidy in its driver's directory, none on PATH and no clang_tidy setting
    When the user runs "jolt build lib@linux-musl"
    Then the build fails before any job runs with an error naming "lib", the toolchain, the driver's directory and PATH
    And saying that a toolchain definition sets clang_tidy and a toolchain task exports it

  @CXX-010-S12
  Scenario: rule.cxx.tidy with an msvc toolchain is an error
    Given the configuration "windows-msvc" names an msvc toolchain
    When the user runs "jolt build lib@windows-msvc"
    Then the build fails with an error naming "lib", "lib/jolt.build" line 7 and the msvc toolchain

  @CXX-010-S13
  Scenario: Generated and assembly sources aren't checked
    Given "lib/jolt.build" contains:
      """
      task proto {
        cxx.sources = ["main.cpp", "start.S"]
        use rule.protobuf.cxx { protos = ["msg.proto"] }
        use rule.cxx.library
        use rule.cxx.tidy
      }
      """
    When the user runs "jolt build proto"
    Then one cxx.tidy job runs, for "lib/main.cpp"
    And none runs for "start.S" or for the "msg.pb.cc" that rule.protobuf.cxx provides

  @CXX-010-S14
  Scenario: rule.cxx.tidy with C++ modules is an error
    Given the task body of "lib" also has cxx.modules = true
    When the user runs "jolt build lib"
    Then the build fails with an error naming "lib" and its location

  @CXX-010-S15
  Scenario: The checks don't wait for the compiles
    Given "jolt build lib" has never run
    When the user runs "jolt build lib"
    Then the cxx.tidy jobs become ready without waiting for any cxx.compile job of "lib"

  @CXX-010-S16
  Scenario: A remote build checks with the clang-tidy the workers report
    Given a cluster whose 2 workers offer the same clang toolchain, both reporting the same clang-tidy
    And the client's machine has no clang-tidy
    When the user runs "jolt build --remote lib"
    Then the cxx.tidy jobs are fingerprinted with the workers' clang-tidy identity and run on the workers
    And the build succeeds

  @CXX-010-S17
  Scenario: A worker without a clang-tidy gets no cxx.tidy job
    Given a cluster whose worker "w1" offers the clang toolchain with a clang-tidy and whose worker "w2" offers the same toolchain without one
    When the user runs "jolt build --remote lib"
    Then every cxx.tidy job runs on "w1", and the compiles may run on either worker

  @CXX-010-S18
  Scenario: clang-tidy's summary lines aren't shown
    Given the sources of "lib" include headers of the toolchain for which clang-tidy hides 6553 warnings, and have no diagnostic of their own
    When the user runs "jolt build lib"
    Then the cxx.tidy jobs succeed, and no "warnings generated." line is shown or logged

  @CXX-010-S19
  Scenario: Diagnostics are shown as stderr
    Given "lib/parser.cpp" line 12 has 1 bugprone-integer-division warning, which clang-tidy writes to stdout
    And the client's stdout is a terminal and NO_COLOR is not set
    When the user runs "jolt build lib"
    Then the warning is shown on the job's stderr, as a compiler's diagnostics are, and not in grey
