@DSL-026
Feature: Set the shared cache, scheduler and CA for every workspace in the user's client.conf
  As a developer
  I want my own cluster settings in one file of mine
  So that every checkout uses my test cluster without editing jolt.workspace

  Background:
    Given "~/.config/jolt/client.conf" contains:
      """
      ca = "certs/jolt-test-ca.pem"
      cache     { url = "https://10.200.0.100:9190" }
      scheduler { url = "https://10.200.0.100:9191" }
      """
    And "~/.config/jolt/certs/jolt-test-ca.pem" holds the test cluster's CA certificate
    And the workspace's jolt.workspace sets cache { url = "https://cache.example:9190" }

  @DSL-026-S01
  Scenario: client.conf's settings replace the workspace's
    When the user runs "jolt build --remote lib"
    Then the client connects to the scheduler at "https://10.200.0.100:9191" and the shared cache at "https://10.200.0.100:9190", verifying them with the CA in "~/.config/jolt/certs/jolt-test-ca.pem"

  @DSL-026-S02
  Scenario: A setting client.conf leaves out comes from jolt.workspace
    Given client.conf sets only scheduler { url = "https://10.200.0.100:9191" }
    When the user runs "jolt build lib"
    Then the client uses the shared cache "https://cache.example:9190" of jolt.workspace

  @DSL-026-S03
  Scenario: An http url in client.conf is an error
    Given line 2 of client.conf is "cache { url = \"http://10.200.0.100:9190\" }"
    When the user runs "jolt build lib"
    Then the build fails before it starts, with an error naming client.conf, line 2 and that the url must be https

  @DSL-026-S04
  Scenario: A missing CA file is an error
    Given "~/.config/jolt/certs/jolt-test-ca.pem" doesn't exist
    When the user runs "jolt build lib"
    Then the build fails before it starts, with an error naming client.conf and "certs/jolt-test-ca.pem"

  @DSL-026-S05
  Scenario: Inspect names where each setting came from
    When the user runs "jolt inspect lib -v"
    Then it shows the scheduler and the shared cache from client.conf and the ca from client.conf, each naming that file

  @DSL-026-S06
  Scenario: client.conf sets the interval of the lines that report a long job
    Given client.conf holds running_interval = 2 min, and a job of "lib", the only job that runs, runs for 250 s and prints nothing else meanwhile
    When the user runs "jolt build lib" with stdout redirected to a file
    Then the file has lines that start with "running " and end with "(2 min 0 s)" and "(4 min 0 s)", and no other line that starts with "running "

  @DSL-026-S07
  Scenario: running_interval = 0 s turns the lines off
    Given client.conf holds running_interval = 0 s, and a job of "lib" runs for 70 s
    When the user runs "jolt build lib" with stdout redirected to a file
    Then the file has no line that starts with "running "

  @DSL-026-S08
  Scenario: A running_interval that isn't a duration is an error
    Given client.conf holds running_interval = 60 on its line 3
    When the user runs "jolt build lib"
    Then the build fails before it starts, with an error naming client.conf, line 3 and the value 60
