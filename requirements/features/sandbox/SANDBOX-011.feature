@SANDBOX-011
Feature: Check jobs for sandbox violations only in a build that audits
  As a developer
  I want my builds not to pay for watching every job, and an audit when I ask for one
  So that builds are fast, and a build that audits names what jobs reach for without declaring it

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And a task "gen" whose job declares the input "gen/in.txt" and the output "out.txt"
    And the job runs on a Linux machine
    And the file "ws/gen/secret.txt" exists and is not declared as an input
    And the job's command reads "ws/gen/secret.txt", ignores the error, writes "${out}/out.txt" and exits with 0

  @SANDBOX-011-S01
  Scenario: A build that doesn't audit doesn't report what a job reaches for
    When the user runs "jolt build gen" in "ws"
    Then the command sees that "ws/gen/secret.txt" doesn't exist
    And the job succeeds and its artifact holds "out.txt"
    And the build reports no sandbox violation

  @SANDBOX-011-S02
  Scenario: A build that audits fails the job and names what it reached for
    When the user runs "jolt build --audit gen" in "ws"
    Then the command sees that "ws/gen/secret.txt" doesn't exist
    And the job fails
    And the error names the job, the path "ws/gen/secret.txt" and the access "read"
    And no artifact is published for the job

  @SANDBOX-011-S03
  Scenario: A workspace can make its builds audit
    Given the workspace block of "ws/jolt.workspace" sets audit = true
    When the user runs "jolt build gen" in "ws"
    Then the job fails
    And the error names the job, the path "ws/gen/secret.txt" and the access "read"

  @SANDBOX-011-S04
  Scenario: --no-audit turns off the audit a workspace asks for
    Given the workspace block of "ws/jolt.workspace" sets audit = true
    When the user runs "jolt build --no-audit gen" in "ws"
    Then the job succeeds
    And the build reports no sandbox violation

  @SANDBOX-011-S05
  Scenario: --audit and --no-audit together are a usage error
    When the user runs "jolt build --audit --no-audit gen" in "ws"
    Then the command fails with a usage error naming "--audit" and "--no-audit"
    And no job runs

  @SANDBOX-011-S06
  Scenario: Without an audit a job is confined all the same
    Given "/usr/bin/git" exists on the machine and the job's rule doesn't use host.git
    And the job's command also writes "ws/gen/generated.h", connects to 93.184.216.34 port 443 and runs "/usr/bin/git --version", ignoring each error
    When the user runs "jolt build gen" in "ws"
    Then "ws/gen/generated.h" doesn't exist afterwards
    And the connection fails and "/usr/bin/git" doesn't run
    And the job succeeds

  @SANDBOX-011-S07
  Scenario: An audit uses the artifacts of builds that didn't audit
    Given the user ran "jolt build gen" in "ws", which succeeded
    When the user runs "jolt build --audit gen" in "ws"
    Then the job doesn't run: its artifact comes from the local cache, with the same fingerprint
    And the build succeeds
    And "jolt build --audit --force gen" runs the job, which fails with the error naming "ws/gen/secret.txt"

  @SANDBOX-011-S08
  Scenario: A worker audits the jobs of a build that audits
    Given a scheduler, a shared cache and a worker "w1" that offers the toolchain of "linux-amd64-gcc"
    And the job's command also connects to 93.184.216.34 port 443, ignoring the error
    When the user runs "jolt build --remote-only --audit gen" in "ws"
    Then the job runs on "w1" and fails
    And the error names the job and the connection to "93.184.216.34:443"
    And "jolt build --remote-only --salt other gen" runs the job on "w1" again, where it succeeds

  @SANDBOX-011-S09
  Scenario: A job with caps.sandbox isn't checked in an audit either
    Given the job's rule has use caps.sandbox
    When the user runs "jolt build --audit gen" in "ws"
    Then the command sees that "ws/gen/secret.txt" doesn't exist
    And the job succeeds

  @SANDBOX-011-S10
  Scenario: audit takes a boolean
    Given the workspace block of "ws/jolt.workspace" sets audit = "yes"
    When the user runs "jolt build gen" in "ws"
    Then the command fails with an error naming "audit", its location in "ws/jolt.workspace" and the value "yes"
    And no job runs

  @SANDBOX-011-S11
  Scenario: On macOS, an audit is refused for an account that isn't an administrator
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And the user's account isn't an administrator of the machine
    When the user runs "jolt build --audit gen@macos-arm64-clang" in "ws"
    Then the command fails with an error saying that an audit on macOS needs an administrator's account
    And no job runs

  @SANDBOX-011-S12
  Scenario: On macOS, an account that isn't an administrator builds without an audit
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And the user's account isn't an administrator of the machine
    And the workspace block of "ws/jolt.workspace" sets audit = true
    When the user runs "jolt build --no-audit gen@macos-arm64-clang" in "ws"
    Then the command gets a permission error for "ws/gen/secret.txt"
    And the job succeeds
    And the build reports no sandbox violation

  @SANDBOX-011-S13
  Scenario: A macOS worker whose account isn't an administrator can't run an audited job
    Given a scheduler, a shared cache and a macOS worker "w1" that offers the toolchain of "macos-arm64-clang"
    And the account "w1" runs as isn't an administrator of its machine
    When the user runs "jolt build --remote-only --audit gen@macos-arm64-clang" in "ws"
    Then the job fails without running
    And the error names the job and "w1" and says that an audit on macOS needs an administrator's account
