@IDENT-005
Feature: Use a task instance's kept fingerprints while what computing them read is unchanged
  As a developer who builds again after changing little
  I want an unchanged task instance to cost one check, not one lookup for each of its jobs
  So that a build whose results are cached starts its first command at once

  Background:
    Given a workspace whose default configuration is "linux-amd64-gcc"
    And a task "lib" that uses rule.cxx.library with the sources "a.cpp" and "b.cpp" and the headers "x.h" and "y.h"
    And a task "app" that requires "lib" and uses rule.cxx.executable with the source "main.cpp", which includes "x.h"
    And "jolt build app" has succeeded and its artifacts, kept evaluations and kept fingerprints are in the local cache

  @IDENT-005-S01
  Scenario: A build with nothing changed looks up no job
    When the user runs "jolt build -vv app"
    Then no command is executed
    And "lib" and "app" each say that their kept fingerprints are used
    And no lookup of a job of "lib" or of "app" is made
    And the summary counts the same jobs as hits as the build before it

  @IDENT-005-S02
  Scenario: A changed source sends only its task instance back to lookups
    When "main.cpp" is edited and the user runs "jolt build -vv app"
    Then the compile of "main.cpp" is executed
    And "lib" says that its kept fingerprints are used
    And "app" says that its kept fingerprints aren't used because "main.cpp" changed

  @IDENT-005-S03
  Scenario: A changed header of a dependency gives the same result as without kept fingerprints
    When "y.h" is edited and the user runs "jolt build -vv app"
    Then the compile of "b.cpp" is executed
    And the compiles of "a.cpp" and "main.cpp" aren't executed
    And "lib" and "app" each say that their kept fingerprints aren't used because a list of candidate headers changed

  @IDENT-005-S04
  Scenario: A task instance that reads the output of a changed one is looked up job by job, without waiting
    When "a.cpp" is edited and the user runs "jolt build -vv app"
    Then the compile of "a.cpp", the archive of "lib" and the link of "app" are executed
    And "app" says that its kept fingerprints aren't used because "lib" doesn't use its own
    And the lookup of the compile of "main.cpp" is made before the compile of "a.cpp" has ended

  @IDENT-005-S05
  Scenario: Kept fingerprints whose artifact is gone aren't used
    Given the artifact of the compile of "a.cpp" has been removed from the local cache
    And the artifacts of the jobs that read its output have been removed from the local cache
    When the user runs "jolt build app"
    Then the compile of "a.cpp" is executed
    And the build succeeds

  @IDENT-005-S06
  Scenario: A forced build uses no kept fingerprints
    When the user runs "jolt build --force app"
    Then every job of "app" is executed

  @IDENT-005-S07
  Scenario: Kept fingerprints that can't be read are ignored
    Given the kept fingerprints of "lib" in the local cache have been overwritten with other bytes
    When the user runs "jolt build -vv app"
    Then no command is executed
    And the jobs of "lib" are looked up
    And the build after it uses the kept fingerprints of "lib"

  @IDENT-005-S08
  Scenario: The check fails a build whose kept fingerprint isn't the job's fingerprint
    Given the kept fingerprint of the job "cxx.compile src/a.cpp.o" of "lib" has been replaced by another
    When the developer runs "jolt build lib" with JOLT_CHECK_KEPT=1 in the environment
    Then the build fails with an error that names the job "cxx.compile src/a.cpp.o", its kept fingerprint and the fingerprint computed for it

  @IDENT-005-S09
  Scenario: A task instance that reads the output of a job of another kind uses its kept fingerprints while that job's fingerprint is the same
    Given a task "gen" whose job, of a rule of the workspace, copies "gen.h.in" to the header "gen.h"
    And "app" requires "gen" too, so that "gen.h" is a candidate header of the compile of "main.cpp"
    And "jolt build app" has succeeded again
    When the user runs "jolt build -vv app"
    Then no command is executed
    And "app" says that its kept fingerprints are used
    And "gen" says nothing of kept fingerprints
    And no lookup of a job of "app" is made

  @IDENT-005-S10
  Scenario: A changed input of a job of another kind sends the task instances that read its output back to lookups
    Given a task "gen" whose job, of a rule of the workspace, copies "gen.h.in" to the header "gen.h"
    And "app" requires "gen" too, so that "gen.h" is a candidate header of the compile of "main.cpp"
    And "jolt build app" has succeeded again
    When "gen.h.in" is edited and the user runs "jolt build -vv app"
    Then the job of "gen" is executed, and no other job is
    And "lib" says that its kept fingerprints are used
    And "app" says that its kept fingerprints aren't used because the job of "gen" has another fingerprint
