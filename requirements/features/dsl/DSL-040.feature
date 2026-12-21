@DSL-040
Feature: Resolve system libraries in the toolchain artifact of a toolchain from a task
  As a team that cross-compiles with an SDK that a task unpacks
  I want the system libraries my tasks require to be found in the SDK's sysroot
  So that the machines that build needn't have them, and never give theirs to the SDK's target

  Background:
    Given the task "gcc_sdk" lays out an SDK for linux/amd64 in its output as "tree/" and exports:
      """
      export toolchain {
        kind    = "gcc"
        cc      = "tree/bin/gcc"
        cxx     = "tree/bin/g++"
        ar      = "tree/bin/ar"
        sysroot = "tree/sysroot"
      }
      """
    And the configuration "linux-amd64-sdk" uses the toolchain from "gcc_sdk"
    And "tree/sysroot/usr/lib/libgreet.so" is a shared library of the SDK, with its header "tree/sysroot/usr/include/greet/greet.h", that no directory of the machine holds
    And "tree/sysroot/usr/lib/pkgconfig/greet.pc" has prefix=/usr, Cflags: -I${includedir}/greet and Libs: -L${libdir} -lgreet

  @DSL-040-S01
  Scenario: A program links a system library of the toolchain's sysroot
    Given the rules define syslib greet { libs = ["greet"] }
    And the task "app" uses rule.cxx.executable, requires syslib.greet, and its "main.cpp" includes "greet/greet.h" and calls greet()
    When the user runs "jolt build app@linux-amd64-sdk"
    Then the build succeeds
    And ".jolt/out/linux-amd64-sdk/app/bin/app" needs "libgreet.so" (DT_NEEDED)

  @DSL-040-S02
  Scenario: A program compiles and links with a pkg-config module of the toolchain's sysroot
    Given the rules define syslib greet { pkgconfig = "greet" }
    And the task "app" uses rule.cxx.executable, requires syslib.greet, and its "main.cpp" includes "greet.h" and calls greet()
    When the user runs "jolt build app@linux-amd64-sdk"
    Then the build succeeds
    And the compile of "main.cpp" has -I of "tree/sysroot/usr/include/greet" in the staged toolchain artifact, and no -I/usr/include/greet

  @DSL-040-S03
  Scenario: A Meson project finds a pkg-config module of the toolchain's sysroot
    Given the rules define syslib greet { pkgconfig = "greet" }
    And the task "pix" uses rule.meson, requires syslib.greet, and its meson.build has dependency('greet') and an executable that calls greet()
    When the user runs "jolt build pix@linux-amd64-sdk"
    Then the build succeeds, and Meson's configure log shows the dependency greet found

  @DSL-040-S04
  Scenario: A library that only the machine has isn't found
    Given the rules define syslib z { libs = ["z"] }
    And the machine's toolchain finds "libz.so" in its default library directories, and the SDK's sysroot has no libz
    And the task "app" uses rule.cxx.executable and requires syslib.z
    When the user runs "jolt build app@linux-amd64-sdk"
    Then the link job of "app" fails before it runs, with an error naming the system library "z", "libz" and the toolchain task "gcc_sdk"

  @DSL-040-S05
  Scenario: A pkg-config module that only the machine has isn't found
    Given the rules define syslib zlib { pkgconfig = "zlib" }
    And the PKG_CONFIG_PATH of the client holds "zlib.pc", and the SDK's sysroot has no zlib.pc
    And the task "app" uses rule.cxx.executable and requires syslib.zlib
    When the user runs "jolt build app@linux-amd64-sdk"
    Then the compile jobs of "app" fail before they run, with an error naming the system library "zlib", the module "zlib" and the toolchain task "gcc_sdk"

  @DSL-040-S06
  Scenario: A module whose directories lie outside the toolchain artifact fails the job
    Given the export toolchain of "gcc_sdk" names no sysroot
    And "opt.pc", with Cflags: -I/opt/greet/include, is in the pkgconfig/ subdirectory of a library directory that its driver reports inside the toolchain artifact
    And the rules define syslib opt { pkgconfig = "opt" }
    And the task "app" uses rule.cxx.executable and requires syslib.opt
    When the user runs "jolt build app@linux-amd64-sdk"
    Then the compile jobs of "app" fail before they run, with an error naming the system library "opt", the module "opt" and the directory "/opt/greet/include"

  @DSL-040-S07
  Scenario: A change to the toolchain's sysroot links the program again
    Given the rules define syslib greet { libs = ["greet"] }
    And the task "app" uses rule.cxx.executable and requires syslib.greet
    And "jolt build app@linux-amd64-sdk" succeeded
    When the SDK that "gcc_sdk" unpacks changes only "tree/sysroot/usr/lib/libgreet.so", and the user runs "jolt build app@linux-amd64-sdk" again
    Then the link job of "app" runs again
    And a second run with no change runs no job of "app"

  @DSL-040-S08
  Scenario: A worker that doesn't have the library links it from the toolchain artifact
    Given the rules define syslib greet { pkgconfig = "greet" }
    And the task "app" uses rule.cxx.executable and requires syslib.greet
    And a worker for linux/amd64 has no greet.pc and no libgreet on its machine
    When the user runs "jolt build --remote app@linux-amd64-sdk"
    Then the compile and link jobs of "app" run on the worker and succeed
