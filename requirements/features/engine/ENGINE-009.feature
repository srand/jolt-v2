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
        requires = [private zlib]
        sources  = ["a.cpp"]
        headers  = ["x.h"]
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
  Scenario: Jobs, fingerprints and cache status
    Given "jolt build lib:backend=epoll" has succeeded
    When the user runs "jolt inspect lib:backend=epoll"
    Then the output shows the compile job of "a.cpp" and the archive job, each with its inputs, outputs, command and fingerprint
    And each fingerprint equals the one the build used
    And each job is shown as in the local cache

  @ENGINE-009-S05
  Scenario: Influences explain a fingerprint
    Given "jolt build lib:backend=epoll" has succeeded
    When the user runs "jolt inspect -i lib:backend=epoll"
    Then the compile job of "a.cpp" shows "lib/a.cpp" with its content hash, the toolchain identity, the candidate header "lib/x.h", and the include record that matched with the content hash of "lib/x.h"
    And the archive job shows the compile's fingerprint as the producer of its input "a.cpp.o"

  @ENGINE-009-S06
  Scenario: A compile that must run before its fingerprint is known
    Given "jolt build lib:backend=epoll" has succeeded
    And "x.h" has been edited
    When the user runs "jolt inspect lib:backend=epoll"
    Then the compile job of "a.cpp" shows that its fingerprint is known only once it has run
    And so does the archive job

  @ENGINE-009-S07
  Scenario: Salted fingerprints
    Given "jolt build --salt 2026-11 lib:backend=epoll" has succeeded
    When the user runs "jolt inspect -s 2026-11 lib:backend=epoll"
    Then each job's fingerprint equals the one the salted build used
    And each job is shown as in the local cache

  @ENGINE-009-S08
  Scenario: JSON output for tools
    When the user runs "jolt inspect --json lib:backend=epoll"
    Then the output is one JSON document that validates against contracts/inspect.schema.json
    And its parameter "backend" lists the allowed values "epoll" and "uring"

  @ENGINE-009-S09
  Scenario: Inspecting changes nothing
    Given "jolt build lib:backend=epoll" has succeeded
    When the user runs "jolt inspect -i lib:backend=epoll"
    Then no job's command runs
    And ".jolt/out", the local cache and its include records are as they were
