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
    Given the machine of S01, whose Visual Studio 2022 Build Tools also have the x64-hosted arm64 tools, runs "jolt worker" without a toolchains list
    When it registers with the scheduler
    Then it reports three toolchains of kind msvc: 19.42.34436 for x64, 19.42.34436 for arm64 and 19.29.30154 for x64, each with its cl.exe path and an identity of its own
    And with the configuration "windows-arm64-msvc" that sets exec { os = "windows" arch = "amd64" }, a compile of lib@windows-arm64-msvc is scheduled on it with the identity of its arm64 toolchain, not its x64 one

  @CXX-009-S06
  Scenario: A definition's cl picks the MSVC version it belongs to
    Given the Visual Studio 2022 Build Tools of S01 also hold the MSVC tools 14.38.33130, whose cl.exe reports 19.38.33141, while Microsoft.VCToolsVersion.default.txt names the 19.42.34436 tools
    And "rules/toolchains.rules" defines toolchain msvc1438 : msvc { cl = "C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC/14.38.33130/bin/Hostx64/x64/cl.exe" }
    When the user builds "lib" in a configuration that uses msvc1438
    Then each compile runs that 19.38.33141 cl.exe with /I for the 14.38.33130 include directory, and the archive is made by the lib.exe beside it

  @CXX-009-S07
  Scenario: A second build reuses the kept discovery
    Given the machine of S01, where "jolt build lib@windows-amd64-msvc" has succeeded
    When the user runs "jolt build lib@windows-amd64-msvc" again
    Then neither vswhere.exe nor any cl.exe runs to discover the toolchain, and the compiles' fingerprints are those of the first build

  @CXX-009-S08
  Scenario: An updated installation is discovered again
    Given the machine of S07
    And the Visual Studio Installer has updated the Build Tools to tools whose cl.exe reports 19.43.34808
    When the user runs "jolt build lib@windows-amd64-msvc"
    Then vswhere.exe runs and each compile runs the 19.43.34808 cl.exe
