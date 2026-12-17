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

  @IDENT-002-S10
  Scenario: A custom rule's job with a depfile reruns only for a candidate it read
    Given "rules/proto.rules" has a job with inputs = ["api.proto"], candidates = glob("proto/**/*.proto") and depfile = "gen/deps.d", whose command imports "proto/common.proto" and writes that in gen/deps.d
    And the task "api" using it has been built
    When "proto/unused.proto", a candidate the depfile didn't name, is changed and the user runs "jolt build api"
    Then the job is found in the cache and doesn't run again

  @IDENT-002-S11
  Scenario: Changing a candidate the depfile named runs the job again
    Given the task "api" of IDENT-002-S10 has been built
    When "proto/common.proto" is changed and the user runs "jolt build api"
    Then the job runs again

  @IDENT-002-S12
  Scenario: A depfile naming a file outside the candidates fails the job
    Given the job's command writes "/usr/include/stdio.h" into gen/deps.d, which is neither a candidate nor an input
    When the user runs "jolt build api"
    Then the job fails with an error naming the job, "gen/deps.d" and "/usr/include/stdio.h"

  @IDENT-002-S13
  Scenario: candidates without depfile is an evaluation error
    Given line 4 of "rules/proto.rules" declares candidates in a job block that has no depfile
    When the user runs "jolt build api"
    Then evaluation fails with an error naming the job and "rules/proto.rules" line 4

  @IDENT-002-S14
  Scenario: Changing a cxx.candidates file that a compile embedded rebuilds only that compile
    Given "a.cpp" has #embed "data/logo.bin" and the task "lib" sets cxx.candidates = ["data/logo.bin"]
    And "jolt build lib" has succeeded and its artifacts and include records are cached
    When "data/logo.bin" is changed and the user runs "jolt build lib"
    Then the compile of "a.cpp" is executed
    And the compile of "b.cpp" isn't executed

  @IDENT-002-S15
  Scenario: Changing a cxx.candidates file that no compile read rebuilds nothing
    Given "a.cpp" has #embed "data/logo.bin" and the task "lib" sets cxx.candidates = ["data/logo.bin", "data/unused.bin"]
    And "jolt build lib" has succeeded and its artifacts and include records are cached
    When "data/unused.bin" is changed and the user runs "jolt build lib"
    Then neither the compile of "a.cpp" nor that of "b.cpp" is executed

  @IDENT-002-S16
  Scenario: Adding a candidate for one file rebuilds only that file's compile
    When the task "lib" gets file "a.cpp" { cxx.candidates += ["data/extra.bin"] } and the user runs "jolt build lib"
    Then the compile of "a.cpp" is executed
    And the compile of "b.cpp" isn't executed

  @IDENT-002-S17
  Scenario: An assembly source's candidates count by content
    Given the task "lib" also has the source "blob.S", whose .incbin reads "data/fw.bin", and sets cxx.candidates = ["data/fw.bin"]
    And "jolt build lib" has succeeded and its artifacts and include records are cached
    When "data/fw.bin" is changed and the user runs "jolt build lib"
    Then the compile of "blob.S" is executed
    And neither the compile of "a.cpp" nor that of "b.cpp" is executed

  @IDENT-002-S18
  Scenario: With msvc, every cxx.candidates file counts by content
    Given the task "lib" sets cxx.candidates = ["data/unused.bin"], which no source reads
    And "jolt build lib@windows-amd64-msvc" has succeeded and its artifacts and include records are cached
    When "data/unused.bin" is changed and the user runs "jolt build lib@windows-amd64-msvc"
    Then the compiles of "a.cpp" and "b.cpp" are executed
