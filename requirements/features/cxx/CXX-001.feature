@CXX-001
Feature: Embed the same paths in compiled artifacts whichever machine built them
  As a developer debugging a cached C/C++ artifact
  I want every artifact to embed the same fixed paths
  So that one source-path mapping works whoever built it, and equal fingerprints give equal bytes

  Background:
    Given a workspace whose default configuration is "linux-amd64-gcc"
    And "lib/jolt.build" defines a task "lib" that uses rule.cxx.library with the source "a.cpp"
    And "a.cpp" uses __FILE__ and is compiled with debug info

  @CXX-001-S01
  Scenario: Debug info and __FILE__ use the fixed workspace path
    Given the workspace is checked out at "/home/alice/ws"
    When the user runs "jolt build lib" in "/home/alice/ws"
    Then the debug info of "a.o" names the source "/jolt/ws/lib/a.cpp"
    And "a.o" doesn't contain the string "/home/alice/ws"

  @CXX-001-S02
  Scenario: Two machines with different paths build byte-identical objects
    Given the same commit is checked out at "/home/alice/ws" on one machine and at "/srv/ci/build-42/ws" on another
    And both machines have the same gcc binary
    When "jolt build lib" runs on both machines with empty caches
    Then the two "a.o" files are byte-identical
    And their compile jobs have the same fingerprint

  @CXX-001-S03
  Scenario: Dependency paths are mapped too
    Given a task "app" that requires "lib" and includes "lib.h" from the headers artifact of "lib"
    When the user runs "jolt build app"
    Then the debug info of the objects of "app" names "lib.h" under "/jolt/deps/linux-amd64-gcc/lib/headers/"

  @CXX-001-S04
  Scenario: msvc artifacts use the fixed paths under J:\
    Given a configuration "windows-amd64-msvc" and a Windows machine with msvc
    And the workspace is checked out at "C:\Users\alice\ws"
    When the user runs "jolt build lib@windows-amd64-msvc"
    Then the objects and PDB of "lib" name the source "J:\ws\lib\a.cpp"
    And they don't contain the string "C:\Users\alice\ws"

  @CXX-001-S05
  Scenario: clang-cl and lld-link build byte-identical artifacts in two workspaces
    Given a configuration "windows-amd64-msvc" whose msvc toolchain from a task is clang-cl, lld-link and llvm-lib with xwin's CRT and Windows SDK
    And the same commit is checked out at "/home/alice/ws" and at "/srv/ci/build-42/ws" on one Linux machine
    And "lib" is linked into an executable "app" with debug info
    When "jolt build app@windows-amd64-msvc" runs in both workspaces with empty caches
    Then their objects, archives, executables and PDBs are byte-identical
    And none of them contains the string "/home/alice/ws" or "/srv/ci/build-42/ws"
