@ENGINE-012
Feature: Remove build results with jolt clean
  As a developer
  I want to throw away build results
  So that I can free disk space or start over

  Background:
    Given a task "lib" and a task "app" that requires "lib"
    And "jolt build app" has succeeded, so the local cache holds the artifacts of both

  @ENGINE-012-S01
  Scenario: One task's results are removed
    When the user runs "jolt clean app"
    Then the local cache no longer holds the artifacts of the jobs of "app"
    And it still holds those of "lib"
    And ".jolt/out/linux-amd64-gcc/app" doesn't exist

  @ENGINE-012-S02
  Scenario: The next build rebuilds only what was removed
    Given "jolt clean app" has succeeded
    When the user runs "jolt build app"
    Then the jobs of "app" are executed, and those of "lib" are not

  @ENGINE-012-S03
  Scenario: Everything is removed after confirmation
    Given stdin is a terminal
    When the user runs "jolt clean" and confirms
    Then .jolt/out, .jolt/log, .jolt/compdb and every artifact and include record of the local cache are removed
    And the output says how much disk space was freed

  @ENGINE-012-S04
  Scenario: Without a terminal, removing everything needs --yes
    Given stdin isn't a terminal
    When the user runs "jolt clean"
    Then nothing is removed and the command exits with exit code 2

  @ENGINE-012-S06
  Scenario: --yes removes everything without asking
    Given stdin isn't a terminal
    When the user runs "jolt clean --yes"
    Then .jolt/out, .jolt/log, .jolt/compdb and every artifact and include record of the local cache are removed

  @ENGINE-012-S05
  Scenario: An artifact a running build holds is kept
    Given another build holds the artifact of the compile of "lib"
    When the user runs "jolt clean --yes"
    Then that artifact is still in the local cache
    And the output names it as skipped

  @ENGINE-012-S07
  Scenario: Removing everything removes the image roots that no job uses
    Given the local cache holds the roots of two images, and a running build has a job staged in one of them
    When the user runs "jolt clean --yes"
    Then the other root is removed, and the root in use is kept with a line naming its directory and saying a running job uses it

  @ENGINE-012-S08
  Scenario: Removing one task's results keeps the image roots
    Given "app" is built in a configuration with a root (SANDBOX-008), so the local cache holds the root of its image
    When the user runs "jolt clean app"
    Then the artifacts of the jobs of "app" are removed, and the image root is kept

  @ENGINE-012-S09
  Scenario: Staging directories left by killed builds are removed
    Given a build was killed while a job of "lib" was staged, so its staging directory is left in the local cache
    And another build is running a job, whose staging directory is in the local cache
    When the user runs "jolt clean app"
    Then the killed build's staging directory is removed
    And the running job's staging directory is kept
