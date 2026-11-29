@SANDBOX-005
Feature: Grant a rule's jobs /dev/kvm with use caps.kvm
  As a developer whose tests boot virtual machines or emulators
  I want jobs to use KVM where the machine has it
  So that VM-based tests run fast inside the sandbox

  Background:
    Given "rules/vm.rules" has rule vm.test with use caps.kvm and use host.qemu, whose job boots a test image with -enable-kvm

  @SANDBOX-005-S01
  Scenario: A job with caps.kvm uses /dev/kvm
    Given the machine has /dev/kvm, readable and writable by the user, and the task "img.test" uses rule.vm.test
    When the user runs "jolt build img.test"
    Then the job of rule.vm.test opens /dev/kvm and the test image boots

  @SANDBOX-005-S02
  Scenario: A machine without KVM can't run the job
    Given the machine has no /dev/kvm
    When the user runs "jolt build img.test"
    Then the job fails with an error naming it, caps.kvm and saying the machine has no usable /dev/kvm

  @SANDBOX-005-S03
  Scenario: A remote build places the job on a worker with KVM
    Given worker "w1" has /dev/kvm and worker "w2" hasn't
    When the user runs "jolt build --remote img.test"
    Then the job of rule.vm.test is assigned to "w1"
