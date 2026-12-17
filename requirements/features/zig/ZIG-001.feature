@ZIG-001
Feature: Build a Zig program or library with the configuration's zig toolchain
  As a developer who writes Zig
  I want Jolt to build my Zig programs and libraries with the configuration's zig toolchain
  So that they are cached, cross-compiled and built on workers like C/C++, Go and Rust programs

  Background:
    Given "rules/toolchains.rules" defines toolchain zig014 : zig { version = "0.14" } (DSL-023)
    And the configuration "linux-amd64" has os = "linux", arch = "amd64" and toolchain = ["gcc", "zig014"]
    And "hello/main.zig" holds a main function that prints "hello"
    And "hello/jolt.build" contains:
      """
      task hello {
        use rule.zig.executable { name = "hello" }
      }
      """

  @ZIG-001-S01
  Scenario: A Zig program is built and published as the task's program
    When the user runs "jolt build hello@linux-amd64"
    Then one zig.build job runs zig build-exe on "hello/main.zig" with --name hello, -O Debug and -target x86_64-linux
    And the bin artifact of "hello" holds the program "hello" as its program, which prints "hello"

  @ZIG-001-S02
  Scenario: Only a file below the root's directory builds the program again
    Given "jolt build hello@linux-amd64" succeeded
    When the user edits "hello/util.zig", which "hello/main.zig" imports, and runs "jolt build hello@linux-amd64"
    Then the zig.build job runs again
    And after the user edits "README.md" at the workspace root and runs the build again, the zig.build job is found in the cache

  @ZIG-001-S03
  Scenario: A configuration without a zig toolchain can't build Zig
    Given the configuration "linux-amd64" has toolchain = "gcc"
    When the user runs "jolt build hello@linux-amd64"
    Then the build fails with an evaluation error naming "hello", rule.zig.executable and the configuration "linux-amd64", saying it names no zig toolchain

  @ZIG-001-S04
  Scenario: A zig of another version is not used
    Given the only zig on PATH is 0.13.0
    When the user runs "jolt build hello@linux-amd64"
    Then the build fails before it starts with an error naming the toolchain "zig014", the version "0.14" and the version found, 0.13.0

  @ZIG-001-S05
  Scenario: The configuration's arch cross-compiles the program
    Given the configuration "linux-arm64" has os = "linux", arch = "arm64", toolchain = ["zig014"] and exec { os = "linux"  arch = "amd64" }
    When the user runs "jolt build hello@linux-arm64" on a linux amd64 machine
    Then the zig.build job runs there with -target aarch64-linux
    And the program "hello" is an AArch64 ELF executable

  @ZIG-001-S06
  Scenario: With cc, a Zig program calls a C library of a dependency
    Given the task "crc" builds a static C library with rule.cxx.library and exports its headers with "crc.h"
    And "hello" requires "crc", sets zig.cc = true, and "hello/main.zig" calls crc32 through @cImport(@cInclude("crc.h"))
    When the user runs "jolt build hello@linux-amd64"
    Then zig build-exe runs with -I the headers of "crc", the archive of "crc", -lc and -target x86_64-linux-gnu, the environment of the gcc toolchain's target
    And the program runs and calls the C function

  @ZIG-001-S07
  Scenario: A C program links a Zig library
    Given the task "zcrc" uses rule.zig.library with root = "crc.zig", which exports the C function crc32, and exports headers with "zcrc.h"
    And the task "tool" uses rule.cxx.executable, requires "zcrc" and calls crc32
    When the user runs "jolt build tool@linux-amd64"
    Then the archive artifact of "zcrc" has the file "libcrc.a" and the link of "tool" links it with gcc without undefined symbols

  @ZIG-001-S08
  Scenario: No zig cache outlives a job
    Given the user's home directory has a zig global cache "~/.cache/zig"
    When the user runs "jolt build hello@linux-amd64" twice with --force
    Then each zig.build job runs with --cache-dir and --global-cache-dir in its own temp directory
    And neither job reads "~/.cache/zig", and the second job finds nothing the first one compiled

  @ZIG-001-S09
  Scenario: Workers report their zig toolchain and the scheduler chooses its identity
    Given two workers of linux amd64 report zig 0.14.0 with the same identity
    When the user runs "jolt build --remote hello@linux-amd64"
    Then the scheduler chooses that identity for the zig toolchain "zig014"
    And the zig.build job is assigned only to a worker that reports it

  @ZIG-001-S10
  Scenario: An embedded arch needs a target in the zig toolchain's definition
    Given the configuration "mcu" has os = "none", arch = "armv7m", toolchain = ["zig014"] and exec { os = "linux"  arch = "amd64" }
    When the user runs "jolt build hello@mcu"
    Then the build fails with an evaluation error naming "hello", the configuration "mcu" and the arch "armv7m", saying to define a zig toolchain with target

  @ZIG-001-S11
  Scenario: build.zig is not used
    Given "hello/build.zig" and "hello/build.zig.zon" exist and the zon file names a package to fetch
    When the user runs "jolt build hello@linux-amd64"
    Then the zig.build job runs zig build-exe, never zig build, and fetches nothing

  @ZIG-001-S12
  Scenario: Two workspaces at different paths give the same fingerprint, not the same bytes
    Given two workspaces with the same files at "/home/a/ws" and "/home/b/ws" and empty caches
    When the user runs "jolt build hello@linux-amd64" in both
    Then both zig.build jobs have the same fingerprint
    And the debug information of the program built in "/home/a/ws" names "/home/a/ws", and that of the other "/home/b/ws"

  @ZIG-001-S13
  Scenario: A root file that doesn't exist is an evaluation error
    Given "hello/jolt.build" has use rule.zig.executable { root = "src/missing.zig" }
    When the user runs "jolt build hello@linux-amd64"
    Then evaluation fails with an error naming "hello/src/missing.zig" and the task "hello"
    And no job runs

  @ZIG-001-S14
  Scenario: cc = true with a task-provided C/C++ toolchain needs a zig target
    Given the configuration "linux-amd64-sdk" has toolchain = ["sdk", "zig014"], where the toolchain sdk is provided by the task "sdk" (DSL-016)
    And "hello/jolt.build" has use rule.zig.executable { cc = true }
    When the user runs "jolt build hello@linux-amd64-sdk"
    Then evaluation fails with an error naming the task "hello" and the configuration "linux-amd64-sdk", saying to define a zig toolchain with target

  @ZIG-001-S15
  Scenario: In a configuration with an image root, the image's zig builds the program
    Given the configuration "linux-amd64-img" has root = task zigimage and toolchain = ["zig"], where the image of "zigimage" has zig 0.14.1 on its PATH
    When the user runs "jolt build hello@linux-amd64-img"
    Then the zig.build job of "hello" runs the image's zig inside the image
    And the zig toolchain's identity names the image's digest and the path of zig inside it
