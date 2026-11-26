@DSL-005
Feature: Define named configurations in the workspace
  As a developer or CI pipeline
  I want to build for targets and toolchains by name
  So that one build can cover several platforms

  Background:
    Given "jolt.workspace" contains:
      """
      workspace { default_config = linux-amd64-gcc }
      config linux-amd64-gcc {
        os                = "linux"
        arch              = "amd64"
        toolchain         = "gcc"
        toolchain.version = "14"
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
