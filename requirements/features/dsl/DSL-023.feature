@DSL-023
Feature: Define named toolchains in the rules directory
  As a developer who needs a specific compiler version or an SDK's compiler
  I want to define a toolchain once, based on a builtin one, and name it in configurations
  So that versions and providing tasks belong to the toolchain, not to every configuration

  Background:
    Given "rules/toolchains.rules" contains:
      """
      toolchain gcc13 : gcc { version = "13" }
      toolchain go123 : go { version = "1.23" }
      toolchain poky : gcc { task = poky_sdk }
      """

  @DSL-023-S01
  Scenario: A configuration names a defined toolchain
    Given the configuration "linux-amd64" sets toolchain = ["gcc13", "go123"]
    And gcc 13.2.0 and go 1.23.4 are on PATH
    When the user runs "jolt build app@linux-amd64"
    Then C/C++ jobs use gcc 13.2.0 and Go jobs use go 1.23.4

  @DSL-023-S02
  Scenario: A toolchain whose version isn't found is an error
    Given the configuration "linux-amd64" sets toolchain = "gcc13" and only gcc 14.1.0 is on PATH
    When the user runs "jolt build app@linux-amd64"
    Then the build fails with an error naming the toolchain "gcc13", the version "13" and the version found, 14.1.0

  @DSL-023-S03
  Scenario: A toolchain provided by a task
    Given the task "poky_sdk" exports toolchain { kind = "gcc" ... } (DSL-016) and the configuration "yocto" sets toolchain = "poky"
    When the user runs "jolt build app@yocto"
    Then the compiles of "app" run the drivers that "poky_sdk" exports

  @DSL-023-S04
  Scenario: A toolchain based on another workspace toolchain inherits its settings
    Given "rules/toolchains.rules" also has "toolchain gcc13x : gcc13 { cxx = \"/opt/gcc-13/bin/g++\" }"
    When a configuration names "gcc13x"
    Then its kind is gcc, its version "13", and its C++ driver "/opt/gcc-13/bin/g++"

  @DSL-023-S05
  Scenario: A toolchain with an unknown base is an error
    Given line 4 of "rules/toolchains.rules" is "toolchain x : gccc { version = \"13\" }"
    When the user runs "jolt build app"
    Then the build fails with an error naming "gccc", "rules/toolchains.rules" line 4 and the toolchains there are

  @DSL-023-S06
  Scenario: toolchain.version in a configuration is an error naming the replacement
    Given the configuration "linux-amd64" sets toolchain.version = "13" on line 6 of "jolt.workspace"
    When the user runs "jolt build app"
    Then the build fails with an error naming toolchain.version, "jolt.workspace" line 6, and saying to define a toolchain with version instead
