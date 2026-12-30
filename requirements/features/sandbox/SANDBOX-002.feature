@SANDBOX-002
Feature: Give every job the system files and devices ordinary programs need
  As a recipe author
  I want ordinary programs to work in the sandbox
  So that I don't have to work around missing devices, users or temp paths

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And a task "t" with one job that runs a command and declares the output "out.txt"
    And unless a scenario says otherwise, the job runs on a Linux machine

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
  Scenario: Windows registry reads work and writes are denied
    Given a configuration "windows-amd64-msvc" and a Windows machine with msvc
    And the job's command reads "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion", then tries to write "HKCU\Software\Test" and ignores the error
    When the user runs "jolt build t@windows-amd64-msvc" in "ws"
    Then the read succeeds and the write is denied
    And the job succeeds
    And "HKCU\Software\Test" doesn't exist on the machine after the job ends

  @SANDBOX-002-S09
  Scenario: Changing an allowed system file doesn't change fingerprints
    Given "jolt build t" has succeeded in "ws"
    And the machine's /etc/hosts is changed
    When the user runs "jolt build t" in "ws" again
    Then the job's fingerprint is unchanged and it isn't executed

  @SANDBOX-002-S10
  Scenario: On macOS, writing /tmp is a violation
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And the job's command writes "/tmp/scratch"
    When the user runs "jolt build --audit t@macos-arm64-clang" in "ws"
    Then the job fails
    And the error names the path "/tmp/scratch" and the access "write"

  @SANDBOX-002-S11
  Scenario: On Windows, an ordinary user's job and what it starts use NUL and named pipes
    Given a Windows machine, and a user who isn't an administrator
    And a job whose command, and a process that it starts, each open NUL many times at once, read and write it, and create a named pipe
    When the user builds the job
    Then the job succeeds
    And each read of NUL was at the end

  @SANDBOX-002-S12
  Scenario: On Windows, jobs that run at once don't see each other's device names, nor does the machine
    Given a Windows machine
    When several jobs run at once, and others after them
    Then each uses its own NUL and its own named pipes
    And the machine's device names are what they were before

  @SANDBOX-002-S13
  Scenario: On macOS, a job reads the settings file of Apple's OpenSSL library
    Given a macOS machine
    And the job's command reads "/etc/ssl/openssl.cnf"
    When the user runs "jolt build --audit t@macos-arm64-clang" in "ws"
    Then the job succeeds
