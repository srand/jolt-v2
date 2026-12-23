@DSL-005
Feature: Define named configurations in the workspace
  As a developer or CI pipeline
  I want to build for targets and toolchains by name
  So that one build can cover several platforms

  Background:
    Given "rules/toolchains.rules" defines toolchain gcc14 : gcc { version = "14" } (DSL-023)
    And "jolt.workspace" contains:
      """
      workspace { default_config = linux-amd64-gcc }
      config linux-amd64-gcc {
        os                = "linux"
        arch              = "amd64"
        toolchain = "gcc14"
      }
      config windows-arm64-msvc {
        os        = "windows"
        arch      = "arm64"
        toolchain = "msvc"
      }
      config cortex-m4-gcc {
        os        = "none"
        arch      = "armv7em"
        toolchain = "gcc"
        board     = "stm32f4"
        exec {
          os   = "linux"
          arch = "amd64"
        }
      }
      """

  @DSL-005-S01
  Scenario: Several configurations in one build
    When the user runs "jolt build app@linux-amd64-gcc app@windows-arm64-msvc"
    Then the build has a task instance of "app" for "linux-amd64-gcc" and one for "windows-arm64-msvc"

  @DSL-005-S02
  Scenario: The default configuration is used without @
    When the user runs "jolt build app"
    Then the build has a task instance of "app" for "linux-amd64-gcc"

  @DSL-005-S03
  Scenario: Arbitrary attributes can be read
    Given the task "firmware" sets defines to ["BOARD_${config.board}"]
    When the user runs "jolt build firmware@cortex-m4-gcc"
    Then the task instance of "firmware" has defines ["BOARD_stm32f4"]

  @DSL-005-S04
  Scenario: Reading an undefined attribute is an error
    Given the task "app" reads config.board on line 6 of "app/jolt.build"
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the build fails
    And the error names the attribute "board" and the configuration "linux-amd64-gcc"

  @DSL-005-S05
  Scenario: A bare-metal configuration needs an execution platform
    Given a configuration "bare" with os = "none" and no exec block
    When the user runs any jolt build
    Then the build fails
    And the error names the configuration "bare" and says an exec block is required

  @DSL-005-S06
  Scenario: An unknown configuration is an error
    When the user runs "jolt build app@solaris-sparc"
    Then the build fails
    And the error names the configuration "solaris-sparc"

  @DSL-005-S07
  Scenario: A toolchain list with two C/C++ kinds is an error
    Given the configuration "linux-amd64" in "jolt.workspace" sets toolchain = ["gcc", "clang"], two C/C++ toolchains
    When the user runs "jolt build app"
    Then the build fails with an error naming the configuration "linux-amd64" and saying it names two C/C++ toolchains

  @DSL-005-S08
  Scenario: A configuration name that starts with a digit is an error
    Given line 5 of "jolt.workspace" is "config 64bit-gcc {"
    When the user runs "jolt build lib"
    Then the build fails before any job runs, with an error naming "64bit-gcc" and "jolt.workspace" line 5

  @DSL-005-S09
  Scenario: A configuration name ending in exec is an error
    Given line 5 of "jolt.workspace" is "config arm.exec {"
    When the user runs "jolt build lib"
    Then the build fails before any job runs, with an error naming "arm.exec", "jolt.workspace" line 5 and that exec is reserved

  @DSL-005-S10
  Scenario: A configuration named host is an error
    Given line 5 of "jolt.workspace" is "config host {"
    When the user runs "jolt build lib"
    Then the build fails before any job runs, with an error naming "jolt.workspace" line 5 and saying that host is the builtin configuration

  @DSL-005-S11
  Scenario: The execution platform of another platform has none of the configuration's own attributes
    Given the task "fw" in "cortex-m4-gcc" uses a tool "codegen" built @exec
    And line 3 of "codegen/jolt.build" reads config.board
    When the user runs "jolt build fw@cortex-m4-gcc"
    Then the build fails with an evaluation error naming the attribute "board", the configuration "cortex-m4-gcc.exec" and "codegen/jolt.build" line 3

  @DSL-005-S12
  Scenario: On Windows without msvc the host configuration uses the gcc on PATH
    Given a Windows machine where vswhere finds no msvc installation and MinGW-w64's gcc.exe 14 is on PATH
    And "jolt.workspace" names no host_toolchain
    When the user runs "jolt build lib@host"
    Then the client prints that host uses gcc 14 and the build compiles "lib" with it

  @DSL-005-S13
  Scenario: The host configuration's toolchain is printed by the first build that uses it, not by the next
    Given "jolt.workspace" names no host_toolchain and cc on PATH is gcc
    And a build "jolt build lib@host" of this checkout printed that host uses gcc for linux/amd64
    When the user runs "jolt build lib@host" again
    Then the client prints nothing about the toolchain of host

  @DSL-005-S14
  Scenario: The host configuration's toolchain is printed again when it changes
    Given "jolt.workspace" names no host_toolchain and cc on PATH is gcc
    And a build "jolt build lib@host" of this checkout printed that host uses gcc for linux/amd64
    And the workspace block of "jolt.workspace" now sets host_toolchain = "gcc-gnu", a toolchain defined in "rules/toolchains.rules"
    When the user runs "jolt build lib@host"
    Then the client prints that host uses gcc-gnu for linux/amd64
    And another "jolt build lib@host" prints nothing about the toolchain of host
