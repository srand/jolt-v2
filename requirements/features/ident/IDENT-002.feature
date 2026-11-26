@IDENT-002
Feature: Fingerprint a compile by the headers it actually read
  As a C++ developer
  I want editing a header to rebuild only the files that include it
  So that incremental builds stay fast without ever giving a wrong cache hit

  Background:
    Given a workspace whose default configuration is "linux-amd64-gcc"
    And a task "lib" that uses rule.cxx.library with the sources "a.cpp" and "b.cpp" and the headers "x.h" and "y.h"
    And "a.cpp" includes "x.h" and "b.cpp" includes "y.h"
    And "jolt build lib" has succeeded and its artifacts and include records are cached

  @IDENT-002-S01
  Scenario: Editing a header rebuilds only the compiles that read it
    When "y.h" is edited and the user runs "jolt build lib"
    Then the compile of "b.cpp" is executed
    And the compile of "a.cpp" isn't executed

  @IDENT-002-S02
  Scenario: Editing a dependency's header rebuilds only its includers
    Given a task "app" that requires "lib", with the sources "main.cpp", which includes "x.h", and "util.cpp", which includes no header of "lib"
    And "jolt build app" has succeeded and its artifacts and include records are cached
    When "x.h" is edited and the user runs "jolt build app"
    Then the compile of "main.cpp" is executed
    And the compile of "util.cpp" isn't executed

  @IDENT-002-S03
  Scenario: Adding a candidate header rebuilds every compile that can see it
    When a header "z.h" is added to the headers of "lib" and the user runs "jolt build lib"
    Then the compiles of "a.cpp" and "b.cpp" are executed

  @IDENT-002-S04
  Scenario: A new header that shadows another one is never missed
    Given "a.cpp" has #include "cfg.h", found in the headers artifact of a dependency "base"
    And the build of "lib" is cached
    When "lib" adds its own "cfg.h", which comes first in the include path, and the user runs "jolt build lib"
    Then the compile of "a.cpp" is executed and uses the new "cfg.h"

  @IDENT-002-S05
  Scenario: Switching back to an earlier header version is a cache hit
    Given "x.h" was edited, "jolt build lib" succeeded, and "x.h" was then restored to its earlier content
    When the user runs "jolt build lib"
    Then the compile of "a.cpp" isn't executed
    And its fingerprint equals the one from the first build

  @IDENT-002-S06
  Scenario: At most 16 include records are kept per base fingerprint
    Given "x.h" has had 16 different contents, each built once, so the compile of "a.cpp" has 16 include records
    When "x.h" gets a 17th content and the user runs "jolt build lib"
    Then the compile of "a.cpp" has 16 include records
    And the record that was least recently added or matched is gone

  @IDENT-002-S07
  Scenario: A machine that can't publish keeps its include records local
    Given a developer client whose token has read-only access to the shared cache
    When "y.h" is edited and the developer runs "jolt build lib"
    Then the new include record of the compile of "b.cpp" is in the local cache
    And the shared cache receives no include record from that client

  @IDENT-002-S08
  Scenario: A worker computes the compile's fingerprint from what it staged
    Given the compile of "b.cpp" misses and runs on a worker
    When the worker's compiler reports that it read "y.h"
    Then the worker publishes the artifact under the fingerprint it computed from its base fingerprint and the staged "y.h"
    And the client uses that fingerprint for the compile from then on

  @IDENT-002-S09
  Scenario: Jobs that aren't compiles count every declared input
    Given a task whose plain job declares the inputs "x.h" and "y.h" and reads only "x.h"
    And the job's fingerprint is known
    When "y.h" is edited
    Then the job's fingerprint changes
