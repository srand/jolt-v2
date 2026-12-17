@PKGCONFIG-002
Feature: Describe a system library by its pkg-config module and use its flags and libraries
  As a recipe author
  I want to name a library's pkg-config module once
  So that C/C++ tasks and Meson and CMake projects get its flags, and an update rebuilds what uses it

  Background:
    Given the machine has GLib installed with "glib-2.0.pc", whose --cflags are "-I/usr/include/glib-2.0 -I/usr/lib/glib-2.0/include" and whose --libs are "-lglib-2.0"
    And "rules/system.rules" contains:
      """
      syslib glib {
        pkgconfig = "glib-2.0"
      }
      """
    And the task "app" uses rule.cxx.executable, requires syslib.glib, and its "main.cpp" includes "glib.h"

  @PKGCONFIG-002-S01
  Scenario: A C++ task compiles and links with the module's flags
    When the user runs "jolt build app"
    Then the compile of "main.cpp" gets -I/usr/include/glib-2.0 and -I/usr/lib/glib-2.0/include
    And the link of "app" gets -lglib-2.0
    And the build succeeds

  @PKGCONFIG-002-S02
  Scenario: An updated header in the module's include directory recompiles
    Given "jolt build app" succeeded
    When "/usr/lib/glib-2.0/include/glibconfig.h" changes and the user runs "jolt build app" again
    Then the compile of "main.cpp" runs again

  @PKGCONFIG-002-S03
  Scenario: A Meson project finds the module through Jolt's pkg-config
    Given the task "pix" uses rule.meson, requires syslib.glib, and its meson.build has dependency('glib-2.0')
    When the user runs "jolt build pix"
    Then dependency('glib-2.0') is found with the module's version and flags

  @PKGCONFIG-002-S04
  Scenario: A module that isn't installed fails the job
    Given the machine has no "glib-2.0.pc"
    When the user runs "jolt build app"
    Then the compile of "main.cpp" fails with an error naming the syslib "glib", the module "glib-2.0" and the machine

  @PKGCONFIG-002-S05
  Scenario: A syslib with both libs and pkgconfig is an evaluation error
    Given the syslib "glib" also sets libs = ["glib-2.0"]
    When the user runs "jolt build app"
    Then the build fails with an evaluation error naming the syslib "glib" and the location of its definition

  @PKGCONFIG-002-S06
  Scenario: In a Nix environment the module's files are identified by store path
    Given the client runs in a Nix shell whose PKG_CONFIG_PATH holds "glib-2.0.pc" from the store path "/nix/store/abc-glib-2.84.0-dev"
    When the user runs "jolt build app"
    Then the fingerprint of the compile of "main.cpp" identifies the module's include files by that store path's name, not their contents

  @PKGCONFIG-002-S07
  Scenario Outline: Compiles of every language get the module's other cflags before cxx.flags
    Given the --cflags of "glib-2.0.pc" also have "-pthread"
    And the task "app" also has the sources "util.c" and "start.S", and sets cxx.flags = ["-O3"]
    When the task "app" is evaluated
    Then the flags of the compile of "<source>" have "-pthread", then "-O3"

    Examples:
      | source   |
      | main.cpp |
      | util.c   |
      | start.S  |
