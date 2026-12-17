@DSL-006
Feature: Fingerprint only the configuration attributes a task reads
  As a developer
  I want unrelated configuration changes not to rebuild my libraries
  So that adding attributes for other kinds of tasks stays cheap

  Background:
    Given a configuration "c" with os = "linux", arch = "amd64", toolchain = "gcc" and board = "stm32f4"
    And the task "lib" reads no configuration attribute except os
    And the task "firmware" reads config.board

  @DSL-006-S01
  Scenario: An unread attribute doesn't change the fingerprint
    When board changes from "stm32f4" to "stm32h7" in "c"
    Then the fingerprints of the jobs of "lib" in "c" are unchanged

  @DSL-006-S02
  Scenario: A read attribute changes the fingerprint
    When board changes from "stm32f4" to "stm32h7" in "c"
    Then the fingerprints of the jobs of "firmware" in "c" change

  @DSL-006-S03
  Scenario: OS, architecture and toolchain always count
    When arch changes from "amd64" to "arm64" in "c"
    Then the fingerprints of the jobs of "lib" in "c" change

  @DSL-006-S04
  Scenario: A read in a preset counts for the task that applies it
    Given the preset "boards" sets cxx.defines = ["BOARD_${config.board}"]
    And the task "app" has use preset.boards and reads no other configuration attribute except os
    When board changes from "stm32f4" to "stm32h7" in "c"
    Then the fingerprints of the jobs of "app" in "c" change
