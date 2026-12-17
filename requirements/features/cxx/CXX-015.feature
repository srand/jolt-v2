@CXX-015
Feature: Split a program's or shared library's debug information into a debug artifact with cxx.split_debug
  As a C/C++ developer
  I want stripped programs with their debug information in a separate artifact
  So that I ship small files and debuggers still find the debug information

  Background:
    Given the configuration "linux-amd64-gcc" names the gcc toolchain
    And "core" is a C++ library with cxx.shared = true, and "app" a C++ executable that requires it

  @CXX-015-S01
  Scenario: preset.cxx.split_debug strips the program and keeps its debug information
    Given a configuration "release" whose config block holds the lines "use preset.release_debug_info" and "use preset.cxx.split_debug"
    When the user runs "jolt build app@release"
    Then ".jolt/out/release/app/bin/app" has no .debug_info section and a .gnu_debuglink naming "app.debug"
    And ".jolt/out/release/app/debug/" holds "app.debug" and ".build-id/<xx>/<rest>.debug" for app's build ID, with app's debug sections

  @CXX-015-S02
  Scenario: The stripped program runs and is tested as before
    Given "app" sets cxx.split_debug = true, and the task "tests" uses rule.googletest.run and requires "app"
    When the user runs "jolt build tests"
    Then the googletest.run job runs the stripped "app" with the stripped "libcore.so" beside it, and succeeds

  @CXX-015-S03
  Scenario: An executable's debug artifact holds its shared libraries' debug information
    Given "core" and "app" set cxx.split_debug = true
    When the user runs "jolt build app"
    Then ".jolt/out/linux-amd64-gcc/app/debug/" holds "app.debug", "libcore.so.debug" and a .build-id entry for each

  @CXX-015-S04
  Scenario: A static library ignores split_debug
    Given the task "util" is a static library that sets cxx.split_debug = true
    When the user runs "jolt build util"
    Then the build succeeds, "libutil.a" keeps its debug information, and "util" has no debug artifact

  @CXX-015-S05
  Scenario: Without debug information there is nothing to split
    Given "app" sets cxx.split_debug = true and cxx.debug_info = false
    When the user runs "jolt build app"
    Then the build succeeds, the link runs no objcopy, and "app" has no debug artifact

  @CXX-015-S06
  Scenario: Debug sections are compressed with zstd unless compress_debug is false
    Given "app" sets cxx.split_debug = true and cxx.compress_debug = false
    When the user runs "jolt build app"
    Then the debug sections of "app.debug" are not compressed, where with the default they are compressed with zstd

  @CXX-015-S07
  Scenario: With msvc the PDB moves into the debug artifact
    Given the configuration "windows-amd64-msvc" names an msvc toolchain, and "core" and "app" set cxx.split_debug = true
    When the user runs "jolt build app@windows-amd64-msvc"
    Then bin holds "app.exe" and "core.dll" and no PDB, and debug holds "app.pdb" and "core.pdb"

  @CXX-015-S08
  Scenario: On macOS the debug information is a dSYM bundle
    Given the configuration "macos-arm64-clang" names the clang toolchain, and "app" sets cxx.split_debug = true
    When the user runs "jolt build app@macos-arm64-clang"
    Then debug holds "app.dSYM" with app's UUID, and "app" in bin keeps its symbol table but has no debugging symbols

  @CXX-015-S09
  Scenario: Split files are byte-identical in another workspace
    Given "app" sets cxx.split_debug = true, and the same commit is checked out at "/home/alice/ws" and at "/srv/ci/build-42/ws"
    When "jolt build app" runs in both workspaces with empty caches
    Then both "bin/app" and both "debug/app.debug" are byte-identical

  @CXX-015-S10
  Scenario: Turning on split_debug relinks without recompiling
    Given "jolt build app" succeeded, and then "app" was changed to set cxx.split_debug = true
    When the user runs "jolt build app"
    Then the link of "app" runs again, and every compile of "app" and "core" is found in the cache

  @CXX-015-S11
  Scenario: A toolchain from a task without objcopy can't split
    Given the toolchain "cross" is provided by the task "sdk", whose export toolchain names cc, cxx and ar but no objcopy
    And "app" sets cxx.split_debug = true
    When the user runs "jolt build app@cross-config"
    Then the build fails before any job runs, with an error naming "cross", "objcopy" and "app"
