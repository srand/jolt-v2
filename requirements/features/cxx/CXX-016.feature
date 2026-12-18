@CXX-016
Feature: Compile a task's C and C++ sources with a precompiled header named by cxx.pch and cxx.c_pch
  As a C/C++ developer
  I want every compile of a task to get one heavy header precompiled once
  So that builds are faster without editing the sources or weakening the cache

  Background:
    Given "core/jolt.build" contains:
      """
      task core {
        use rule.cxx.library
        cxx.sources = ["src/a.cpp", "src/b.cpp"]
        cxx.pch = "src/pch.hpp"
      }
      """
    And "src/pch.hpp" includes <vector> and "config.hpp", and neither source includes "pch.hpp"
    And the configuration "linux-amd64-gcc" names the gcc toolchain

  @CXX-016-S01
  Scenario: gcc precompiles the header once and every C++ compile uses it
    When the user runs "jolt build core"
    Then there is one cxx.pch job, which compiles "src/pch.hpp" with -x c++-header into "pch.hpp.gch"
    And the compiles of "src/a.cpp" and "src/b.cpp" start after it has succeeded, get -include <its output directory>/pch.hpp -Winvalid-pch, and succeed

  @CXX-016-S02
  Scenario: clang uses the precompiled header with -include-pch
    Given the configuration "linux-amd64-clang" names the clang toolchain
    When the user runs "jolt build core@linux-amd64-clang"
    Then the cxx.pch job writes "pch.hpp.pch" with -Xclang -fno-pch-timestamp, and both compiles get -include-pch <its output directory>/pch.hpp.pch

  @CXX-016-S03
  Scenario: msvc creates the precompiled header from a stub and archives its object
    Given the configuration "windows-amd64-msvc" names an msvc toolchain
    When the user runs "jolt build core@windows-amd64-msvc"
    Then the cxx.pch job compiles a generated source with /Yc and /FI naming "src/pch.hpp", both compiles get /Yu, /FI and /Fp naming it, and the archive "core.lib" holds the cxx.pch job's object after those of a.cpp and b.cpp

  @CXX-016-S04
  Scenario: A source with its own defines compiles the header from its text
    Given "core" also has file "src/b.cpp" { cxx.defines += ["FAST"] }
    When the user runs "jolt build core"
    Then the compile of "src/a.cpp" uses the precompiled header, and the compile of "src/b.cpp" gets -include naming the workspace's "src/pch.hpp" and -DFAST, no precompiled header, and doesn't wait for the cxx.pch job

  @CXX-016-S05
  Scenario: C compiles use cxx.c_pch and not cxx.pch
    Given "core" also has the source "src/util.c" and sets cxx.c_pch = "src/pch.h"
    When the user runs "jolt build core"
    Then there are two cxx.pch jobs, one with -x c++-header for "src/pch.hpp" and one with -x c-header for "src/pch.h", and the compile of "src/util.c" gets -include <the second's output directory>/pch.h and nothing of "pch.hpp"

  @CXX-016-S06
  Scenario: Editing a header that the precompiled header reads runs its users again
    Given "jolt build core" succeeded
    And "config.hpp" was then edited
    When the user runs "jolt build core"
    Then the cxx.pch job and the compiles of "src/a.cpp" and "src/b.cpp" run again

  @CXX-016-S07
  Scenario: Editing one source reuses the cached precompiled header
    Given "jolt build core" succeeded
    And "src/a.cpp" was then edited
    When the user runs "jolt build core"
    Then only the compile of "src/a.cpp" and the archive run, and the cxx.pch job and the compile of "src/b.cpp" are found in the cache

  @CXX-016-S08
  Scenario: A precompiled header with modules is an error
    Given "core" also sets cxx.modules = true
    When the user runs "jolt build core"
    Then the build fails with an evaluation error naming "core", cxx.pch and cxx.modules

  @CXX-016-S09
  Scenario: none clears a precompiled header a preset gave
    Given the preset "fast" sets cxx.pch = "src/pch.hpp" and "core" uses preset.fast and sets cxx.pch = none
    When the user runs "jolt build core"
    Then there is no cxx.pch job and the compiles of a.cpp and b.cpp get no -include of "pch.hpp"

  @CXX-016-S10
  Scenario: The compilation database force-includes the header instead of the precompiled header
    When the user runs "jolt generate compdb core"
    Then the entries of "src/a.cpp" and "src/b.cpp" hold -include with the real path of "src/pch.hpp" in the workspace and neither -Winvalid-pch nor a .gch path
    And the cxx.pch job doesn't run

  @CXX-016-S11
  Scenario: clang-tidy checks a source with the header force-included
    Given "core" also uses rule.cxx.tidy and the configuration "linux-amd64-clang"
    When the user runs "jolt build core@linux-amd64-clang"
    Then each cxx.tidy job gets -include naming "src/pch.hpp" and no -include-pch, and reports no diagnostic about a missing declaration

  @CXX-016-S12
  Scenario: A precompiled header built on one worker is used on another
    Given a build cluster with two workers that offer the gcc toolchain of "linux-amd64-gcc"
    And the cxx.pch job of "core" runs on the first and the compile of "src/b.cpp" on the second
    When the user runs "jolt build --remote core"
    Then the compile of "src/b.cpp" reads the artifact that the first worker published under the cxx.pch job's fingerprint and succeeds without a warning about an invalid precompiled header
