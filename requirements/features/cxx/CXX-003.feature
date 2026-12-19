@CXX-003
Feature: Build a runnable C/C++ executable with rule.cxx.executable
  As a recipe author
  I want an executable that runs straight from .jolt/out
  So that I can run and test it without setting library paths

  Background:
    Given a static library task "base" and a static library task "util" that requires "base"
    And "util" has cxx.libs = ["pthread"]
    And "app/jolt.build" contains:
      """
      task app {
        use rule.cxx.executable
        requires    = [util]
        cxx.sources = ["main.cpp"]
      }
      """

  @CXX-003-S01
  Scenario: Static libraries are linked in dependency order
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the link of "app" uses "main.o", then "libutil.a", then "libbase.a", then "-lpthread"
    And the bin artifact of "app" holds the executable "app"
    And the program of the bin artifact of "app" is "app"

  @CXX-003-S02
  Scenario: Shared libraries are placed in the lib artifact
    Given "util" sets cxx.shared = true and requires a shared library "net"
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the bin artifact of "app" holds "app"
    And the lib artifact of "app" holds "libutil.so" and "libnet.so"
    And "app" has the rpath "$ORIGIN/../lib"

  @CXX-003-S03
  Scenario: The executable runs from .jolt/out without settings
    Given "util" sets cxx.shared = true and cxx.name = "utility"
    When the user runs "jolt build app@linux-amd64-gcc"
    And runs ".jolt/out/linux-amd64-gcc/app/bin/app" with no LD_LIBRARY_PATH set
    Then it starts and finds "libutility.so"

  @CXX-003-S04
  Scenario: On Windows the DLLs are placed beside the .exe
    Given "util" sets cxx.shared = true
    When the user runs "jolt build app@windows-amd64-msvc"
    Then the bin artifact of "app" holds "app.exe" and "util.dll"
    And "app.exe" runs from that directory

  @CXX-003-S05
  Scenario: The link waits for archives, the compile only for headers
    Given no artifact is cached and each compile of "util" takes 10 seconds
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the compile of "main.cpp" starts before any compile of "util" finishes
    And the link of "app" starts only after the archive of "util" is available

  @CXX-003-S06
  Scenario: An executable can be named apart from its task
    Given the task "jolt.cli" uses rule.cxx.executable and sets name = "jolt"
    When the user runs "jolt build jolt.cli@linux-amd64-gcc"
    Then the bin artifact of "jolt.cli" holds the executable "jolt", which is its program

  @CXX-003-S07
  Scenario: On Linux the dependencies' archives and libs are linked in a link group
    Given the task "app" sets cxx.ldflags = ["-Wl,--gc-sections"]
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the link of "app" uses "main.cpp.o", then "-Wl,--start-group", "libutil.a", "libbase.a", "-lpthread" and "-Wl,--end-group", then "-Wl,--gc-sections", in that order

  @CXX-003-S08
  Scenario: Archives that need each other link on Linux
    Given "util" has the sources "init.cpp", which defines util_init(), and "use.cpp", which calls base_init()
    And "base" has the source "base.cpp", which defines base_init() and calls util_init()
    And "main.cpp" of "app" calls a function of "use.cpp" and nothing else of "util" or "base"
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the link of "app" succeeds
    And ".jolt/out/linux-amd64-gcc/app/bin/app" runs
