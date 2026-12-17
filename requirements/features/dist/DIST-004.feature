@DIST-004
Feature: Run, configure, restart and observe the scheduler server
  As a cluster operator
  I want to run the scheduler as one container from one configuration file, and redeploy it at any time
  So that remote builds have a scheduler, and a redeploy never fails anyone's build

  Background:
    Given a Linux host with "/etc/jolt/scheduler.conf" naming the certificate "/etc/jolt/tls/sched.pem", the key "/etc/jolt/tls/sched.key" and the token store "/var/lib/jolt/scheduler/token-store"
    And the certificate is issued for "sched.example" by the private CA in "certs/company-ca.pem"
    And the token store holds a ci token and a worker token

  @DIST-004-S01
  Scenario: The scheduler starts from its configuration file
    When the operator runs "jolt scheduler"
    Then it logs one line naming its version, the listen address ":9091" and that it is ready
    And a client with the ci token can open a build at "https://sched.example:9091"
    And a connection that offers only TLS 1.2 is refused

  @DIST-004-S02
  Scenario: An unknown setting stops the scheduler
    Given "/etc/jolt/scheduler.conf" has the setting "listen_adress"
    When the operator runs "jolt scheduler"
    Then it exits with a non-zero code and an error naming "/etc/jolt/scheduler.conf" and "listen_adress"

  @DIST-004-S03
  Scenario: Command-line options override the file
    When the operator runs "jolt scheduler --listen :9443"
    Then it logs that it listens on ":9443"

  @DIST-004-S04
  Scenario: A listen address in use stops the scheduler
    Given another process listens on port 9091
    When the operator runs "jolt scheduler"
    Then it exits with a non-zero code and an error naming ":9091" and that the address is in use

  @DIST-004-S05
  Scenario: A client resubmits its build after a scheduler restart
    Given "jolt build --remote app" has sent 100 jobs to the scheduler, of which 40 have succeeded
    When the scheduler is restarted
    Then the client's attach to its build is refused as not found
    And the client opens the build again, with the same build id and the 60 jobs that aren't final
    And the build succeeds without running any of the 40 jobs again

  @DIST-004-S06
  Scenario: Workers register again after a restart and late results are ignored
    Given worker "w1" is running a job of build "b1"
    When the scheduler is restarted
    Then "w1" registers again with the new scheduler
    And the result "w1" reports for the job of "b1" is ignored
    And the artifact "w1" uploaded for it stays in the shared cache

  @DIST-004-S07
  Scenario: A client that reconnects within the retention gets what it missed
    Given a remote build whose client loses its connection while 3 jobs finish
    When the client attaches to the build again 30 seconds later
    Then it receives the results of those 3 jobs
    And the build continues

  @DIST-004-S08
  Scenario: A build whose client stays away longer than the retention is stopped
    Given a remote build with 2 running jobs and 10 ready jobs whose client lost its connection
    When 180 seconds pass without the client attaching
    Then the 10 ready jobs are cancelled
    And the 2 running jobs finish and their artifacts are published to the shared cache
    And an attach to the build is refused as not found

  @DIST-004-S09
  Scenario: Stopping the scheduler ends every stream so that clients resubmit
    Given a remote build is running
    When the scheduler receives SIGTERM
    Then it exits with code 0
    And the client sees its stream end as unavailable and resubmits the build once a scheduler is running again

  @DIST-004-S10
  Scenario: The log shows what the scheduler does, but never a token
    Given a worker registers with the worker token and a client opens a build with the ci token
    And a client with a revoked token tries to open a build
    When the operator reads the scheduler's log
    Then it has a line for the worker's registration naming its OS, architecture, CPUs and toolchains
    And a line for the build naming its id, the ci token's id, role "ci" and its priority
    And a line for the refused request naming the revoked token's id
    And no token appears in the log

  @DIST-004-S11
  Scenario: The scheduler runs as a container with only its mounted files
    Given Jolt's container image for linux/amd64 (DIST-009)
    And the configuration file, the certificate and key, and the directory of the token store file are mounted into it
    When a container of it starts with the arguments "scheduler"
    Then the scheduler logs that it is ready
    And after the container is replaced by a new one with the same mounts, the same tokens are accepted

  @DIST-004-S12
  Scenario: Only the token that opened a build may attach to it
    Given a client with the ci token has opened a build and lost its connection
    When a client with a developer token attaches to that build
    Then the attach is refused as permission denied, with an error saying the build was opened by another token
    And the build is still kept for its own client

  @DIST-004-S13
  Scenario: The scheduler doesn't start on macOS
    Given a macOS host
    When the user runs "jolt scheduler"
    Then it exits with code 2 and an error saying the scheduler runs only on Linux

  @DIST-004-S14
  Scenario: With -v the log has a line per job state change
    Given the operator started the scheduler with "jolt scheduler -v"
    When job "lib/compile-a" of a remote build is assigned to worker "w1", runs and succeeds
    Then the log has a line each for "lib/compile-a" becoming staging, running and succeeded, naming the build and "w1"

  @DIST-004-S15
  Scenario: jolt scheduler check succeeds against a ready scheduler without a token
    Given the scheduler is ready
    When the container runtime runs "jolt scheduler check"
    Then it exits with code 0
    And the scheduler's log shows no request from it

  @DIST-004-S16
  Scenario: jolt scheduler check fails when no scheduler answers
    Given no process listens on port 9091
    When the operator runs "jolt scheduler check"
    Then it exits with code 1 and an error naming ":9091" and the reason

  @DIST-004-S17
  Scenario: A resubmitted job doesn't depend on jobs that already succeeded
    Given "jolt build --remote app" has sent the compile jobs of "lib" and the link job of "app", which depends on them
    And the compile jobs have succeeded and the link job hasn't
    When the scheduler is restarted and the client resubmits the build
    Then the resubmitted link job lists none of the compile jobs as dependencies
    And it is staged with the compile jobs' artifacts from the shared cache
    And the build succeeds

  @DIST-004-S18
  Scenario: A job that depends on a job not submitted in the build is refused
    Given a client has opened a build
    When it submits a job with id 7 that depends on the job id 3, which it hasn't submitted
    Then the scheduler ends the build's call as an invalid argument, naming the jobs 7 and 3

  @DIST-004-S19
  Scenario: A build id that isn't 16 bytes is refused
    When a client opens a build with a build id of 8 bytes
    Then the scheduler refuses the open as an invalid argument, saying a build id is 16 bytes
    And an attach to that build id is refused as not found

  @DIST-004-S20
  Scenario: A client that drops during a replay misses nothing when it attaches again
    Given a remote build whose client has received the events up to 10 when its connection drops, and the scheduler has 20 more
    And the client attaches again and its connection drops once it has received the events up to 15
    When the client attaches again
    Then it receives the events 16 to 30, each once and in order
