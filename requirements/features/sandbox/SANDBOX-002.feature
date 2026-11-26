@SANDBOX-002
Feature: Give every job the system files and devices ordinary programs need
  As a recipe author
  I want ordinary programs to work in the sandbox
  So that I don't have to work around missing devices, users or temp paths

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And a task "t" with one job that runs a command and declares the output "out.txt"

  @SANDBOX-002-S01
  Scenario: The standard devices work
    Given the job's command writes to "/dev/null" and reads 16 bytes from "/dev/urandom"
    When the user runs "jolt build t" in "ws"
    Then the job succeeds

  @SANDBOX-002-S02
  Scenario: Other devices look as if they don't exist
    Given the job's command checks whether "/dev/tty" and "/dev/sda" exist
    When the user runs "jolt build t" in "ws"
    Then the command sees that neither exists
    And the job isn't failed for a sandbox violation

  @SANDBOX-002-S03
  Scenario: /proc shows only the job's own processes
    Given other processes are running on the machine
    And the job's command lists "/proc"
    When the user runs "jolt build t" in "ws"
    Then the command sees only the processes the job started

  @SANDBOX-002-S04
  Scenario: A job sees the number of CPUs it was given
    Given the machine has 16 logical CPUs and the job declares cpus = 4
    And the job's command prints the output of "nproc"
    When the user runs "jolt build t" in "ws"
    Then the command prints "4"

  @SANDBOX-002-S05
  Scenario: A job runs as the synthetic user jolt
    Given the client was started by the user "alice" with uid 1234
    And the job's command prints "id -un", "id -u" and "$USER"
    When the user runs "jolt build t" in "ws"
    Then the command prints "jolt", "1000" and "jolt"
    And neither "alice" nor "1234" appears in the job's environment or fingerprint

  @SANDBOX-002-S06
  Scenario: A program that writes to /tmp writes to the private temp directory
    Given the job's command writes "/tmp/scratch" and reads it back
    When the user runs "jolt build t" in "ws"
    Then the job succeeds
    And "/tmp/scratch" doesn't exist on the machine after the job ends

  @SANDBOX-002-S07
  Scenario: localhost resolves to the private loopback interface
    Given the job's command starts a server on 127.0.0.1 port 8080 and connects to "localhost:8080"
    When the user runs "jolt build t" in "ws"
    Then the job succeeds

  @SANDBOX-002-S08
  Scenario: Windows registry reads work and writes are discarded
    Given a configuration "windows-amd64-msvc" and a Windows machine with msvc
    And the job's command reads "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion" and writes "HKCU\Software\Test"
    When the user runs "jolt build t@windows-amd64-msvc" in "ws"
    Then the job succeeds
    And "HKCU\Software\Test" doesn't exist on the machine after the job ends

  @SANDBOX-002-S09
  Scenario: Changing an allowed system file doesn't change fingerprints
    Given "jolt build t" has succeeded in "ws"
    And the machine's /etc/hosts is changed
    When the user runs "jolt build t" in "ws" again
    Then the job's fingerprint is unchanged and it isn't executed
