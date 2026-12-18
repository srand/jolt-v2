@CXX-017
Feature: Compile Windows resources, version information and an application manifest into an executable or DLL
  As a C/C++ developer
  I want to give a Windows program its icons, version information and manifest
  So that it looks and behaves like a finished Windows program, with every toolchain

  Background:
    Given the configuration "windows-amd64-gcc" has os = "windows" and names a MinGW-w64 gcc toolchain
    And "app" is a C++ executable whose "app.rc" holds 'IDI_APP ICON "app.ico"' and includes "resource.h"
    And "app" sets cxx.resources = ["app.rc"] and cxx.candidates = ["app.ico"], and "resource.h" is in cxx.headers

  @CXX-017-S01
  Scenario: A resource script is compiled by windres and linked in
    When the user runs "jolt build app@windows-amd64-gcc"
    Then a cxx.resource job runs windres -O coff on "app.rc" and writes "app.rc.o", which the link gets right after the objects
    And "app.exe" holds the icon IDI_APP with the bytes of "app.ico"

  @CXX-017-S02
  Scenario: Changing a referenced icon rebuilds the resource
    Given "jolt build app@windows-amd64-gcc" succeeded, and then "app.ico" was changed
    When the user runs "jolt build app@windows-amd64-gcc"
    Then the cxx.resource job of "app.rc" and the link run again, and every compile is found in the cache

  @CXX-017-S03
  Scenario: A referenced file outside cxx.candidates isn't readable
    Given "app" sets cxx.candidates = []
    When the user runs "jolt build app@windows-amd64-gcc"
    Then the cxx.resource job of "app.rc" fails with windres's error naming "app.ico"

  @CXX-017-S04
  Scenario: Version information from params
    Given "app" sets cxx.version = "2.5.1" and cxx.version_info = { "CompanyName" = "Acme AB", "FileDescription" = "Acme app" }
    When the user runs "jolt build app@windows-amd64-gcc"
    Then "app.exe" has a VERSIONINFO with FILEVERSION and PRODUCTVERSION 2,5,1,0 and FILETYPE VFT_APP
    And its string table "040904B0" holds CompanyName "Acme AB", FileDescription "Acme app", FileVersion "2.5.1" and ProductVersion "2.5.1"

  @CXX-017-S05
  Scenario: An invalid version is an error
    Given "app" sets cxx.version = "1.70000"
    When the user runs "jolt build app@windows-amd64-gcc"
    Then the build fails with an evaluation error naming "app", "cxx.version" and "1.70000"

  @CXX-017-S06
  Scenario: An unknown version_info key is an error
    Given "app" sets cxx.version = "1.0" and cxx.version_info = { "CompanyNmae" = "Acme AB" }
    When the user runs "jolt build app@windows-amd64-gcc"
    Then the build fails with an evaluation error naming "app" and "CompanyNmae" and listing the standard names

  @CXX-017-S07
  Scenario: A manifest is embedded in a DLL as resource 2
    Given the task "core" is a C++ library with cxx.shared = true and cxx.manifest = "core.manifest"
    When the user runs "jolt build core@windows-amd64-gcc"
    Then "core.dll" holds one RT_MANIFEST resource, with ID 2 and the bytes of "core.manifest"

  @CXX-017-S08
  Scenario: Resources with msvc and llvm-rc
    Given the configuration "windows-amd64-msvc" names an msvc toolchain from a task whose cl is clang-cl, link lld-link and rc llvm-rc
    When the user runs "jolt build app@windows-amd64-msvc"
    Then a cxx.resource job runs llvm-rc on "app.rc" and writes "app.rc.res", and "app.exe" holds the icon IDI_APP

  @CXX-017-S09
  Scenario: Resources on Linux are an error
    Given the configuration "linux-amd64-gcc" has os = "linux"
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the build fails with an evaluation error naming "app", "cxx.resources" and "linux-amd64-gcc"

  @CXX-017-S10
  Scenario: A version on Linux is ignored
    Given the task "tool" is a C++ executable that sets cxx.version = "2.5.1" and no resources
    When the user runs "jolt build tool@linux-amd64-gcc"
    Then the build succeeds with no cxx.resource job

  @CXX-017-S11
  Scenario: Resources are byte-identical in another workspace
    Given "app" sets cxx.version = "2.5.1", and the same commit is checked out at "/home/alice/ws" and at "/srv/ci/build-42/ws"
    When "jolt build app@windows-amd64-gcc" runs in both workspaces with empty caches
    Then both "app.rc.o" and both "app.exe" are byte-identical
