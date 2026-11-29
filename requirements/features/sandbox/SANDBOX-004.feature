@SANDBOX-004
Feature: Grant a rule's jobs network access with use caps.network
  As a developer whose jobs must reach the network, such as a Dockerfile that installs packages
  I want to grant network access to exactly those jobs
  So that every other job stays confined

  Background:
    Given "rules/fetch.rules" contains:
      """
      rule fetch.npm {
        use host.npm
        use caps.network
        job {
          outputs = ["node_modules/"]
          run     = ["${host.npm}", "ci"]
        }
      }
      """

  @SANDBOX-004-S01
  Scenario: The jobs of a rule that uses caps.network reach the network
    Given the task "web" uses rule.fetch.npm
    When the user runs "jolt build web"
    Then the job of rule.fetch.npm resolves and connects to the npm registry
    And no sandbox error is reported for its connections

  @SANDBOX-004-S02
  Scenario: Other jobs of the same build still have no network
    Given the task "web" also uses a rule whose job runs "curl https://example.com" and doesn't use caps.network
    When the user runs "jolt build web"
    Then that job fails with an error naming it and the host name "example.com"

  @SANDBOX-004-S03
  Scenario: A task passes the capability to a builtin rule in its use block
    Given "app/Dockerfile" has "RUN wget http://example.com/x" and the task "app.image" has use rule.docker.build { use caps.network }
    When the user runs "jolt build app.image"
    Then the docker.build job reaches example.com and the image is built

  @SANDBOX-004-S04
  Scenario: Granting the capability changes the job's fingerprint
    Given "jolt build app.image" succeeded without use caps.network
    When use caps.network is added to its use block and the user runs "jolt build app.image"
    Then the docker.build job is not found in the cache and runs

  @SANDBOX-004-S05
  Scenario: A job with network access is cached like any other
    Given "jolt build web" succeeded
    When the user runs "jolt build web" again
    Then the job of rule.fetch.npm is found in the cache and doesn't reach the network

  @SANDBOX-004-S06
  Scenario: An unknown capability is an evaluation error
    Given line 3 of "rules/fetch.rules" is "  use caps.gpu"
    When the user runs "jolt build web"
    Then the build fails with an evaluation error naming caps.gpu, "rules/fetch.rules" line 3 and the capabilities there are: network

  @SANDBOX-004-S07
  Scenario: caps.network in a task body is an evaluation error
    Given line 2 of "web/jolt.build" is "  use caps.network" in the body of the task "web"
    When the user runs "jolt build web"
    Then the build fails with an evaluation error naming "web/jolt.build" line 2 and saying a capability belongs in a rule or a use block
