@CXX-013
Feature: Build with link-time optimization, hardening and frame pointers through typed params, and apply them with builtin presets
  As a C/C++ developer
  I want link-time optimization, hardening and frame pointers from one portable setting or preset
  So that whole configurations get them consistently on every toolchain

  Background:
    Given the configuration "linux-amd64-gcc" names the gcc toolchain
    And "lib" is a static C++ library and "app" a C++ executable that requires it

  @CXX-013-S01
  Scenario: preset.cxx.lto optimizes at link time with gcc
    Given a configuration "lto" whose config block holds "use preset.cxx.lto"
    When the user runs "jolt build app@lto"
    Then every compile and the link get -flto=auto, the archive of "lib" is built with gcc-ar, and "app" runs

  @CXX-013-S02
  Scenario: An LTO library links into an executable without LTO
    Given the task "lib" sets cxx.lto = true and "app" doesn't
    When the user runs "jolt build app"
    Then the link of "app" gets -flto=auto and succeeds

  @CXX-013-S03
  Scenario: clang uses ThinLTO and lld
    Given the configuration "linux-amd64-clang" names the clang toolchain and applies preset.cxx.lto
    When the user runs "jolt build app@linux-amd64-clang"
    Then every compile gets -flto=thin, the archive of "lib" is built with llvm-ar, and the link gets -flto=thin -fuse-ld=lld

  @CXX-013-S04
  Scenario: preset.cxx.hardened hardens a Linux executable
    Given the task "app" applies preset.cxx.hardened and sets cxx.optimize = "speed"
    When the user runs "jolt build app"
    Then each compile of "app" gets -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3 -D_GLIBCXX_ASSERTIONS -fcf-protection=full -fPIE
    And the link gets -pie -Wl,-z,relro,-z,now, and the program "app" is position-independent with immediate binding

  @CXX-013-S05
  Scenario: Hardening without optimization leaves out _FORTIFY_SOURCE
    Given the task "app" sets cxx.hardening = true and cxx.optimize = "none"
    When the user runs "jolt build app"
    Then each compile of "app" gets -fstack-protector-strong and no _FORTIFY_SOURCE define

  @CXX-013-S06
  Scenario: Hardening with msvc
    Given the configuration "windows-amd64-msvc" names an msvc toolchain and applies preset.cxx.hardened
    When the user runs "jolt build app@windows-amd64-msvc"
    Then each compile gets /GS /guard:cf, and the link gets /guard:cf /DYNAMICBASE /HIGHENTROPYVA /CETCOMPAT

  @CXX-013-S07
  Scenario: Hardening a bare-metal program is an error
    Given the configuration "stm32" has os = "none", arch = "armv7em" and the gcc toolchain, and "fw" sets cxx.hardening = true
    When the user runs "jolt build fw@stm32"
    Then the build fails with an evaluation error naming "fw" and "stm32"

  @CXX-013-S08
  Scenario: preset.cxx.profiling keeps frame pointers and debug information
    Given a configuration "profiling" whose config block holds "use preset.cxx.profiling"
    When the user runs "jolt build app@profiling"
    Then every compile gets -g -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer

  @CXX-013-S09
  Scenario: Hardened and unhardened builds don't share objects
    Given "jolt build app" succeeded, and then the task "app" was changed to apply preset.cxx.hardened
    When the user runs "jolt build app"
    Then every compile and the link of "app" run again, and those of "lib" are found in the cache
