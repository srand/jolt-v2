@ENGINE-008
Feature: Taint every job of a build with jolt build --salt
  As a developer or CI pipeline
  I want to build everything again under a salt of my choice
  So that I start over with fresh artifacts that builds with the same salt still share

  Background:
    Given a task "lib" whose job "lib/compile" produces its artifact "archive"
    And a task "app" that requires "lib", whose job "app/link" reads the archive of "lib" and produces its artifact "bin"
    And "jolt build app" has succeeded and every artifact is in the local cache

  @ENGINE-008-S01
  Scenario: A new salt runs every job of the build again
    When the user runs "jolt build --salt 2026-11 app"
    Then "lib/compile" and "app/link" are executed

  @ENGINE-008-S02
  Scenario: The same salt hits the artifacts of the earlier salted build
    Given "jolt build --salt 2026-11 app" has succeeded
    When the user runs "jolt build -s 2026-11 app"
    Then no command is executed
    And the bin artifact of "app" is at ".jolt/out/linux-amd64-gcc/app/bin/"

  @ENGINE-008-S03
  Scenario: A build without the salt doesn't use salted artifacts
    Given "jolt build --salt 2026-11 app" has succeeded
    When the user runs "jolt build app"
    Then no command is executed
    And the fingerprints of "lib/compile" and "app/link" equal those from before the salted build

  @ENGINE-008-S04
  Scenario: An empty salt is a usage error
    When the user runs "jolt build --salt= app"
    Then the command exits with exit code 2
    And the error names "--salt"
    And no job runs

  @ENGINE-008-S05
  Scenario: Salt and force together
    Given "jolt build --salt 2026-11 app" has succeeded
    When the user runs "jolt build --salt 2026-11 --force app"
    Then "app/link" is executed
    And "lib/compile" is not executed

  @ENGINE-008-S06
  Scenario: Salted artifacts are published to the shared cache
    Given the workspace has a shared cache and the client may publish to it
    When the user runs "jolt build --salt 2026-11 app"
    Then the shared cache receives the artifacts of "lib/compile" and "app/link"
