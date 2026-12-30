@DSL-018
Feature: Declare libraries installed on the machine and link them
  As a recipe author
  I want to link libraries such as OpenSSL that are installed on the machine
  So that I don't have to build them, and an updated library relinks what uses it

  Background:
    Given jolt.workspace sets rules = "build/rules"
    And "build/rules/system.rules" contains:
      """
      syslib openssl { libs = ["ssl", "crypto"] }
      """
    And the task "net" uses rule.cxx.library and has requires = [syslib.openssl]
    And the task "app" uses rule.cxx.executable and has requires = [net]
    And the machine has "libssl.so" and "libcrypto.so" in its compiler's default library directories

  @DSL-018-S01
  Scenario: An executable links a system library through a static library
    When the user runs "jolt build app"
    Then the link of "app" passes "-lssl" and "-lcrypto" after the archive of "net"
    And the link succeeds

  @DSL-018-S02
  Scenario: An updated system library relinks, and only relinks
    Given "jolt build app" has succeeded and its artifacts are cached
    And "libssl.so" is replaced by a different file
    When the user runs "jolt build app"
    Then the link of "app" has a different fingerprint and is executed
    And no compile job of "app" or "net" is executed

  @DSL-018-S03
  Scenario: Requiring an undefined system library is an error
    Given line 3 of "net/jolt.build" is "  requires = [syslib.libfoo]"
    When the task "net" is evaluated
    Then evaluation fails
    And the error names "syslib.libfoo" and "net/jolt.build" line 3

  @DSL-018-S04
  Scenario: A library that isn't installed fails the link
    Given the definition of openssl has libs = ["ssl", "nosuchlib"]
    When the user runs "jolt build app"
    Then the link of "app" fails
    And the error names "openssl", "nosuchlib" and the machine

  @DSL-018-S05
  Scenario: Two definitions of one system library are an error
    Given "build/rules/more.rules" also defines syslib openssl on line 1
    When the task "net" is evaluated
    Then evaluation fails
    And the error names "build/rules/system.rules" line 1 and "build/rules/more.rules" line 1

  @DSL-018-S06
  Scenario: In a Nix shell, a system library in a store path is identified by its store path name
    Given jolt.workspace names a Nix shell with a Nix toolchain
    And "ssl" resolves to "/nix/store/p7xm3c-openssl-3.4.1/lib/libssl.so", a store path of the shell's closure
    When the fingerprint of the link of "app" is computed
    Then it identifies "ssl" by "p7xm3c-openssl-3.4.1" with "lib/libssl.so", without hashing the file (DIST-005)

  @DSL-018-S07
  Scenario: On macOS a system library is found in Apple's SDK
    Given a macOS machine whose SDK has "usr/lib/libz.tbd"
    And the toolchain's default library directories have no library named z
    When the user runs "jolt build app"
    Then the link of "app" succeeds
    And its fingerprint identifies "z" by the content hash of the SDK's "usr/lib/libz.tbd"
