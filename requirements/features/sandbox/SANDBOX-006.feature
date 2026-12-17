@SANDBOX-006
Feature: Grant a rule's jobs a named device with use caps.device.<name>
  As a developer who tests on embedded hardware
  I want jobs to use a board's device, one job at a time
  So that hardware-in-the-loop tests run as part of the build

  Background:
    Given "~/.config/jolt/machine.conf" contains "machine { devices { board1 = \"/dev/ttyUSB0\" } }"
    And "rules/hil.rules" has rule hil.flash with use caps.device.board1, whose job flashes and tests firmware over the device

  @SANDBOX-006-S01
  Scenario: A job with caps.device.board1 uses the device
    Given the task "fw.test" uses rule.hil.flash
    When the user runs "jolt build fw.test"
    Then the job of rule.hil.flash can read and write /dev/ttyUSB0, and no other device

  @SANDBOX-006-S02
  Scenario: A device is used by one job at a time
    Given the tasks "fw.test" and "boot.test" both use rules with caps.device.board1
    When the user runs "jolt build fw.test boot.test"
    Then their jobs that use board1 never run at the same time, also across builds on the machine

  @SANDBOX-006-S03
  Scenario: A device the machine doesn't declare can't be used
    Given "machine.conf" declares no board1
    When the user runs "jolt build fw.test"
    Then the job fails with an error naming it, caps.device.board1 and saying the machine declares no device board1

  @SANDBOX-006-S04
  Scenario: A remote build places the job on the worker that has the device
    Given worker "w1" declares board1 in worker.conf and worker "w2" doesn't
    When the user runs "jolt build --remote fw.test"
    Then the job of rule.hil.flash is assigned to "w1"

  @SANDBOX-006-S05
  Scenario: The machine file sets the machine's CPU limit
    Given "~/.config/jolt/machine.conf" contains "machine { cpus = 2 }" on a machine with 8 logical CPUs
    And the task "many" has 6 jobs of 1 CPU each that don't depend on each other
    When the user runs "jolt build many"
    Then at most 2 of its jobs run at the same time

  @SANDBOX-006-S06
  Scenario: On Windows, a devices block in the machine file is an error
    Given a client on Windows whose machine file has "devices { probe = \"COM3\" }" on line 3
    When the user runs "jolt build app"
    Then the build fails before it starts, with an error naming the machine file and line 3 and saying Windows machines offer no devices
