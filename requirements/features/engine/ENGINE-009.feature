@ENGINE-009
Feature: Inspect a task's parameters, dependencies, jobs and fingerprints with jolt inspect
  As a developer, or a tool such as shell completion
  I want to see how to build a task and what makes up its jobs' fingerprints
  So that I can request it correctly and find out why a job hit or missed the cache

  Background:
    Given a workspace whose default configuration is "linux-amd64-gcc"
    And "lib/jolt.build" contains:
      """
      # The network library.
      task lib {
        # Build with assertions.
        param debug: bool = false
        param backend: string in ["epoll", "uring"]
        use rule.cxx.library
        requires    = [private zlib]
        cxx.sources = ["a.cpp"]
        cxx.headers = ["x.h"]
      }
      """
    And "a.cpp" includes "x.h"

  @ENGINE-009-S01
  Scenario: Parameters, allowed values and documentation
    When the user runs "jolt inspect lib:backend=epoll"
    Then the output shows "lib", "The network library." and "lib/jolt.build" line 2
    And it shows debug as a bool with default false, bound to false, marked as the default, documented "Build with assertions."
    And it shows backend as a string with the allowed values "epoll" and "uring", bound to "epoll"

  @ENGINE-009-S02
  Scenario: An unbound parameter without a default
    When the user runs "jolt inspect lib"
    Then the output shows the parameters
    And it says that backend must be set to show the rest
    And the command exits with exit code 0

  @ENGINE-009-S03
  Scenario: Dependencies, configuration and rules
    When the user runs "jolt inspect lib:backend=epoll"
    Then the output shows the configuration "linux-amd64-gcc"
    And it shows the dependency "zlib@linux-amd64-gcc" marked private
    And it shows the rule "cxx.library"
    And it shows the headers artifact with files ["lib/x.h"]

  @ENGINE-009-S04
  Scenario: The debug level shows jobs, fingerprints and cache status
    Given "jolt build lib:backend=epoll" has succeeded
    When the user runs "jolt inspect -vv lib:backend=epoll"
    Then the output shows the compile job of "a.cpp" and the archive job, each with its inputs, outputs, command and fingerprint
    And each fingerprint equals the one the build used
    And each job is shown as in the local cache

  @ENGINE-009-S05
  Scenario: The debug level's influences explain a fingerprint
    Given "jolt build lib:backend=epoll" has succeeded
    When the user runs "jolt inspect -vv lib:backend=epoll"
    Then the compile job of "a.cpp" shows "lib/a.cpp" with its content hash, the toolchain identity, the candidate header "lib/x.h", and the include record that matched with the content hash of "lib/x.h"
    And the archive job shows the compile's fingerprint as the producer of its input "a.cpp.o"

  @ENGINE-009-S06
  Scenario: A compile that must run before its fingerprint is known
    Given "jolt build lib:backend=epoll" has succeeded
    And "x.h" has been edited
    When the user runs "jolt inspect -vv lib:backend=epoll"
    Then the compile job of "a.cpp" shows that its fingerprint is known only once it has run
    And so does the archive job

  @ENGINE-009-S07
  Scenario: Salted fingerprints, at the debug level without -vv
    Given "jolt build --salt 2026-11 lib:backend=epoll" has succeeded
    When the user runs "jolt inspect -s 2026-11 lib:backend=epoll"
    Then each job's fingerprint and influences are shown
    And each job's fingerprint equals the one the salted build used
    And each job is shown as in the local cache

  @ENGINE-009-S08
  Scenario: JSON output for tools
    When the user runs "jolt inspect --json lib:backend=epoll"
    Then the output is one JSON document that validates against contracts/inspect.schema.json
    And its parameter "backend" lists the allowed values "epoll" and "uring"
    And it holds each job with its inputs, outputs, command, fingerprint and influences, without -vv

  @ENGINE-009-S09
  Scenario: Inspecting changes nothing
    Given "jolt build lib:backend=epoll" has succeeded
    When the user runs "jolt inspect -vv lib:backend=epoll"
    Then no job's command runs
    And ".jolt/out", the local cache and its include records are as they were

  @ENGINE-009-S10
  Scenario: The default level shows no jobs and fingerprints nothing
    Given the configuration "linux-amd64-gcc" names a toolchain that isn't installed
    When the user runs "jolt inspect lib:backend=epoll"
    Then the output shows the parameters, the dependencies, the rules and the artifacts
    And it shows no job, input, command or fingerprint
    And the command exits with exit code 0

  @ENGINE-009-S11
  Scenario: The verbose level shows each job's kind and name only
    When the user runs "jolt inspect -v lib:backend=epoll"
    Then the output shows the job "lib:backend=epoll@linux-amd64-gcc cxx.compile a.cpp.o" with the kind "cxx.compile", and the archive job
    And it shows no input, output, command or fingerprint of any job

  @ENGINE-009-S12
  Scenario: Each rule's params with their values and where they came from
    Given "lib/jolt.build" also has a preset "strict" with cxx.warnings = "error", which "lib" uses
    When the user runs "jolt inspect lib:backend=epoll"
    Then under rule.cxx.library the output shows cxx.sources as ["a.cpp"], from the task "lib" at "lib/jolt.build" line 8
    And it shows cxx.warnings as "error", from the preset "strict" with its file and line
    And it shows cxx.std as "c++20", from the param's default

  @ENGINE-009-S13
  Scenario: A list built by several contributions names the last one
    Given the preset "strict" sets cxx.flags = ["-Wshadow"] and "lib" sets cxx.flags += ["-DNDEBUG"]
    When the user runs "jolt inspect lib:backend=epoll"
    Then the output shows cxx.flags as ["-Wshadow", "-DNDEBUG"], from the task "lib" with its file and line
    And it says that other contributions built the value

  @ENGINE-009-S14
  Scenario: Per-file values are shown only where they differ
    Given "lib" also has the sources "b.cpp" and "c.cpp" and a file block "b.cpp" with cxx.defines += ["FAST"]
    When the user runs "jolt inspect lib:backend=epoll"
    Then the output shows the source "b.cpp" with cxx.defines ["FAST"] and the file block's file and line
    And it shows neither "a.cpp" nor "c.cpp" among the per-file values

  @ENGINE-009-S15
  Scenario: A builtin rule's definition
    When the user runs "jolt inspect rule.cxx.library"
    Then the output says that rule.cxx.library is builtin
    And it shows cxx.std as a string with the allowed values "c++17", "c++20", "c++23" and "c++26" and the default "c++20"
    And it shows cxx.defines marked per_file
    And no task is evaluated

  @ENGINE-009-S16
  Scenario: A system library defined in two workspaces
    Given the workspace includes "third_party/go++" (DSL-022), and both define syslib.zlib
    When the user runs "jolt inspect syslib.zlib"
    Then the output shows both definitions with their libs, files and lines
    And it names "third_party/go++" for the included one

  @ENGINE-009-S17
  Scenario: A definition that doesn't exist
    When the user runs "jolt inspect rule.cxx.libary"
    Then the command fails with an error naming "rule.cxx.libary"
    And the command exits with exit code 2

  @ENGINE-009-S18
  Scenario: The jobs a list job created are shown from its cached result
    Given the task "unittests" runs the googletest program of "lib.tests" with parallel = true (CXX-008), whose test suites are Parser and Lexer
    And "jolt build unittests" succeeded
    When the user runs "jolt inspect -v unittests"
    Then the output shows the googletest.list job of "unittests", followed by its googletest.suite jobs of the suites Parser and Lexer, marked as created by it
    And no job runs, and the local cache is unchanged

  @ENGINE-009-S19
  Scenario: Before a list job has run, inspect says when its jobs are created
    Given the task "unittests" runs the googletest program of "lib.tests" with parallel = true (CXX-008)
    And the local cache doesn't hold the artifact of its googletest.list job
    When the user runs "jolt inspect -v unittests"
    Then the output shows the googletest.list job, followed by "(created when <the googletest.list job's name> runs)" and no googletest.suite job
    And no job runs

  @ENGINE-009-S20
  Scenario: The edge jobs of rule.cmake's native mode are shown from the cached cmake.import job
    Given the task "mini" uses rule.cmake in its native mode (CMAKE-002) for a CMake project with the sources "a.c" and "b.c"
    And "jolt build mini" succeeded
    When the user runs "jolt inspect -v mini"
    Then the output shows the cmake.import job of "mini", followed by its cmake.edge jobs, among them the compiles of "a.c" and "b.c", each marked as created by it
    And no job runs, and the local cache is unchanged

  @ENGINE-009-S21
  Scenario: Before the meson.import job has run, inspect says when its edge jobs are created
    Given the task "mini" uses rule.meson in its native mode (MESON-002)
    And the local cache doesn't hold the artifact of its meson.import job
    When the user runs "jolt inspect -v mini"
    Then the output shows the meson.import job, followed by "(created when <the meson.import job's name> runs)" and no meson.edge job
    And no job runs

  @ENGINE-009-S22
  Scenario: The compiles that cxx.scan jobs created are shown from their cached results
    Given the task "app" sets cxx.modules = true (CXX-006), and its sources are "greet.cppm", which exports the module greet, and "main.cpp", which imports it
    And "jolt build app" succeeded
    When the user runs "jolt inspect -v app"
    Then the cxx.scan job of "greet.cppm" is followed by the cxx.compile job of "greet.cppm", marked as created by it, and that of "main.cpp" by the cxx.compile job of "main.cpp"
    And no job runs, and the local cache is unchanged

  @ENGINE-009-S23
  Scenario: Before the cxx.scan jobs have run, inspect says when their compiles are created
    Given the task "app" sets cxx.modules = true (CXX-006), and the local cache doesn't hold the artifacts of its cxx.scan jobs
    When the user runs "jolt inspect -v app"
    Then each cxx.scan job is followed by "(created when <that cxx.scan job's name> runs)", and no cxx.compile job of "greet.cppm" or "main.cpp" is shown
    And no job runs

  @ENGINE-009-S24
  Scenario: Inspecting an abstract task is reported as jolt build reports it
    Given "fw/jolt.build" defines the abstract task "fw.base" and the task "fw : fw.base"
    When the user runs "jolt inspect fw.base"
    Then the command exits with the exit code "jolt build fw.base" exits with
    And the error names "fw.base" and says that it is abstract and that only tasks derived from it can be built
