@ENGINE-019
Feature: Let tasks require each other when their jobs and artifacts form no cycle
  As a developer whose components use each other
  I want to list each in the other's requires
  So that their jobs read each other's artifacts, and only a cycle of jobs and artifacts is an error

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And "ws/a/jolt.build" contains:
      """
      task a {
        requires    = [b]
        cxx.sources = ["a.cpp"]
        cxx.headers = ["include/a.h"]
        export headers { incpaths = ["include"] }
        use rule.cxx.library
      }
      """
    And "ws/b/jolt.build" contains:
      """
      task b {
        requires    = [a]
        cxx.sources = ["b.cpp"]
        cxx.headers = ["include/b.h"]
        export headers { incpaths = ["include"] }
        use rule.cxx.library
      }
      """
    And "ws/a/a.cpp" includes "a.h" and "b.h", defines a_name() returning "a" and a_greeting() returning a_name() and b_name() joined by a space
    And "ws/b/b.cpp" includes "a.h" and "b.h", defines b_name() returning "b" and b_greeting() returning b_name() and a_name() joined by a space
    And "ws/app/jolt.build" contains:
      """
      task app {
        requires    = [a]
        cxx.sources = ["main.cpp"]
        use rule.cxx.executable
      }
      """
    And "ws/app/main.cpp" prints a_greeting() and b_greeting(), one per line

  @ENGINE-019-S01
  Scenario: Two libraries that require each other build and link
    When the user runs "jolt build app" in "ws"
    Then the build succeeds
    And running ".jolt/out/linux-amd64-gcc/app/bin/app" prints "a b" and "b a"

  @ENGINE-019-S02
  Scenario: Each task instance of a cycle is instantiated once
    When the user runs "jolt build app b" in "ws"
    Then the build has exactly these task instances:
      | task instance       |
      | app@linux-amd64-gcc |
      | a@linux-amd64-gcc   |
      | b@linux-amd64-gcc   |

  @ENGINE-019-S03
  Scenario: A compile waits for the other library's headers only
    Given the cache is empty
    When the user runs "jolt build a" in "ws"
    Then the build succeeds
    And the build ran the cxx.compile job of "a.cpp" and the cxx.archive job of "a@linux-amd64-gcc"
    And the build ran no cxx.compile and no cxx.archive job of "b@linux-amd64-gcc"

  @ENGINE-019-S04
  Scenario: A task sees each task of a cycle once, and never itself
    When the user runs "jolt inspect -v app a" in "ws"
    Then the cxx.link job of "app@linux-amd64-gcc" has the archives "liba.a" and "libb.a", in that order, each once
    And the cxx.compile job of "a.cpp" has the include paths "a/include" and "b/include", in that order, each once

  @ENGINE-019-S05
  Scenario: Tasks without rules that require each other build
    Given "ws/x/jolt.build" contains:
      """
      task x { requires = [y] }
      task y { requires = [x] }
      """
    When the user runs "jolt build x" in "ws"
    Then the build succeeds
    And the build ran no command

  @ENGINE-019-S06
  Scenario: Two shared libraries that require each other are a cycle of jobs
    Given the tasks "a" and "b" also have cxx.shared = true
    When the user runs "jolt build a" in "ws"
    Then the build fails
    And the error says that it is a dependency cycle
    And the error names, in order, the cxx.link job of "a@linux-amd64-gcc", the artifact "shared" of "b@linux-amd64-gcc", the cxx.link job of "b@linux-amd64-gcc", the artifact "shared" of "a@linux-amd64-gcc" and the cxx.link job of "a@linux-amd64-gcc"
    And the build ran no cxx.link job

  @ENGINE-019-S07
  Scenario: Artifacts whose fields read each other are an evaluation error
    Given the export headers block of "a" also has defines += b.headers.defines
    And the export headers block of "b" also has defines += a.headers.defines
    When the user runs "jolt build a" in "ws"
    Then the build fails
    And the error names the artifact "headers" of "a@linux-amd64-gcc" and the artifact "headers" of "b@linux-amd64-gcc"
    And the error names the location of an export block that reads the other one's defines

  @ENGINE-019-S08
  Scenario: A cycle doesn't count toward the limit on a chain of dependencies
    Given "ws/app/jolt.build" also has requires = [b]
    When the user runs "jolt build app" in "ws"
    Then the build succeeds

  @ENGINE-019-S09
  Scenario: A task instance that requires itself is an error
    Given "ws/a/jolt.build" has requires = [b, a]
    When the user runs "jolt build a" in "ws"
    Then the build fails
    And the error names the task instance "a@linux-amd64-gcc" and the location of the requires entry "a" in "ws/a/jolt.build"
