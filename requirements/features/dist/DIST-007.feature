@DIST-007
Feature: Choose where a build runs and which caches it uses with a build mode
  As a developer
  I want one option, or one setting in my client.conf, that says where my build runs and which caches it uses
  So that I don't combine flags for every build

  Background:
    Given jolt.workspace names a scheduler and a shared cache
    And the user's token may write to the shared cache
    And the task "lib" has one compile job whose artifact is in neither cache

  @DIST-007-S01
  Scenario: Without an option or a client.conf mode, the build is local and uses the shared cache
    Given the user's client.conf sets no mode
    When the user runs "jolt build lib"
    Then the compile job of "lib" runs on the client's machine
    And its artifact is uploaded to the shared cache

  @DIST-007-S02
  Scenario: -ll never connects to the shared cache
    Given the shared cache holds the artifact of the compile job of "lib"
    When the user runs "jolt build -ll lib"
    Then the compile job of "lib" runs on the client's machine
    And the client makes no connection to the shared cache
    And no warning names the shared cache

  @DIST-007-S03
  Scenario: -l fetches a hit from the shared cache
    Given the shared cache holds the artifact of the compile job of "lib"
    When the user runs "jolt build -l lib"
    Then the compile job of "lib" doesn't run
    And its artifact is fetched from the shared cache

  @DIST-007-S04
  Scenario: -r sends jobs to the cluster
    When the user runs "jolt build -r lib"
    Then the compile job of "lib" is sent to the scheduler

  @DIST-007-S05
  Scenario: -rr keeps the client from taking cluster jobs
    Given the client runs on Linux amd64 and its gcc has the identity the scheduler chose
    And every registered worker's CPUs are taken by jobs of another build for the next minute
    When the user runs "jolt build -r -r lib"
    Then no compile job of "lib" runs on the client's machine
    And the compile jobs of "lib" run on the workers once their CPUs are free

  @DIST-007-S06
  Scenario: client.conf sets the default mode
    Given the user's client.conf has the line mode = "remote"
    When the user runs "jolt build -v lib"
    Then the compile job of "lib" is sent to the scheduler
    And the output names the mode remote and client.conf

  @DIST-007-S07
  Scenario: A mode option replaces client.conf's
    Given the user's client.conf has the line mode = "remote"
    When the user runs "jolt build -ll lib"
    Then the compile job of "lib" runs on the client's machine
    And the client makes no connection to the scheduler or the shared cache

  @DIST-007-S08
  Scenario Outline: Two different modes on one command line are a usage error
    When the user runs "jolt build <options> lib"
    Then the command exits with exit code 2
    And the error names "<first>" and "<second>"

    Examples:
      | options                  | first    | second        |
      | -r -l                    | -r       | -l            |
      | --local --remote-only    | --local  | --remote-only |
      | -l -rr                   | -l       | -rr           |

  @DIST-007-S09
  Scenario: An unknown mode in client.conf is an error
    Given line 3 of the user's client.conf is mode = "cluster"
    When the user runs "jolt build lib"
    Then the command fails before the build starts
    And the error names client.conf line 3, "cluster" and the modes local, local-only, remote and remote-only

  @DIST-007-S10
  Scenario: A remote mode from client.conf without a scheduler is an error naming client.conf
    Given jolt.workspace and the user's client.conf name no scheduler
    And line 1 of the user's client.conf is mode = "remote-only"
    When the user runs "jolt build lib"
    Then the command exits with exit code 2 before the build starts
    And the error names remote-only, client.conf line 1, and says it needs a scheduler in jolt.workspace or client.conf

  @DIST-007-S11
  Scenario: A job has the same fingerprint in every mode
    When the user runs "jolt build -ll lib" and then "jolt build -r lib" in a clean copy of the workspace
    Then the compile job of "lib" has the same fingerprint in both builds
