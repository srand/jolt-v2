@ENGINE-007
Feature: Force a rebuild of the requested tasks with jolt build --force
  As a developer
  I want to run the jobs of the tasks I asked for again without editing anything
  So that I can check a build from scratch or get past a suspect cached artifact

  Background:
    Given a task "lib" whose job "lib/compile" produces its artifact "archive"
    And a task "app" that requires "lib", whose job "app/link" reads the archive of "lib" and produces its artifact "bin"
    And "jolt build app" has succeeded and every artifact is in the local cache

  @ENGINE-007-S01
  Scenario: The requested task's jobs run again, its dependencies' don't
    When the user runs "jolt build --force app"
    Then "app/link" is executed
    And "lib/compile" is not executed
    And the bin artifact of "app" is at ".jolt/out/linux-amd64-gcc/app/bin/"

  @ENGINE-007-S02
  Scenario: Each forced build runs the jobs again
    Given "jolt build --force app" has succeeded
    When the user runs "jolt build -f app"
    Then "app/link" is executed again, with a fingerprint unlike both earlier ones

  @ENGINE-007-S03
  Scenario: A build without --force doesn't use a forced artifact
    Given "jolt build --force app" has succeeded
    When the user runs "jolt build app"
    Then "app/link" is not executed
    And its fingerprint equals the one from before the forced build

  @ENGINE-007-S04
  Scenario: Forcing a dependency rebuilds what reads it
    When the user runs "jolt build --force lib app"
    Then "lib/compile" and "app/link" are executed

  @ENGINE-007-S05
  Scenario: Forced artifacts of a local build aren't published to the shared cache
    Given the workspace has a shared cache and the client may publish to it
    When the user runs "jolt build --force app"
    Then the shared cache receives no artifact of "app/link"

  @ENGINE-007-S06
  Scenario: With --remote, forced artifacts are published but match no other build
    Given the workspace has a scheduler and a shared cache
    When the user runs "jolt build --remote --force app"
    Then the worker that runs "app/link" publishes its artifact to the shared cache, under a fingerprint that includes the build's taint
    And a later "jolt build --remote app" doesn't hit that artifact
