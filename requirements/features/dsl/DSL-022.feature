@DSL-022
Feature: Include another workspace's recipes, such as a third-party project's, in the build
  As a developer whose workspace contains a third-party project built with Jolt
  I want to build that project's tasks from its own recipes
  So that I don't describe its build a second time, and share its cache entries

  Background:
    Given the workspace "app-ws" whose jolt.workspace defines the configuration "linux-amd64-gcc" and contains:
      """
      workspace {
        default_config = linux-amd64-gcc
        rules          = "rules"
        include        = ["third_party/lib"]
      }
      """
    And "third_party/lib" holds a jolt.workspace with:
      """
      workspace {
        default_config = linux-arm64-gcc
        rules          = "rules"
        exclude        = ["tests"]
      }
      """
    And "third_party/lib/jolt.build" defines the task "lib" with rule.cxx.library
    And "app/jolt.build" defines the task "app" with rule.cxx.executable and requires = [lib]

  @DSL-022-S01
  Scenario: A task of the including workspace builds an included task from the included recipes
    When the user runs "jolt build app" in "app-ws"
    Then the jobs of "lib" are the ones "third_party/lib/jolt.build" declares
    And "app" links the archive of "lib"
    And the build succeeds

  @DSL-022-S02
  Scenario: The command line requests an included task by its own name
    When the user runs "jolt build lib" in "app-ws"
    Then "lib" is built in the configuration "linux-amd64-gcc"
    And its artifacts are in "app-ws/.jolt/out/linux-amd64-gcc/lib"
    And nothing is written to "third_party/lib/.jolt"

  @DSL-022-S03
  Scenario: A task name defined in both workspaces is an error
    Given "app/jolt.build" also defines a task named "lib"
    When the user runs "jolt build app" in "app-ws"
    Then the build fails with an error naming "app/jolt.build" and "third_party/lib/jolt.build" with the line of each definition of "lib"

  @DSL-022-S04
  Scenario: The included workspace's own exclude list applies to its tree
    Given "third_party/lib/tests/jolt.build" defines the task "lib.tests"
    When the user runs "jolt build lib.tests" in "app-ws"
    Then the build fails with an error saying there is no task named "lib.tests"

  @DSL-022-S05
  Scenario: Included recipes see their own workspace's presets, not the including workspace's
    Given both "app/jolt.build" and "third_party/lib/jolt.build" define a preset named "strict", with different cxx.flags
    And "lib" and "app" each use preset.strict
    When the user runs "jolt build app" in "app-ws"
    Then the compiles of "lib" get the cxx.flags of the preset in "third_party/lib/jolt.build"
    And the compiles of "app" get the cxx.flags of the preset in "app/jolt.build"
    And the build succeeds

  @DSL-022-S06
  Scenario: A rule only the including workspace defines isn't visible to included recipes
    Given only "rules/gen.rules" defines rule.gen
    And "third_party/lib/jolt.build" has use rule.gen in the task "lib"
    When the user runs "jolt build app" in "app-ws"
    Then the build fails with an evaluation error naming rule.gen and the location of the use line in "third_party/lib/jolt.build"

  @DSL-022-S07
  Scenario: An included task's jobs hit the cache entries of the project built on its own
    Given the user ran "jolt build lib@linux-amd64-gcc" in "third_party/lib" on its own, with the local cache "C", where "third_party/lib/jolt.workspace" also defines "linux-amd64-gcc" with the same attributes
    When the user runs "jolt build app" in "app-ws" with the local cache "C"
    Then every job of "lib" is found in the cache
    And only the jobs of "app" run

  @DSL-022-S08
  Scenario: An include entry that names no workspace is an error
    Given the include entry is "third_party/missing", which doesn't exist
    When the user runs "jolt build app" in "app-ws"
    Then the build fails with an error naming the file and line of the include entry and saying "third_party/missing" doesn't exist

  @DSL-022-S09
  Scenario: An include entry outside the workspace root is an error
    Given the include entry is "../lib"
    When the user runs "jolt build app" in "app-ws"
    Then the build fails with an error naming the file and line of the include entry and saying "../lib" is outside the workspace root

  @DSL-022-S10
  Scenario: The same workspace included twice is an error
    Given "third_party/lib/jolt.workspace" includes "deps/zlib"
    And "app-ws/jolt.workspace" also includes "third_party/lib/deps/zlib"
    When the user runs "jolt build app" in "app-ws"
    Then the build fails with an error naming both include entries' files and lines

  @DSL-022-S11
  Scenario: A workspace included by an included workspace is part of the build
    Given "third_party/lib/jolt.workspace" includes "deps/zlib", whose jolt.build defines the task "zlib"
    And "lib" requires zlib
    When the user runs "jolt build app" in "app-ws"
    Then "zlib" is built from "third_party/lib/deps/zlib/jolt.build"
    And the build succeeds
