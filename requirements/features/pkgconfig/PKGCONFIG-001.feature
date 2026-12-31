@PKGCONFIG-001
Feature: Meson and CMake projects find their dependencies' pkg-config modules through Jolt's own pkg-config
  As a recipe author
  I want Meson and CMake projects to find libraries other tasks built with pkg-config
  So that I can build them without patching their build, and without picking up the machine's libraries

  Background:
    Given the task "zlib" uses rule.cmake, and its project installs "lib/libz.a", "include/zlib.h" and "lib/pkgconfig/zlib.pc" with prefix=/install
    And the task "pix" uses rule.meson, requires "zlib", and its meson.build has dependency('zlib')

  @PKGCONFIG-001-S01
  Scenario: A Meson project finds a dependency's module, relocated to the staged dependency
    When the user runs "jolt build pix"
    Then dependency('zlib') is found with the version in "zlib.pc"
    And the compiles of "pix" get -I naming the staged install/include of "zlib"
    And the build succeeds

  @PKGCONFIG-001-S02
  Scenario: A CMake project finds a dependency's module with pkg_check_modules
    Given the task "app" uses rule.cmake, requires "zlib", and its CMakeLists.txt has pkg_check_modules(ZLIB REQUIRED zlib)
    When the user runs "jolt build app"
    Then ZLIB_FOUND is true and ZLIB_INCLUDE_DIRS names the staged install/include of "zlib"

  @PKGCONFIG-001-S03
  Scenario: The machine's modules aren't found
    Given the machine has "/usr/lib/pkgconfig/png.pc" and the meson.build of "pix" also has dependency('png')
    When the user runs "jolt build pix"
    Then dependency('png') isn't found, with pkg-config's message "Package png was not found in the pkg-config search path"
    And the meson job fails at configure

  @PKGCONFIG-001-S04
  Scenario: The machine's pkg-config isn't needed
    Given the machine that runs the jobs has no pkg-config and no pkgconf
    When the user runs "jolt build pix"
    Then the build succeeds

  @PKGCONFIG-001-S05
  Scenario: A required module is resolved through the same search path
    Given the task "png" uses rule.cmake, requires "zlib", and installs "png.pc" with Requires: zlib
    And "pix" requires "png" and "zlib", and its meson.build has dependency('libpng')
    When the user runs "jolt build pix"
    Then the --cflags of libpng name the staged install/include of both "png" and "zlib"

  @PKGCONFIG-001-S06
  Scenario: A version constraint the dependency doesn't meet isn't found
    Given "zlib.pc" has Version: 1.2.13 and the meson.build has dependency('zlib', version : '>= 1.3')
    When the user runs "jolt build pix"
    Then the meson job fails at configure with Meson's message that zlib 1.2.13 doesn't satisfy ">= 1.3"

  @PKGCONFIG-001-S07
  Scenario: An unsupported option is named in the error
    Given a custom command of "pix" runs "pkg-config --list-all"
    When the user runs "jolt build pix"
    Then that command fails with a message naming the option "--list-all"

  @PKGCONFIG-001-S08
  Scenario: Imported jobs read the dependency's files by its artifact, not the staging path
    Given "pix" builds per edge (meson.opaque = false)
    When the user runs "jolt build pix" in the workspaces "/home/a/ws" and "/srv/b/ws", which hold the same files
    Then the import job succeeds, and the compile edges that include "zlib.h" wait for the job of "zlib" that produces it
    And each meson.edge job has the same fingerprint in both workspaces

  @PKGCONFIG-001-S09
  Scenario: A file that writes out where it was installed
    Given "zlib" installs a zlib.pc without a prefix variable, whose includedir is "/install/include"
    When a job of "pix" runs "pkg-config --cflags zlib"
    Then it prints -I with the include directory of the staged install tree of "zlib"

  @PKGCONFIG-001-S10
  Scenario: Headers that a library's own headers include
    Given the vorbis.pc of "vorbis" has "Requires.private: ogg", and "ogg" is another task
    When a job of "pix" runs "pkg-config --cflags vorbis"
    Then it prints the -I of vorbis and that of ogg
    And "pkg-config --libs vorbis" doesn't print the libraries of ogg
