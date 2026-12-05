@SANDBOX-009
Feature: Let a rule's jobs run Jolt sandboxes of their own with use caps.sandbox
  As a developer whose tests start Jolt sandboxes
  I want those sandboxes to detect their own violations inside a job
  So that the tests of Jolt's sandbox run as jobs, and the outer job stays confined

  Background:
    Given "rules/selftest.rules" has rule selftest.run with use caps.sandbox, whose job runs the test program "sbtest"
    And the task "jolt.verify" uses rule.selftest.run

  @SANDBOX-009-S01
  Scenario: A sandbox the job starts detects its own violations
    Given "sbtest" starts a Jolt sandbox whose command reads "secret.txt" of the workspace, which that sandbox doesn't show, and expects the violation
    When the user runs "jolt build jolt.verify"
    Then "sbtest" sees its sandbox report "read <workspace>/secret.txt" and exits with 0
    And the job of rule.selftest.run succeeds

  @SANDBOX-009-S02
  Scenario: What the job can't see stays hidden, without a violation
    Given "sbtest" itself reads "secret.txt" of the workspace, which isn't a declared input, and prints whether that worked
    When the user runs "jolt build jolt.verify"
    Then "sbtest" prints that "secret.txt" doesn't exist
    And no sandbox error is reported for the job

  @SANDBOX-009-S03
  Scenario: Granting the capability changes the job's fingerprint
    Given "jolt build jolt.verify" succeeded without use caps.sandbox in rule.selftest.run
    When use caps.sandbox is added to rule.selftest.run and the user runs "jolt build jolt.verify"
    Then the job of rule.selftest.run is not found in the cache and runs
