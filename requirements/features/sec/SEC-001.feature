@SEC-001
Feature: Authenticate every client and worker with a token over verified TLS
  As a cluster operator
  I want every connection encrypted, verified and authenticated by a token with a role
  So that only the people and machines I choose can read, publish, build or run jobs

  Background:
    Given a scheduler at "https://sched.example:9091" and a shared cache at "https://cache.example:9090"
    And both use certificates issued by the private CA in "certs/company-ca.pem"
    And jolt.workspace has ca = "certs/company-ca.pem"

  @SEC-001-S01
  Scenario: A token is created once, stored as a hash, and imported on the other server
    When the operator runs "jolt token create --role ci" on the scheduler's host
    Then it prints a token that starts with "jolt_" followed by 43 base64url characters
    And "jolt token list" on that host shows its id and role "ci" but not the token
    When the operator pipes that token to "jolt token import --role ci" on the shared cache's host
    Then a client with that token is accepted by both servers

  @SEC-001-S02
  Scenario: A revoked token is refused on its next request
    Given a client whose token is valid on the shared cache
    When the operator revokes the token on the shared cache's host
    Then the client's next request to the shared cache is refused as unauthenticated
    And the scheduler still accepts the token

  @SEC-001-S03
  Scenario: A server certificate from the workspace's CA is trusted
    When the user runs "jolt build --remote app"
    Then the client verifies both servers' certificates against the OS's roots and "certs/company-ca.pem"
    And the build runs

  @SEC-001-S04
  Scenario: An unverifiable certificate ends the connection
    Given jolt.workspace has no ca setting
    When the user runs "jolt build --remote app"
    Then the client refuses the scheduler's certificate with an error naming "sched.example" and the reason
    And no token is sent to it

  @SEC-001-S05
  Scenario: A server without a certificate refuses to start
    Given the shared cache's configuration names no certificate
    When the shared cache is started
    Then it exits with an error saying the certificate and key are missing

  @SEC-001-S06
  Scenario Outline: Roles limit what a token may do
    Given a client whose token has role "<role>"
    When it tries to <action>
    Then the request is <outcome>

    Examples:
      | role      | action                                  | outcome                                            |
      | developer | upload an artifact to the shared cache  | refused as permission denied, naming role developer |
      | ci        | upload an artifact to the shared cache  | accepted                                           |
      | ci        | register as a worker                    | refused as permission denied, naming role ci        |
      | worker    | register as a worker                    | accepted                                           |
      | worker    | submit a build to the scheduler         | refused as permission denied, naming role worker    |

  @SEC-001-S07
  Scenario: JOLT_TOKEN wins over the token file
    Given the token file holds token A and JOLT_TOKEN is set to token B
    When the user runs "jolt build --remote app"
    Then the client authenticates with token B

  @SEC-001-S08
  Scenario: A token file others can read is refused
    Given "~/.config/jolt/token" has mode 0644
    When the user runs "jolt build --remote app"
    Then the command exits with exit code 2
    And the error names "~/.config/jolt/token" and says to run "chmod 600" on it

  @SEC-001-S09
  Scenario: jolt login stores a token without exposing it
    When the user runs "jolt login" and types a token
    Then the token isn't echoed
    And "~/.config/jolt/token" holds the token with mode 0600

  @SEC-001-S10
  Scenario: Without a token, builds still work without the shared cache
    Given no JOLT_TOKEN and no token file
    When the user runs "jolt build app"
    Then the client prints a warning that no token is configured
    And the build runs without the shared cache
    And "jolt build --remote app" exits with exit code 2, saying no token is configured

  @SEC-001-S11
  Scenario: A token never leaks
    Given a client with token "jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampleE"
    When the user runs a build that fails, with --remote and job output
    Then the token appears in no output, log file, error, fingerprint, artifact or job environment

  @SEC-001-S12
  Scenario: jolt token --config chooses which server's token store it manages
    Given a host that runs both the scheduler and the shared cache, with "/etc/jolt/scheduler.conf" and "/etc/jolt/cache.conf"
    When the operator runs "jolt token create --role ci --config /etc/jolt/cache.conf"
    Then the shared cache accepts the new token
    And the scheduler refuses it as unauthenticated

  @SEC-001-S13
  Scenario: A token created by enrollment is valid on both servers and listed with its machine's name
    Given a cluster served with "jolt cluster serve --dir /srv/jolt" whose stores have used the ids t-1 to t-3 in the scheduler's and t-1 to t-5 in the shared cache's
    When the developer machine "laptop" joins with the developer join string (DIST-008)
    Then both the scheduler and the shared cache accept the token "laptop" received
    And "jolt token list --config /srv/jolt/scheduler.conf" and "jolt token list --config /srv/jolt/cache.conf" each list it as t-6, role developer, machine "laptop"

  @SEC-001-S14
  Scenario Outline: jolt token import --if-absent accepts a token the store already holds, without changing it
    Given the scheduler's token store holds the token in "/etc/jolt/import/token" as t-4 with role worker, <state>
    When the operator runs "jolt token --config /etc/jolt/scheduler.conf import --role worker --if-absent --file /etc/jolt/import/token"
    Then it exits with code 0 and prints <output>
    And the store still holds t-4 <state>, and no other token was added

    Examples:
      | state       | output                                     |
      | not revoked | the id t-4                                 |
      | revoked     | a warning that t-4 is revoked and stays so |

  @SEC-001-S15
  Scenario: jolt token import --if-absent fails for a token the store holds with another role
    Given the scheduler's token store holds the token in "/etc/jolt/import/token" as t-4 with role developer
    When the operator runs "jolt token --config /etc/jolt/scheduler.conf import --role ci --if-absent --file /etc/jolt/import/token"
    Then it exits with a non-zero code and an error naming t-4 and the roles developer and ci
    And the store still holds t-4 with role developer
