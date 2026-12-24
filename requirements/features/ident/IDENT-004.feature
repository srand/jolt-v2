@IDENT-004
Feature: Keep the fingerprint of a compile between builds while nothing it can depend on has changed
  As a developer who builds again after changing little
  I want lookups to cost in proportion to what changed
  So that a build whose results are cached starts its first command at once

  Background:
    Given a workspace whose default configuration is "linux-amd64-gcc"
    And a task "lib" that uses rule.cxx.library with the sources "a.cpp" and "b.cpp" and the headers "x.h" and "y.h"
    And a task "app" that requires "lib" and uses rule.cxx.executable with the source "main.cpp", which includes "x.h"
    And "jolt build app" has succeeded and its artifacts, include records and kept fingerprints are in the local cache

  @IDENT-004-S01
  Scenario: A build with nothing changed uses the kept fingerprints
    Given the kept fingerprints of the task instances "lib" and "app" (IDENT-005) have been removed from the local cache
    When the user runs "jolt build -vv app"
    Then no command is executed
    And the lookup of each compile of "lib" and of "app" says it uses a kept fingerprint
    And no lookup says it matched an include record

  @IDENT-004-S02
  Scenario: A changed source sends only its compile back to include records
    Given the kept fingerprints of the task instances "lib" and "app" (IDENT-005) have been removed from the local cache
    When "main.cpp" is edited and the user runs "jolt build -vv app"
    Then the compile of "main.cpp" is executed
    And the lookup of each compile of "lib" says it uses a kept fingerprint
    And the lookup of the compile of "main.cpp" says that no fingerprint is kept under its key

  @IDENT-004-S03
  Scenario: A changed header of a dependency gives the same result as without kept fingerprints
    When "y.h" is edited and the user runs "jolt build -vv app"
    Then the compile of "b.cpp" is executed
    And the compiles of "a.cpp" and "main.cpp" aren't executed
    And the lookups of the compiles of "lib" and of "app" use no kept fingerprint

  @IDENT-004-S04
  Scenario: A kept fingerprint whose artifact is gone is looked up again
    Given the artifact of the compile of "a.cpp" has been removed from the local cache
    And the artifacts of the jobs that read its output have been removed from the local cache
    When the user runs "jolt build app"
    Then the compile of "a.cpp" is executed
    And the build succeeds

  @IDENT-004-S05
  Scenario: A forced build uses no kept fingerprint
    When the user runs "jolt build --force app"
    Then every job of "app" is executed

  @IDENT-004-S06
  Scenario: Kept fingerprints that can't be read are ignored
    Given the kept fingerprints of the compiles of "lib" in the local cache have been overwritten with other bytes
    And the kept fingerprints of the task instances "lib" and "app" (IDENT-005) have been removed from the local cache
    When the user runs "jolt build -vv app"
    Then no command is executed
    And the lookups of the compiles of "lib" match include records
    And the build after it uses kept fingerprints for "lib"

  @IDENT-004-S07
  Scenario: The check fails a build whose kept fingerprint isn't the job's fingerprint
    Given the task "lib" was built and its compiles' fingerprints are kept
    And the kept fingerprint of its job "cxx.compile src/a.cpp.o" has been replaced by another
    When the developer runs "jolt build lib" with JOLT_CHECK_KEPT=1 in the environment
    Then the build fails with an error that names the job "cxx.compile src/a.cpp.o", its kept fingerprint and the fingerprint computed for it
