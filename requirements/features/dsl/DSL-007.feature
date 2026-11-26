@DSL-007
Feature: Declare dependencies that pass configuration down
  As a recipe author
  I want dependencies to follow my task's configuration
  So that I never build a library for the wrong target by accident

  @DSL-007-S01
  Scenario: A dependency inherits the configuration
    Given the task "app" has requires = [lib]
    When the user runs "jolt build app@windows-arm64-msvc"
    Then the build has a task instance of "lib" for "windows-arm64-msvc"

  @DSL-007-S02
  Scenario: A dependency can switch configuration
    Given the task "image" has requires = [firmware [config = cortex-m4-gcc], companion]
    When the user runs "jolt build image@linux-amd64-gcc"
    Then the build has a task instance of "firmware" for "cortex-m4-gcc"
    And a task instance of "companion" for "linux-amd64-gcc"

  @DSL-007-S03
  Scenario: A dependency can bind parameters
    Given the task "app" has requires = [lib { debug = true }]
    When the user runs "jolt build app"
    Then the build has a task instance of "lib" with debug = true

  @DSL-007-S04
  Scenario: A tool is built for the execution platform
    Given the configuration "cortex-m4-gcc" has an exec block with os = "linux" and arch = "amd64"
    And a rule used by "firmware" declares tool gen = task codegen [config = exec]
    When the user runs "jolt build firmware@cortex-m4-gcc"
    Then the task instance of "codegen" is built for os "linux" and arch "amd64"

  @DSL-007-S05
  Scenario: Requiring an unknown task is an error
    Given line 3 of "app/jolt.build" is "  requires = [nosuchlib]"
    When the user runs "jolt build app"
    Then the build fails
    And the error names the task "nosuchlib" and "app/jolt.build" line 3
