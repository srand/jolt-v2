@CXX-005
Feature: Build with a toolchain from a Nix shell
  As a developer
  I want to build with the GCC and libraries a nix-shell provides
  So that I get the compiler a project needs without installing it on the machine

  Background:
    Given a shell.nix that provides GCC 16 with Nix's cc-wrapper, and OpenSSL
    And "rules/system.rules" defines syslib openssl { libs = ["ssl", "crypto"] }
    And a task "app" that uses rule.cxx.executable, includes <openssl/ssl.h> and requires syslib.openssl
    And the user is in that nix-shell

  @CXX-005-S01
  Scenario: Compiles and links use the Nix toolchain and libraries
    When the user runs "jolt build app"
    Then the compile of "app" runs the nix-shell's g++ and finds <openssl/ssl.h>
    And the link of "app" links libssl from the nix-shell's OpenSSL

  @CXX-005-S02
  Scenario: The jobs can't read other store paths
    Given /nix/store holds a store path that the toolchain's closures don't contain
    When a compile job of "app" tries to read a file in it
    Then the file doesn't exist for the job

  @CXX-005-S03
  Scenario: Another shell is another toolchain
    Given "jolt build app" has succeeded in the nix-shell
    When shell.nix pins another OpenSSL and the user runs "jolt build app" in the new nix-shell
    Then the toolchain identity differs, and the compile and link of "app" are executed

  @CXX-005-S04
  Scenario: The same shell gives the same fingerprints on another machine
    Given two machines in the same nix-shell, with the same store paths
    When each computes the fingerprint of the compile of "app"
    Then the fingerprints are equal

  @CXX-005-S05
  Scenario: Without nix-store the jobs fail with an error saying so
    Given the PATH finds g++ in /nix/store but no nix-store
    When the user runs "jolt build app"
    Then the compile of "app" fails with an error naming the toolchain and nix-store

  @CXX-005-S06
  Scenario: With --remote, the Nix toolchain's identity comes from the exported environment
    Given jolt.workspace configures a scheduler and a shared cache, and registered Linux amd64 workers with Nix
    When the user runs "jolt build --remote app" in the nix-shell
    Then the client doesn't ask the scheduler to choose an identity for the toolchain
    And the compile of "app" is fingerprinted with the same toolchain identity as in "jolt build app"
