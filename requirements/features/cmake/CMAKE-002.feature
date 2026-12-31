@CMAKE-002
Feature: Build a CMake project as one job per edge of its Ninja graph, rule.cmake's default mode
  As a recipe author
  I want each compile, archive and link of a CMake project to be its own job
  So that changes rebuild only what they affect and remote builds spread over the cluster

  Background:
    Given "third_party/mini/src" holds a CMake project with the sources "a.c" and "b.c", which it builds into "libmini.a" and installs with "mini.h"
    And "third_party/mini/jolt.build" contains:
      """
      task mini {
        use rule.cmake
        cmake.srcdir = "src"
        cmake.libs   = ["mini"]
      }
      """
    And the configuration "linux-amd64-gcc" uses the gcc installed on the machine

  @CMAKE-002-S01
  Scenario: By default, the project is built as one job per edge
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the build has a configure job, an import job, a cmake.edge job for each of "a.c.o", "b.c.o" and "libmini.a", and an install job
    And no job of the primitive job kind cmake
    And the headers artifact of "mini" holds "install/include/mini.h"
    And the archive artifact of "mini" has files ["install/lib/libmini.a"]

  @CMAKE-002-S02
  Scenario: A changed source recompiles only itself
    Given "mini@linux-amd64-gcc" has been built
    And "third_party/mini/src/a.c" has been changed
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the cmake.edge jobs of "a.c.o" and "libmini.a" and the install job run again
    And the cmake.edge job of "b.c.o" doesn't run

  @CMAKE-002-S03
  Scenario: Configuring again keeps unchanged edges cached
    Given "mini@linux-amd64-gcc" has been built
    And "mini" sets cmake.options = ["MINI_UNUSED=1"], a cache entry no command uses
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the configure job runs again
    And no cmake.edge job runs

  @CMAKE-002-S04
  Scenario: A header recompiles only the sources that read it
    Given "a.c" includes "mini_a.h" and "b.c" doesn't
    And "mini@linux-amd64-gcc" has been built
    And "third_party/mini/src/mini_a.h" has been changed
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the cmake.edge job of "a.c.o" runs again
    And the cmake.edge job of "b.c.o" doesn't run

  @CMAKE-002-S05
  Scenario: A failing edge names the job and the edge
    Given "third_party/mini/src/b.c" has a syntax error on line 3
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the build fails
    And the error names the cmake.edge job of "b.c.o" and the edge's description "Building C object CMakeFiles/mini.dir/b.c.o"
    And the compiler's message naming "b.c:3" is shown and logged

  @CMAKE-002-S06
  Scenario: A custom command runs a declared host program
    Given the project has a custom command that runs python3 to generate "gen.h"
    And "mini" has use rule.cmake { use host.python3 }
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then a cmake.edge job of "gen.h" runs python3 and succeeds

  @CMAKE-002-S07
  Scenario: A custom command that runs an undeclared program fails
    Given the project has a custom command that runs python3 to generate "gen.h"
    And "mini" grants rule.cmake no host program
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the build fails
    And the error names the cmake.edge job of "gen.h" and the path of python3 it tried to run

  @CMAKE-002-S08
  Scenario: An edge with dyndep isn't supported yet
    Given the project builds C++20 modules, so that build.ninja has an edge with dyndep
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the build fails
    And the error names the import job, the edge's first output and dyndep

  @CMAKE-002-S09
  Scenario: An edge naming an outside path fails the import
    Given the project has a custom command that reads "/opt/tools/data.txt"
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the build fails
    And the error names the import job, the edge's first output and "/opt/tools/data.txt"

  @CMAKE-002-S10
  Scenario: Two workspaces give the same jobs and outputs
    Given two workspaces with the same files at different paths, and different output, temp and home directories
    When "mini@linux-amd64-gcc" is built in each workspace
    Then each cmake.edge job has the same fingerprint in both
    And the two install trees are byte-identical

  @CMAKE-002-S11
  Scenario: A downloaded source tree is built as edges
    Given a task "mini_src" with use rule.http.get whose download artifact has dir "tree/" holding the project
    And "mini" sets requires = [mini_src] and cmake.srcdir = mini_src.download.dir
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the configure job reads the staged "tree" of "mini_src"
    And there is a cmake.edge job for each of "a.c.o" and "b.c.o"

  @CMAKE-002-S12
  Scenario: Only the edges the targets need are imported
    Given the project also builds an executable "minitool" that isn't installed and isn't part of all
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then no cmake.edge job builds "minitool"

  @CMAKE-002-S13
  Scenario: msvc isn't supported
    Given the configuration "windows-amd64-msvc" has toolchain = "msvc"
    When the user runs "jolt build mini@windows-amd64-msvc"
    Then the build fails before any job runs
    And the error names the task "mini", the configuration "windows-amd64-msvc" and the toolchain "msvc"

  @CMAKE-002-S14
  Scenario: There is no rule.cmake.native
    Given line 2 of "third_party/mini/jolt.build" is use rule.cmake.native
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then evaluation fails before any job runs
    And the error names the rule "rule.cmake.native" and "third_party/mini/jolt.build:2"

  @CMAKE-002-S15
  Scenario: An edge that reads a dependency's installed headers reads them from its artifact
    Given the task "zlib" uses rule.cmake and installs zlib's CMake package and "zlib.h"
    And "mini" requires "zlib", its CMakeLists.txt has find_package(ZLIB REQUIRED), and "a.c" includes "zlib.h"
    When the user runs "jolt build mini" in the workspaces "/home/a/ws" and "/srv/b/ws", which hold the same files
    Then the import job succeeds, and the cmake.edge job for "a.c" waits for the job of "zlib" that installs "zlib.h"
    And that job has the same fingerprint in both workspaces

  @CMAKE-002-S16
  Scenario: A target's versioned links are made in the job that builds the target
    Given the project also builds and installs the executable "minictl" with set_target_properties(minictl PROPERTIES VERSION 2.0)
    And the shared library "minishared" with set_target_properties(minishared PROPERTIES VERSION 1.2.3 SOVERSION 1)
    And "mini" sets cmake.options = ["CMAKE_PLATFORM_NO_VERSIONED_SONAME=OFF"], so that the library has versioned names (CMAKE-001)
    When the user runs "jolt build mini@linux-amd64-gcc"
    Then the build succeeds
    And the cmake.edge job of "minictl-2.0" also outputs the link "minictl" to "minictl-2.0"
    And the cmake.edge job of "libminishared.so.1.2.3" also outputs the links "libminishared.so.1" and "libminishared.so"
    And no cmake.edge job is named after "minictl", "libminishared.so.1" or "libminishared.so"
    And the install tree holds "bin/minictl" as a link to "minictl-2.0"

  @CMAKE-002-S17
  Scenario: On macOS, the jobs of a project see it in private directories
    Given a configuration "macos-arm64-clang" and a macOS machine with clang, cmake and ninja
    And the project's "app.c" prints the macro DATA_DIR, which its CMakeLists.txt defines as "${CMAKE_CURRENT_SOURCE_DIR}/data"
    When the user runs "jolt build mini@macos-arm64-clang" in the workspaces "/Users/a/ws" and "/Users/b/ws", which hold the same files and share no cache
    Then both builds succeed
    And the jobs have the same fingerprints in both workspaces, and their artifacts are byte-identical
    And the installed "app" runs, and prints "/private/tmp/jolt-job-000000000000/src/data"

  @CMAKE-002-S18
  Scenario: An edge runs a dependency's program that needs shared libraries
    Given the task "gen" installs the program "gen", which loads libtext.so of its own install tree, which loads libwords.so of the task "words"
    And the search paths written in them lead to both libraries
    And the project of "app", which requires "gen", generates a source file with "gen"
    When the user runs "jolt build app"
    Then the edge that runs "gen" succeeds
    And it reads both libraries, and the other edges read neither
