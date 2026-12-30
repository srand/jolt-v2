@DSL-045
Feature: Name the Nix shell of a configuration in its config block
  As a developer whose configurations need different compilers and libraries
  I want each configuration to name the Nix shell it builds in
  So that a build prepares only the shells it uses, and no shell has to hold everything

  Background:
    Given a Linux amd64 client with Nix
    And "jolt.workspace" contains:
      """
      workspace {
        default_config = linux-amd64-gcc
        nix { shell = "shell.nix" }
      }
      config linux-amd64-gcc {
        os        = "linux"
        arch      = "amd64"
        toolchain = "gcc"
      }
      config windows-amd64-gcc {
        os        = "windows"
        arch      = "amd64"
        toolchain = "mingw"
        nix { shell = "nix/windows.nix" }
        exec {
          os   = "linux"
          arch = "amd64"
        }
      }
      """
    And "rules/toolchains.rules" defines toolchain mingw : gcc { cc = "x86_64-w64-mingw32-gcc" cxx = "x86_64-w64-mingw32-g++" }
    And "shell.nix" provides gcc 16 and cmake from "/nix/store/9w3fk2-cmake-3.30.5", and no MinGW-w64
    And "nix/windows.nix" provides the MinGW-w64 gcc 16 and cmake from "/nix/store/4c1zz8-cmake-3.31.2", and no gcc for Linux
    And a task "app" that uses rule.cxx.executable, and a task "proj" that uses rule.cmake

  @DSL-045-S01
  Scenario: A configuration's jobs take their toolchain and host programs from its own shell
    When the user runs "jolt build proj@windows-amd64-gcc"
    Then the cmake job of "proj" runs "/nix/store/4c1zz8-cmake-3.31.2/bin/cmake"
    And it compiles with the x86_64-w64-mingw32-gcc of "nix/windows.nix"

  @DSL-045-S02
  Scenario: Configurations with different shells are built in one build
    When the user runs "jolt build proj@linux-amd64-gcc proj@windows-amd64-gcc"
    Then the cmake job of "proj" in "linux-amd64-gcc" runs "/nix/store/9w3fk2-cmake-3.30.5/bin/cmake"
    And the one in "windows-amd64-gcc" runs "/nix/store/4c1zz8-cmake-3.31.2/bin/cmake"
    And the output has one nix.prepare line for "shell.nix" and one for "nix/windows.nix"

  @DSL-045-S03
  Scenario: Without a workspace shell, only the configuration that names one has a Nix environment
    Given the workspace block of "jolt.workspace" has no nix block
    And gcc 14.1.0 is installed at "/usr/bin/gcc" and is the gcc on the client's PATH
    When the user runs "jolt build app@linux-amd64-gcc app@windows-amd64-gcc"
    Then the compiles of "app" in "linux-amd64-gcc" run "/usr/bin/gcc"
    And those in "windows-amd64-gcc" run the x86_64-w64-mingw32-gcc of "nix/windows.nix"

  @DSL-045-S04
  Scenario: A host program that the configuration's shell lacks isn't taken from the workspace's shell
    Given "shell.nix" provides protoc, "nix/windows.nix" doesn't, and protoc is on the client's own PATH
    And the task "gen" uses a rule whose job uses host.protoc
    When the user runs "jolt build gen@windows-amd64-gcc"
    Then the build fails with an error naming "protoc" and the machine

  @DSL-045-S05
  Scenario: Tools for the execution platform are built with the workspace's shell
    Given the task "app" uses a tool "codegen" built @exec
    When the user runs "jolt build app@windows-amd64-gcc"
    Then "codegen" is compiled in "windows-amd64-gcc.exec" with the gcc 16 of "shell.nix"
    And its compiles have the fingerprints they have in "jolt build codegen@linux-amd64-gcc"

  @DSL-045-S06
  Scenario: A shell that the build doesn't use isn't evaluated
    Given "nix/windows.nix" doesn't exist
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the build succeeds
    And the output has no nix.prepare line for "nix/windows.nix"

  @DSL-045-S07
  Scenario: A requested configuration's shell that can't be prepared fails the build before it starts
    Given "nix/windows.nix" refers to a package that doesn't exist
    When the user runs "jolt build app@linux-amd64-gcc app@windows-amd64-gcc"
    Then the command exits with exit code 2 before any job runs
    And the error names "nix/windows.nix", the configuration "windows-amd64-gcc", the exit status of the Nix program that failed and the reason it printed

  @DSL-045-S08
  Scenario: The shell of a configuration reached through a dependency fails the task instance that needs it
    Given the task "bundle" has requires = [app@windows-amd64-gcc]
    And "nix/windows.nix" doesn't exist
    When the user runs "jolt build bundle@linux-amd64-gcc"
    Then the build fails with an error naming "app@windows-amd64-gcc", the configuration "windows-amd64-gcc" and "nix/windows.nix"

  @DSL-045-S09
  Scenario: A derived configuration gets its base's shell unless it names its own
    Given "jolt.workspace" also has config windows-debug : windows-amd64-gcc { }
    And config windows-next : windows-amd64-gcc { nix { shell = "nix/windows-next.nix" } }
    When the user runs "jolt build app@windows-debug app@windows-next"
    Then the compiles of "app" in "windows-debug" run the compiler of "nix/windows.nix"
    And those in "windows-next" run the compiler of "nix/windows-next.nix"

  @DSL-045-S10
  Scenario: A shell outside the workspace is an error even for a configuration that isn't used
    Given the nix block of "windows-amd64-gcc" on line 14 of "jolt.workspace" is nix { shell = "../windows.nix" }
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the command exits with exit code 2 before any job runs
    And the error names nix.shell, "../windows.nix", the configuration "windows-amd64-gcc" and "jolt.workspace" line 14

  @DSL-045-S11
  Scenario: A remote build exports each environment and its jobs run in their own
    Given a scheduler, a shared cache and a registered Linux amd64 worker with Nix whose Nix binary cache holds every store path of both shells
    When the user runs "jolt build --remote-only proj@linux-amd64-gcc proj@windows-amd64-gcc"
    Then the worker runs the cmake job of "proj" in "linux-amd64-gcc" with "/nix/store/9w3fk2-cmake-3.30.5/bin/cmake"
    And the one in "windows-amd64-gcc" with "/nix/store/4c1zz8-cmake-3.31.2/bin/cmake"
    And no job fails with a fingerprint mismatch

  @DSL-045-S12
  Scenario: Two configurations that name the same shell share its preparation and their fingerprints
    Given "jolt.workspace" also has config linux-other : linux-amd64-gcc { nix { shell = "./shell.nix" } }
    And "jolt build app@linux-amd64-gcc" has succeeded
    When the user runs "jolt build app@linux-amd64-gcc app@linux-other"
    Then no compile of "app" runs
    And "shell.nix" is prepared once

  @DSL-045-S13
  Scenario: A configuration that names both a shell and a root image is an error
    Given the config block of "windows-amd64-gcc" also sets root = task mingw.image
    When the user runs "jolt build app@windows-amd64-gcc"
    Then the command exits with exit code 2 before any job runs
    And the error names the configuration "windows-amd64-gcc", its nix block and its root

  @DSL-045-S14
  Scenario: A remote job can't use an installed toolchain in a configuration with a shell of its own
    Given the toolchain mingw sets cc = "/usr/bin/x86_64-w64-mingw32-gcc" and cxx = "/usr/bin/x86_64-w64-mingw32-g++"
    When the user runs "jolt build --remote app@windows-amd64-gcc"
    Then the compiles of "app" fail without being sent to the cluster
    And the error names the job, the toolchain "mingw", "/usr/bin/x86_64-w64-mingw32-g++" and "nix/windows.nix"

  @DSL-045-S15
  Scenario: A nix block in an exec block is an error
    Given the exec block of "windows-amd64-gcc" has nix { shell = "shell.nix" } on line 18 of "jolt.workspace"
    When the user runs "jolt build app"
    Then the command exits with exit code 2 before any job runs
    And the error names "jolt.workspace" line 18
