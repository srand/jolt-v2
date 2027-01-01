@DIST-011
Feature: Install a released Jolt client with one command
  As a developer who is new to Jolt
  I want to install it with one command from Getting started
  So that I can build without finding, checking and unpacking an archive myself

  Background:
    Given the releases "2027.1.1" and "2027.2.0" of Jolt, of which "2027.2.0" is the newest
    And a newer pre-release that isn't a release of Jolt

  @DIST-011-S01
  Scenario Outline: The newest release is installed for the user
    Given a <platform> machine without Jolt and a user without root or administrator rights
    When the user runs the install command of Getting started for <platform>
    Then it exits with code 0
    And "<program>" is the client of release "2027.2.0" for "<archive>"
    And the output names the version "2027.2.0" and the full path of "<program>"

    Examples:
      | platform            | archive       | program                                |
      | Linux amd64         | linux-amd64   | ~/.local/bin/jolt                      |
      | Apple silicon macOS | macos-arm64   | ~/.local/bin/jolt                      |
      | Windows amd64       | windows-amd64 | %LOCALAPPDATA%\Programs\jolt\jolt.exe  |

  @DIST-011-S02
  Scenario: Root installs for the whole machine
    Given a Linux machine without Jolt
    When root runs install.sh
    Then "/usr/local/bin/jolt" is the client of release "2027.2.0"

  @DIST-011-S03
  Scenario Outline: A chosen version in a chosen directory
    Given JOLT_VERSION is "2027.1.1" and JOLT_INSTALL_DIR is a directory that doesn't exist
    When the user runs <script>
    Then that directory holds the client of release "2027.1.1"
    And nothing is installed in the default directory

    Examples:
      | script      |
      | install.sh  |
      | install.ps1 |

  @DIST-011-S04
  Scenario: A version that was never released
    Given JOLT_VERSION is "2027.1.99"
    When the user runs the install script
    Then it fails with an error that names "2027.1.99"
    And nothing is installed

  @DIST-011-S05
  Scenario Outline: An archive that doesn't match its checksum is refused
    Given release "2027.1.1" is installed
    And <defect>
    When the user runs the install script
    Then it fails with an error that names the archive
    And the installed program is still the client of release "2027.1.1"

    Examples:
      | defect                                                     |
      | one byte of the archive of "2027.2.0" differs              |
      | the SHA256SUMS of "2027.2.0" has no line for the archive   |

  @DIST-011-S06
  Scenario Outline: A machine without a client in the release
    Given a machine with <machine>
    When the user runs the install script
    Then it fails with an error that names <found> and lists "linux-amd64", "macos-arm64" and "windows-amd64"
    And no archive is downloaded

    Examples:
      | machine           | found           |
      | Linux on arm64    | "linux-arm64"   |
      | an Intel Mac      | "macos-amd64"   |
      | macOS 14          | macOS 14        |
      | FreeBSD on amd64  | "freebsd-amd64" |

  @DIST-011-S07
  Scenario: Running the script again upgrades
    Given release "2027.1.1" is installed in the default directory
    When the user runs the install script
    Then the installed program is the client of release "2027.2.0"
    And no temporary file of the script is left on the machine

  @DIST-011-S08
  Scenario: An interrupted upgrade leaves the installed program working
    Given release "2027.1.1" is installed
    When the connection breaks while the install script downloads the archive
    Then the script fails with an error that names the archive's URL
    And the installed program is still the client of release "2027.1.1"
    And no temporary file of the script is left on the machine

  @DIST-011-S09
  Scenario: The directory isn't on PATH on Linux or macOS
    Given "~/.local/bin" isn't on PATH
    When the user runs install.sh
    Then it prints the line that adds "~/.local/bin" to PATH
    And the user's shell startup files are unchanged

  @DIST-011-S10
  Scenario: The directory is added to the user's PATH on Windows
    Given Jolt's directory isn't on the user's PATH
    When the user runs install.ps1 twice in one PowerShell session
    Then "jolt --help" works in that session and in a new one
    And the user's PATH has Jolt's directory once

  @DIST-011-S11
  Scenario: Another jolt comes first on PATH
    Given legacy Jolt's "/usr/local/bin/jolt" comes before "~/.local/bin" on PATH
    When the user runs install.sh
    Then it exits with code 0 and warns that "/usr/local/bin/jolt" is found first
    And "/usr/local/bin/jolt" is unchanged

  @DIST-011-S12
  Scenario Outline: The AppArmor profile on Ubuntu
    Given an Ubuntu 24.04 machine that restricts unprivileged user namespaces and has no AppArmor profile for Jolt
    When <user> runs install.sh
    Then it exits with code 0
    And the AppArmor profile for "<program>" is installed and loaded
    And "jolt build" runs a sandboxed job

    Examples:
      | user                 | program              |
      | root                 | /usr/local/bin/jolt  |
      | a user who can sudo  | ~/.local/bin/jolt    |

  @DIST-011-S13
  Scenario: A failure on Windows leaves the session open
    Given JOLT_VERSION is "2027.1.99"
    When the user pipes install.ps1 into iex in an open PowerShell session
    Then the session shows the error and stays open
    And the same command run with "powershell -Command" exits with a code other than 0

  @DIST-011-S14
  Scenario: Getting started says how to install Jolt
    Given a reader with a Linux, macOS or Windows machine without Jolt
    When the reader follows the section on installing Jolt in Getting started
    Then "jolt --help" prints Jolt's help in a new terminal
    And the section shows how to choose a version and a directory, upgrade, remove Jolt and install from an archive by hand
    And neither the page nor README.md says that there is no release

  @DIST-011-S15
  Scenario Outline: newuidmap and newgidmap for container images
    Given a <distribution> machine without "newuidmap" and a user who can sudo
    When the user runs install.sh
    Then it says that it installs "<package>" for rule.oci.build
    And "newuidmap" and "newgidmap" are on PATH
    And running install.sh again doesn't run sudo

    Examples:
      | distribution             | package       |
      | Debian                   | uidmap        |
      | Ubuntu                   | uidmap        |
      | Fedora                   | shadow-utils  |
      | Red Hat Enterprise Linux | shadow-utils  |
      | Arch Linux               | shadow        |
      | openSUSE                 | shadow        |
      | Alpine                   | shadow-uidmap |

  @DIST-011-S16
  Scenario Outline: The steps that need root can't be done
    Given an Ubuntu 24.04 machine that lacks the AppArmor profile and uidmap
    And <obstacle>
    When a user without root runs install.sh
    Then it exits with code 0 without waiting for input
    And "~/.local/bin/jolt" is the client of release "2027.2.0"
    And it prints the commands that install the profile for the real path of the user's jolt, and uidmap

    Examples:
      | obstacle                                              |
      | there is no sudo                                      |
      | sudo needs a password and there is no terminal to ask |
