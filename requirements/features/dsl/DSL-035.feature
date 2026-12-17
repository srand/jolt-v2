@DSL-035
Feature: Define a configuration from another configuration with config <name> : <base>
  As a developer
  I want to define a sanitizer or release variant of a configuration by naming only what differs
  So that the target, toolchain and presets the variants share are written once

  Background:
    Given "jolt.build" contains:
      """
      task app {
        use rule.cxx.executable
        cxx.sources = ["main.cpp"]
      }

      task notes {
        use rule.tree
        tree.files = { "notes.txt" = "notes.txt" }
      }
      """
    And "jolt.workspace" contains:
      """
      workspace { default_config = linux-amd64 }

      config linux-amd64-asan : linux-amd64 {
        use preset.cxx.asan
      }

      config linux-amd64 {
        os        = "linux"
        arch      = "amd64"
        toolchain = "gcc"
        board     = "pc"
        use preset.cxx.release
      }
      """

  @DSL-035-S01
  Scenario: A derived configuration gets its base's attributes and presets, and its own presets after them
    Given the task "app" sets cxx.defines += ["BOARD_${config.board}"]
    When the user runs "jolt build app@linux-amd64-asan"
    Then the task instance of "app" is built for os "linux" and arch "amd64" with the gcc toolchain
    And the compile of "main.cpp" runs g++ with -O2, -DNDEBUG, -DBOARD_pc, -fsanitize=address and -fsanitize=undefined

  @DSL-035-S02
  Scenario: An attribute of the derived configuration replaces the base's
    Given the config block of "linux-amd64-asan" also sets toolchain = "clang"
    When the user runs "jolt build app@linux-amd64-asan"
    Then the compile of "main.cpp" runs clang++ with -fsanitize=address
    And "jolt build app@linux-amd64" compiles "main.cpp" with g++

  @DSL-035-S03
  Scenario: A preset of the derived configuration replaces an inherited preset's value
    Given the config block of "linux-amd64-asan" also has "use preset.cxx.debug" after "use preset.cxx.asan"
    When the user runs "jolt build app@linux-amd64-asan"
    Then the compile of "main.cpp" runs g++ with -Og, -g and -DNDEBUG and -fsanitize=address

  @DSL-035-S04
  Scenario: An inherited final preset stays final
    Given "jolt.build" defines preset abi { cxx.defines = ["ABI=2"] } and preset other { cxx.defines = ["X"] }
    And line 12 of "jolt.workspace", in the config block of "linux-amd64", is "  use final preset.abi"
    And line 4 of "jolt.workspace", in the config block of "linux-amd64-asan", is "  use preset.other"
    When the user runs "jolt build app@linux-amd64-asan"
    Then the build fails before any job runs
    And the error names the address "cxx.defines", "jolt.workspace" line 12, "jolt.workspace" line 4 and the configuration "linux-amd64-asan"

  @DSL-035-S05
  Scenario: A configuration derived from a derived configuration gets the whole chain
    Given "jolt.workspace" also contains "config linux-amd64-asan-pc2 : linux-amd64-asan { board = \"pc2\" }"
    And the task "app" sets cxx.defines += ["BOARD_${config.board}"]
    When the user runs "jolt build app@linux-amd64-asan-pc2"
    Then the compile of "main.cpp" runs g++ with -O2, -DNDEBUG, -DBOARD_pc2 and -fsanitize=address

  @DSL-035-S06
  Scenario: An exec block of the derived configuration amends the inherited one field by field
    Given "jolt.workspace" also contains:
      """
      config cortex-m4 {
        os        = "none"
        arch      = "armv7em"
        toolchain = "gcc"
        exec {
          os   = "linux"
          arch = "amd64"
          use preset.cxx.release
        }
      }

      config cortex-m4-arm-host : cortex-m4 {
        exec { arch = "arm64" }
      }
      """
    And the task "fw" requires "codegen@exec", a task that uses rule.cxx.executable
    When the user runs "jolt build fw@cortex-m4-arm-host"
    Then the task instance of "codegen" is built in "cortex-m4-arm-host.exec", for os "linux" and arch "arm64"
    And its compiles run g++ with -O2 and -DNDEBUG

  @DSL-035-S07
  Scenario: A base that doesn't exist is an error
    Given line 3 of "jolt.workspace" is "config linux-amd64-asan : linux-amd46 {"
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names the base "linux-amd46", "jolt.workspace" line 3 and the configurations "linux-amd64" and "linux-amd64-asan"

  @DSL-035-S08
  Scenario: The builtin host configuration can't be a base
    Given line 3 of "jolt.workspace" is "config linux-amd64-asan : host {"
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names "host" and "jolt.workspace" line 3 and says that host is the builtin configuration of the client's machine and can't be a base

  @DSL-035-S09
  Scenario: A cycle of configurations is an error
    Given line 7 of "jolt.workspace" is "config linux-amd64 : linux-amd64-asan {"
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names the configurations "linux-amd64-asan" and "linux-amd64" and "jolt.workspace" lines 3 and 7

  @DSL-035-S10
  Scenario: Jobs that the derived configuration's presets don't reach share the base's cache entries
    Given "jolt build notes@linux-amd64" has succeeded and published its artifacts to the local cache
    When the user runs "jolt build notes@linux-amd64-asan"
    Then the jobs of the task instance of "notes" have the same fingerprints as in "linux-amd64"
    And no job of "notes" runs: its artifacts come from the cache
