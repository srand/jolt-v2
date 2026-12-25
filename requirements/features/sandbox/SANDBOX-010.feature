@SANDBOX-010
Feature: Run 32-bit programs, and programs a registered emulator runs, in a job's sandbox
  As a developer whose toolchain or tests use 32-bit programs or programs of another architecture
  I want them to run inside the job's sandbox, checked like the machine's own programs
  So that a Yocto SDK's tools and emulated target tests build and run with Jolt

  @SANDBOX-010-S01
  Scenario: An i386 program runs in a job's sandbox
    Given the x86-64 machine and a task "t" whose job runs "bin/hello32", an i386 program from the workspace that prints "hello"
    When the user runs "jolt build t" in "ws"
    Then the job succeeds and its output is "hello"

  @SANDBOX-010-S02
  Scenario: An i386 program reading a file outside the job's inputs is reported like a 64-bit one
    Given the job of "t" runs an i386 program that opens "/home/user/.ssh/id_rsa", which exists on the machine
    When the user runs "jolt build --audit t" in "ws"
    Then the program sees that the file doesn't exist
    And the job fails with the violation of SANDBOX-001 naming "/home/user/.ssh/id_rsa", as it would for a 64-bit program

  @SANDBOX-010-S03
  Scenario: An i386 program connecting to the network is reported like a 64-bit one
    Given the job of "t" runs an i386 program that connects to 93.184.216.34 port 80 through socketcall
    When the user runs "jolt build --audit t" in "ws"
    Then the job fails with the network violation of SANDBOX-001 naming 93.184.216.34

  @SANDBOX-010-S04
  Scenario: An ARM program runs through an emulator registered with the F flag
    Given the machine has qemu-arm registered with binfmt_misc with the F flag, and a task "armtest" whose job runs "bin/test-arm", an ARM program
    When the user runs "jolt build armtest" in "ws"
    Then the job succeeds and its output is what "bin/test-arm" printed

  @SANDBOX-010-S05
  Scenario: With caps.emulation, an emulator registered without the F flag runs in the sandbox
    Given the machine has qemu-arm registered with binfmt_misc without the F flag, as "/usr/bin/qemu-arm"
    And the rule of "armtest" declares use caps.emulation
    When the user runs "jolt build armtest" in "ws"
    Then the job succeeds and its output is what "bin/test-arm" printed

  @SANDBOX-010-S06
  Scenario: Without caps.emulation, an emulator registered without the F flag is named in the error
    Given the machine has qemu-arm registered with binfmt_misc without the F flag, as "/usr/bin/qemu-arm"
    And the rule of "armtest" doesn't declare caps.emulation
    When the user runs "jolt build --audit armtest" in "ws"
    Then the job fails with an error naming "bin/test-arm", "/usr/bin/qemu-arm" and caps.emulation

  @SANDBOX-010-S07
  Scenario: A job with caps.emulation on a machine without registered emulators fails before it runs
    Given the machine has no enabled binfmt_misc registration
    And the rule of "armtest" declares use caps.emulation
    When the user runs "jolt build armtest" in "ws"
    Then the job fails before its command runs, with an error naming the job and caps.emulation and saying no emulator is registered with binfmt_misc

  @SANDBOX-010-S08
  Scenario: A job with caps.emulation goes to a worker that offers it
    Given a cluster with worker "w1", which has no binfmt_misc registration, and worker "w2", which has qemu-arm registered
    And the rule of "armtest" declares use caps.emulation
    When the user runs "jolt build --remote armtest" in "ws"
    Then the job runs on "w2"
