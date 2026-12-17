@CACHE-003
Feature: Run the shared cache server from one configuration file, in a container
  As a cluster operator
  I want to run the shared cache from one configuration file in a container
  So that it serves every build safely and survives restarts without exposing partial uploads or tokens

  Background:
    Given a Linux host with "/etc/jolt/cache.conf" naming the certificate "/etc/jolt/tls/cache.pem" and the key "/etc/jolt/tls/cache.key"
    And the storage directory "/var/lib/jolt/cache"

  @CACHE-003-S01
  Scenario: The server starts and says when it is ready
    When the operator runs "jolt cache serve"
    Then it prints one line saying it is ready on ":9090" with storage "/var/lib/jolt/cache"
    And a client with a valid token can look up an artifact over TLS 1.3

  @CACHE-003-S02
  Scenario: Command-line options override the file
    When the operator runs "jolt cache serve --listen :9443"
    Then the server is ready on ":9443"

  @CACHE-003-S03
  Scenario: An unknown setting stops the server before it listens
    Given "/etc/jolt/cache.conf" has the setting "storage_dir" instead of "storage"
    When the operator runs "jolt cache serve"
    Then it exits with a non-zero code and an error naming "/etc/jolt/cache.conf" and "storage_dir"
    And nothing listens on ":9090"

  @CACHE-003-S04
  Scenario: A storage directory the server can't write stops it
    Given "/var/lib/jolt/cache" is owned by another user with mode 0700
    When the operator runs "jolt cache serve"
    Then it exits with a non-zero code and an error naming "/var/lib/jolt/cache"

  @CACHE-003-S05
  Scenario: A partial upload left by a crash is removed at startup
    Given the server was killed while a worker uploaded the artifact of "lib/compile"
    When the operator runs "jolt cache serve" again
    Then a lookup of the fingerprint of "lib/compile" misses
    And no file of that partial upload remains in "/var/lib/jolt/cache"

  @CACHE-003-S06
  Scenario: Stopping lets calls in progress finish
    Given a client is downloading a 2 GiB artifact that takes 10 seconds
    When the server receives SIGTERM
    Then it accepts no new connection
    And the download completes
    And the server exits with code 0

  @CACHE-003-S07
  Scenario: A restart keeps published artifacts
    Given the shared cache holds the artifact of "lib/compile"
    When the server is stopped and started again with the same storage directory
    Then a lookup of the fingerprint of "lib/compile" hits

  @CACHE-003-S08
  Scenario: The health check needs no token
    Given the server is ready
    When the container runtime runs "jolt cache check"
    Then it exits with code 0
    And the server's log shows no request from it

  @CACHE-003-S09
  Scenario: A revoked token is refused without a restart, and the log names only its id
    Given the server is ready and a client uses token "jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampleE" with id "t-7"
    When the operator runs "jolt token revoke t-7" in the container
    Then the client's next request is refused as unauthenticated
    And the server's log has a line with the method, "UNAUTHENTICATED", "t-7" and the client's address
    And the log doesn't contain "jolt_EXAMPLEexampleEXAMPLEexampleEXAMPLEexampleE"

  @CACHE-003-S10
  Scenario: Jolt's container image runs the server as a non-root user
    Given Jolt's container image (DIST-009) is started with the arguments "cache serve", the health command "jolt cache check", and "/etc/jolt" and a volume at "/var/lib/jolt/cache" mounted
    When the container is ready
    Then "jolt cache serve" runs as a user other than root
    And the container's health check reports healthy

  @CACHE-003-S11
  Scenario: A minimum free space as large as the file system is refused at startup
    Given the storage directory is on a 100 GiB file system
    And the configuration file "/etc/jolt/cache.conf" sets min_free to 100 GiB
    When the operator runs "jolt cache serve"
    Then it exits with a non-zero code before it listens
    And the error names "/etc/jolt/cache.conf", "min_free", "100 GiB" and the file system's size of 100 GiB
