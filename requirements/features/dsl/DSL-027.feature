@DSL-027
Feature: Apply presets to every task built in a configuration with use preset in its config block
  As a developer
  I want debug and release configurations that set rule params for every task
  So that I choose the variant on the command line instead of in each task

  Background:
    Given "jolt.build" contains:
      """
      preset debug {
        cxx.optimize   = "debug"
        cxx.debug_info = true
      }

      preset release {
        cxx.optimize   = "speed"
        cxx.debug_info = false
        cxx.defines   += ["NDEBUG"]
      }

      task app {
        use rule.cxx.executable
        cxx.sources = ["main.cpp"]
      }
      """
    And "jolt.workspace" contains:
      """
      workspace {
        default_config = linux-amd64-gcc-debug
        rules          = "rules"
      }

      config linux-amd64-gcc-debug {
        os        = "linux"
        arch      = "amd64"
        toolchain = "gcc"
        use preset.debug
      }

      config linux-amd64-gcc-release {
        os        = "linux"
        arch      = "amd64"
        toolchain = "gcc"
        use preset.release
      }
      """

  @DSL-027-S01
  Scenario: A configuration's presets set the params of every task built in it
    When the user runs "jolt build app@linux-amd64-gcc-release"
    Then the compile of "main.cpp" runs g++ with -O2 and -DNDEBUG and without -g

  @DSL-027-S02
  Scenario: The same task in another configuration gets that configuration's presets
    When the user runs "jolt build app@linux-amd64-gcc-debug"
    Then the compile of "main.cpp" runs g++ with -Og and -g and without -DNDEBUG

  @DSL-027-S03
  Scenario: A task's own value replaces the configuration's, and += appends to it
    Given the task "app" also sets cxx.optimize = "size" and cxx.defines += ["APP"]
    When the user runs "jolt build app@linux-amd64-gcc-release"
    Then the compile of "main.cpp" runs g++ with -Os, -DNDEBUG and -DAPP and without -O2

  @DSL-027-S04
  Scenario: A task of an included workspace gets the configuration's presets
    Given "jolt.workspace" also sets include = ["third_party/zlib"]
    And "third_party/zlib" is a workspace with the task "zlib", which uses rule.cxx.library
    And the task "app" requires "zlib"
    When the user runs "jolt build app@linux-amd64-gcc-release"
    Then the compiles of "zlib" run gcc with -O2 and -DNDEBUG

  @DSL-027-S05
  Scenario: A job whose rules don't read a preset's values shares its cache entry between the configurations
    Given "rules/docs.rules" defines the rule "docs", which declares none of the presets' addresses
    And the task "manual" uses rule.docs
    And the user has run "jolt build manual@linux-amd64-gcc-debug"
    When the user runs "jolt build manual@linux-amd64-gcc-release"
    Then every job of "manual" is taken from the local cache

  @DSL-027-S06
  Scenario: A preset that doesn't exist is an error
    Given line 17 of "jolt.workspace" is "  use preset.relase"
    When the user runs "jolt build app@linux-amd64-gcc-release"
    Then the build fails
    And the error names the preset "relase", the configuration "linux-amd64-gcc-release" and "jolt.workspace" line 17

  @DSL-027-S07
  Scenario: An address no rule declares is an error
    Given line 7 of "jolt.build" is "  cxx.optimise = \"speed\"" in the preset "release"
    When the user runs "jolt build app@linux-amd64-gcc-release"
    Then the build fails
    And the error names "cxx.optimise", "jolt.build" line 7 and the configuration "linux-amd64-gcc-release"

  @DSL-027-S08
  Scenario: The execution platform gets its exec block's presets, not the configuration's
    Given the configuration "linux-amd64-gcc-debug" has the block exec { os = "linux" arch = "amd64" use preset.release }
    And the task "app" uses the tool "gen", a C++ executable, which is built in "linux-amd64-gcc-debug.exec"
    When the user runs "jolt build app@linux-amd64-gcc-debug"
    Then the compiles of "gen" run g++ with -O2 and without -g
    And the compile of "main.cpp" runs g++ with -Og and -g

  @DSL-027-S09
  Scenario: A configuration the build doesn't use has its presets checked too
    Given line 17 of "jolt.workspace" is "  use preset.relase"
    When the user runs "jolt build app@linux-amd64-gcc-debug"
    Then the build fails
    And the error names the preset "relase", the configuration "linux-amd64-gcc-release" and "jolt.workspace" line 17

  @DSL-027-S10
  Scenario: A configuration's preset may set an address that a use block reads
    Given the preset "release" also sets app.level = "3"
    And the task "app" has use rule.cxx.executable { defines += ["LEVEL=${app.level}"] }
    When the user runs "jolt build app@linux-amd64-gcc-release"
    Then the compile of "main.cpp" runs g++ with -DLEVEL=3

  @DSL-027-S11
  Scenario: A task's = doesn't drop the += values of a configuration's final preset
    Given "jolt.build" also has preset abi { cxx.defines += ["ABI=2"] }
    And the config block "linux-amd64-gcc-release" also has use final preset.abi
    And the task "app" also sets cxx.defines = ["APP"]
    When the user runs "jolt build app@linux-amd64-gcc-release"
    Then the compile of "main.cpp" runs g++ with -DAPP and -DABI=2 and without -DNDEBUG

  @DSL-027-S12
  Scenario: A task's = at an address a configuration's final preset sets with = is an error
    Given line 2 of "abi/jolt.build" is "  cxx.std = \"c++23\"", in the preset "abi"
    And line 18 of "jolt.workspace" is "  use final preset.abi", in the config block "linux-amd64-gcc-release"
    And line 15 of "jolt.build" is "  cxx.std = \"c++20\"", in the task "app"
    When the user runs "jolt build app@linux-amd64-gcc-release"
    Then the build fails before any job runs
    And the error names cxx.std, "abi/jolt.build" line 2, "jolt.workspace" line 18, "jolt.build" line 15 and the configuration "linux-amd64-gcc-release"

  @DSL-027-S13
  Scenario: In a configuration without the final preset, the task's = applies
    Given the preset "abi", the use final preset.abi line and the task "app" of DSL-027-S12
    When the user runs "jolt build app@linux-amd64-gcc-debug"
    Then the build succeeds
    And the compile of "main.cpp" runs g++ with -std=c++20

  @DSL-027-S14
  Scenario: A task's use preset line of a configuration's final preset changes nothing
    Given "jolt.build" also has preset abi { cxx.std = "c++23" }
    And the config block "linux-amd64-gcc-release" also has use final preset.abi
    And the task "app" also has use preset.abi
    When the user runs "jolt build app@linux-amd64-gcc-release"
    Then the build succeeds
    And the compile of "main.cpp" runs g++ with -std=c++23
