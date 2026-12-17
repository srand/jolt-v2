@DSL-016
Feature: Provide a toolchain and environment variables from a task
  As a team that builds with an SDK
  I want a task to provide the SDK's compilers and environment
  So that every job gets them without installing the SDK on every machine

  Background:
    Given "sdk/jolt.build" defines a task "poky_sdk" whose job unpacks "sdk/poky_sdk.tar.xz" into its output as "sdk/"
    And the task exports:
      """
      export toolchain {
        kind    = "gcc"
        cc      = "sdk/bin/aarch64-poky-linux-gcc"
        cxx     = "sdk/bin/aarch64-poky-linux-g++"
        ar      = "sdk/bin/aarch64-poky-linux-ar"
        sysroot = "sdk/sysroots/cortexa53-poky-linux"
      }
      export env {
        PATH                  += ["${root}/sdk/bin"]
        PKG_CONFIG_SYSROOT_DIR = "${root}/sdk/sysroots/cortexa53-poky-linux"
      }
      """
    And jolt.workspace contains:
      """
      config yocto-arm64 {
        os             = "linux"
        arch           = "arm64"
        toolchain      = "poky"
        exec {
          os   = "linux"
          arch = "amd64"
        }
      }
      """
    And a task "app" that uses rule.cxx.executable and requires "poky_sdk"

  @DSL-016-S01
  Scenario: Compiles in the configuration use the task's toolchain
    When the user runs "jolt build app@yocto-arm64"
    Then the compile jobs of "app" run "aarch64-poky-linux-g++" from the staged artifact of "poky_sdk"
    And they use the sysroot from that artifact

  @DSL-016-S02
  Scenario: The toolchain task is built for the execution platform
    When the user runs "jolt build app@yocto-arm64"
    Then "poky_sdk" is built for linux/amd64

  @DSL-016-S03
  Scenario: Any worker with the execution platform can run the jobs
    Given a linux/amd64 worker with no gcc installed
    When the user runs "jolt build --remote app@yocto-arm64"
    Then the compile jobs of "app" may be assigned to that worker

  @DSL-016-S04
  Scenario: A new SDK changes the toolchain identity
    Given "jolt build app@yocto-arm64" has succeeded and is cached
    When "sdk/poky_sdk.tar.xz" is replaced and the user runs "jolt build app@yocto-arm64"
    Then the toolchain identity changes
    And the compile jobs of "app" are executed

  @DSL-016-S05
  Scenario: Exported environment variables reach dependent jobs transitively
    Given a task "lib" that requires "poky_sdk", and "app" requires "lib" instead
    When the jobs of "app" run
    Then their PATH starts with the staged "sdk/bin" of "poky_sdk"
    And PKG_CONFIG_SYSROOT_DIR points into the staged artifact of "poky_sdk"

  @DSL-016-S06
  Scenario: Conflicting exported values are an error
    Given another dependency of "app" exports PKG_CONFIG_SYSROOT_DIR = "/other"
    When the task "app" is evaluated
    Then evaluation fails with an error naming PKG_CONFIG_SYSROOT_DIR, "poky_sdk" and the other task

  @DSL-016-S07
  Scenario: Exporting a variable the sandbox sets is an error
    Given "poky_sdk" also exports HOME = "/home/sdk" on line 9 of "sdk/jolt.build"
    When the task "poky_sdk" is evaluated
    Then evaluation fails with an error naming HOME and "sdk/jolt.build" line 9

  @DSL-016-S08
  Scenario: A toolchain of the wrong kind is an error
    Given config yocto-arm64 sets toolchain = "clang"
    When the user runs "jolt build app@yocto-arm64"
    Then evaluation fails with an error naming "yocto-arm64", "poky_sdk" and the kinds clang and gcc

  @DSL-016-S09
  Scenario: The configuration's toolchain task exports its environment to every job of the configuration
    Given "poky_sdk" exports env { PATH += ["${root}/sdk/bin"] }
    And the task "app" doesn't require "poky_sdk"
    When the user runs "jolt build app@yocto-arm64"
    Then the jobs of "app" have the staged "sdk/bin" of "poky_sdk" first in their PATH
    And "poky_sdk" is built once, for the execution platform

  @DSL-016-S10
  Scenario: A job using an msvc toolchain from a task runs on a worker
    Given "winsdk" exports toolchain { kind = "msvc", cl, link, lib, incpaths, libpaths } of clang-cl, lld-link, llvm-lib and xwin's CRT and Windows SDK
    And the configuration "windows-amd64-msvc" uses the toolchain from "winsdk"
    And a scheduler with one Linux worker and no free CPU on the client
    When the user runs "jolt build -rr lib@windows-amd64-msvc"
    Then the compile, archive and link jobs of "lib" run on the worker with clang-cl, llvm-lib and lld-link from the staged artifact of "winsdk"
    And the build succeeds
