@DIST-006
Feature: Keep a task's jobs on the client with local = true
  As a developer or release engineer
  I want to mark a task whose jobs must run on my machine
  So that they use its credentials and files even in a distributed build

  Background:
    Given jolt.workspace names a scheduler and a shared cache
    And "app/jolt.build" contains:
      """
      task app.push {
        local    = true
        requires = [app.image]
        use rule.docker.push
      }
      """

  @DIST-006-S01
  Scenario: A local task's jobs run on the client in a remote build
    When the user runs "jolt build --remote app.push"
    Then the jobs of "app.image" may run on workers
    And the docker.push job of "app.push" runs on the client

  @DIST-006-S02
  Scenario: local doesn't change fingerprints
    Given "jolt build app.push" ran with local = true
    When local is removed and the user runs "jolt build app.image"
    Then every job of "app.image" is found in the cache

  @DIST-006-S03
  Scenario: A local value that isn't a bool is an evaluation error
    Given "app.push" sets local = "yes"
    When the user runs "jolt build app.push"
    Then the build fails with an evaluation error naming local, the value "yes" and its location
