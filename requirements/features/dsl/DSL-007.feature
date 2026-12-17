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
    Given the task "image" has requires = [firmware@cortex-m4-gcc, companion]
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
    And a rule used by "firmware" declares tool gen = task codegen@exec
    When the user runs "jolt build firmware@cortex-m4-gcc"
    Then the task instance of "codegen" is built for os "linux" and arch "amd64"

  @DSL-007-S05
  Scenario: Requiring an unknown task is an error
    Given line 3 of "app/jolt.build" is "  requires = [nosuchlib]"
    When the user runs "jolt build app"
    Then the build fails
    And the error names the task "nosuchlib" and "app/jolt.build" line 3

  @DSL-007-S06
  Scenario: A task that pins its configuration is built in it
    Given the task "test" has use config.py-env, and the default configuration is "linux-amd64-gcc"
    When the user runs "jolt build test"
    Then "test" is built in the configuration "py-env"

  @DSL-007-S07
  Scenario: Requesting a pinned task in another configuration is an error
    Given the task "test" has use config.py-env
    When the user runs "jolt build test@linux-amd64-gcc"
    Then the build fails with an evaluation error naming "test", "py-env" and "linux-amd64-gcc"

  @DSL-007-S08
  Scenario: A configuration passes down through every level of requires
    Given the task "image" has requires = [firmware@cortex-m4-gcc], and "firmware" has requires = [hal]
    When the user runs "jolt build image@linux-amd64-gcc"
    Then the build has a task instance of "hal" for "cortex-m4-gcc"
    And no task instance of "hal" for "linux-amd64-gcc"

  @DSL-007-S09
  Scenario: @exec on a configuration's own platform is that configuration
    Given the configuration "linux-amd64-gcc" has no exec block and no use preset lines
    And the task "app" has requires = [codegen@exec, lib], and "lib" has requires = [codegen]
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the build has one task instance of "codegen", for "linux-amd64-gcc"

  @DSL-007-S10
  Scenario: A build request can't use @exec
    When the user runs "jolt build codegen@exec"
    Then the build fails before any job runs, with an error saying that exec names the execution platform of a requiring task's configuration

  @DSL-007-S11
  Scenario: A build request can't name an execution platform
    When the user runs "jolt build codegen@cortex-m4-gcc.exec"
    Then the build fails before any job runs, with an error saying that exec names the execution platform of a requiring task's configuration
