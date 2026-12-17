@CXX-009
Feature: Find an installed msvc and its Windows SDK with vswhere

  @CXX-009-S01
  Scenario: The builtin msvc is the newest installation
    Given a Windows machine with Visual Studio 2022 Build Tools whose cl.exe reports 19.42.34436 and Visual Studio 2019 whose cl.exe reports 19.29.30154, both with the x64 tools, and the Windows SDK 10.0.22621.0
    And the configuration "windows-amd64-msvc" uses the builtin toolchain msvc
    When the user runs "jolt build lib@windows-amd64-msvc" from a plain terminal
    Then each compile runs the 19.42.34436 cl.exe from Hostx64\x64 with /I for the MSVC include directory and the SDK's ucrt, um, shared, winrt and cppwinrt directories

  @CXX-009-S02
  Scenario: A toolchain definition's version picks an older installation
    Given the machine of S01
    And "rules/toolchains.rules" defines toolchain msvc2019 : msvc { version = "19.29" }
    When the user builds "lib" in a configuration that uses msvc2019
    Then each compile runs the 19.29.30154 cl.exe

  @CXX-009-S03
  Scenario: No installation fails the build before it starts
    Given a Windows machine without vswhere.exe
    When the user runs "jolt build lib@windows-amd64-msvc"
    Then the build fails before any job runs, with an error naming the toolchain msvc and vswhere.exe and suggesting the "Desktop development with C++" workload or a toolchain from a task

  @CXX-009-S04
  Scenario: An installation without the tools for the target architecture fails the build
    Given the machine of S01 without the arm64 tools
    When the user runs "jolt build lib@windows-arm64-msvc"
    Then the build fails before any job runs, with an error naming the toolchain msvc and the missing Hostx64\arm64 directory

  @CXX-009-S05
  Scenario: A worker reports its msvc installations
    Given the machine of S01 runs "jolt worker" without a toolchains list
    When it registers with the scheduler
    Then it reports two toolchains of kind msvc, 19.42.34436 and 19.29.30154, with their cl.exe paths and identities
