@DSL-034
Feature: Run a program built with a toolchain from a task with that toolchain's shared libraries
  As a team that builds with an SDK
  I want the programs built with the SDK to find its shared libraries when a job runs them
  So that unit tests and tools run without LD_LIBRARY_PATH in the recipes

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
    And "tree/sysroot/usr/lib/libgreet.so" is a shared library of the SDK that no directory of the machine holds
    And "greet.tests" is a googletest program with cxx.libs = ["greet"]
    And the task "unittests" requires "greet.tests" and uses rule.googletest.run

  @DSL-034-S01
  Scenario: A unit test finds a shared library in the toolchain's sysroot
    When the user runs "jolt build unittests@linux-amd64-sdk"
    Then the googletest.run job runs "greet.tests", which loads "libgreet.so" from the toolchain artifact of "gcc_sdk"
    And the build succeeds, with the report "greet.tests.xml" naming the passed tests

  @DSL-034-S02
  Scenario: A unit test finds a shared library in a directory that runtime_libpaths names
    Given "tree/opt/hello/lib/libhello.so" is a shared library of the SDK in a directory that its link searches and its driver doesn't report
    And the export toolchain of "gcc_sdk" also has runtime_libpaths = ["tree/opt/hello/lib"]
    And "hello.tests" is a googletest program with cxx.libs = ["hello"], which "unittests" requires instead
    When the user runs "jolt build unittests@linux-amd64-sdk"
    Then the googletest.run job runs "hello.tests", which loads "libhello.so" from "tree/opt/hello/lib" of the toolchain artifact
    And the build succeeds

  @DSL-034-S03
  Scenario: A tool built with the toolchain finds the toolchain's shared library
    Given "greet.gen" is an executable with cxx.libs = ["greet"] that writes the greeting to the file it is given
    And a rule "greeting" with "tool gen = task greet.gen" whose job runs "${gen}" with "${out}/greeting.txt"
    And the task "greeting" uses rule.greeting
    When the user runs "jolt build greeting@linux-amd64-sdk"
    Then the job of "greeting" runs "greet.gen", which loads "libgreet.so" from the toolchain artifact of "gcc_sdk"
    And ".jolt/out/linux-amd64-sdk/greeting/" holds "greeting.txt" with the greeting

  @DSL-034-S04
  Scenario: The bin artifact holds no copy of the toolchain's libraries
    When the user runs "jolt build greet.tests@linux-amd64-sdk"
    Then ".jolt/out/linux-amd64-sdk/greet.tests/bin/" holds "greet.tests" and no "libgreet.so"

  @DSL-034-S05
  Scenario: The program starts with the toolchain's own loader
    Given the SDK links executables with the loader path "/lib/ld-sdk.so.1", which no machine has, and "tree/sysroot/lib/ld-sdk.so.1" is the SDK's loader
    When the user runs "jolt build unittests@linux-amd64-sdk"
    Then the googletest.run job starts "greet.tests" with "tree/sysroot/lib/ld-sdk.so.1" of the toolchain artifact
    And "greet.tests" sees its own path as argv[0]
    And the build succeeds

  @DSL-034-S06
  Scenario: Another program of the job doesn't get the toolchain's libraries
    Given "greet.tests" starts the host program "sh", which the task "unittests" grants with use host.sh, and prints LD_LIBRARY_PATH from it
    When the user runs "jolt build unittests@linux-amd64-sdk"
    Then "sh" runs with the machine's loader and libraries, and LD_LIBRARY_PATH is unset
    And the build succeeds

  @DSL-034-S07
  Scenario: A runtime_libpaths entry that isn't a directory of the toolchain artifact fails the job
    Given the export toolchain of "gcc_sdk" has runtime_libpaths = ["tree/no/such/lib"]
    When the user runs "jolt build unittests@linux-amd64-sdk"
    Then the googletest.run job fails before it runs "greet.tests"
    And the error names runtime_libpaths, "tree/no/such/lib" and the task "gcc_sdk"
