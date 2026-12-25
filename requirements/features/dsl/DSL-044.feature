@DSL-044
Feature: Read the result of a check job while a task is evaluated
  As a recipe author whose project adapts to its platform
  I want to ask the toolchain a question in the recipe and decide from the answer
  So that sources, requires and defines follow the platform without a configure script, and each answer is cached

  Background:
    Given a workspace whose configuration "linux-amd64-gcc" has the toolchain gcc
    And "net/jolt.build" contains:
      """
      task net {
        use rule.cxx.library
        let epoll   = cc.has_header("sys/epoll.h")
        cxx.sources = ["net.c"] + (epoll ? ["epoll.c"] : ["poll.c"])
        cxx.defines = epoll ? ["HAVE_EPOLL=1"] : []
      }
      """
    And the toolchain's default include directories have "sys/epoll.h"

  @DSL-044-S01
  Scenario: A check's result decides which sources a task compiles
    Given no cache has the check
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the output has the line "succeeded net@linux-amd64-gcc cxx.check cc.has_header("sys/epoll.h") = true" with a duration
    And "epoll.c" is compiled with "-DHAVE_EPOLL=1"
    And "poll.c" is not compiled
    And the command exits with status 0

  @DSL-044-S02
  Scenario: A check found in the cache doesn't run
    Given the user has run "jolt build net@linux-amd64-gcc"
    And the user has run "jolt clean" with the shared cache keeping the check's artifact
    When the user runs "jolt build --evaluate net@linux-amd64-gcc"
    Then no cxx.check job runs
    And "epoll.c" is compiled

  @DSL-044-S03
  Scenario: The same check in two tasks is one job
    Given "io/jolt.build" defines a task "io" that also calls cc.has_header("sys/epoll.h")
    And no cache has the check
    When the user runs "jolt build net@linux-amd64-gcc io@linux-amd64-gcc"
    Then exactly one cxx.check job runs

  @DSL-044-S04
  Scenario: A source the compiler rejects is an answer, not a failure
    Given "net/jolt.build" calls cc.has_header("sys/kqueue.h") in place of cc.has_header("sys/epoll.h")
    And the toolchain's default include directories have no "sys/kqueue.h"
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the output has the line "succeeded net@linux-amd64-gcc cxx.check cc.has_header("sys/kqueue.h") = false" with a duration
    And "poll.c" is compiled
    And the command exits with status 0
    And the check job's log holds the source it compiled and the compiler's error

  @DSL-044-S05
  Scenario: A check that couldn't be performed fails the build and caches nothing
    Given the toolchain's compiler is killed by a signal when the check job runs it
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the build fails with an error naming "net@linux-amd64-gcc", the call cc.has_header("sys/epoll.h") and "net/jolt.build" line 3
    And no cache has an artifact for the check
    And the command exits with a non-zero status

  @DSL-044-S06
  Scenario: A check in jolt.workspace is an evaluation error
    Given a config block of "jolt.workspace" sets an attribute to cc.has_header("sys/epoll.h")
    When the user runs "jolt build net@linux-amd64-gcc"
    Then the build fails with an evaluation error naming cc.has_header and its location in "jolt.workspace"
    And the error says that a check needs the configuration of a task instance

  @DSL-044-S07
  Scenario: A kept evaluation is used while its checks' fingerprints are the same
    Given the user has run "jolt build net@linux-amd64-gcc"
    When the user runs "jolt build -vv net@linux-amd64-gcc"
    Then the output says that the kept evaluation of "net@linux-amd64-gcc" is used
    And no check is looked up

  @DSL-044-S08
  Scenario: A change to the toolchain evaluates the task again and asks again
    Given the user has run "jolt build net@linux-amd64-gcc"
    And "sys/epoll.h" is then removed from the toolchain's default include directories
    When the user runs "jolt build -vv net@linux-amd64-gcc"
    Then the output says that the kept evaluation of "net@linux-amd64-gcc" isn't used
    And one cxx.check job runs with the result false
    And "poll.c" is compiled

  @DSL-044-S09
  Scenario: jolt inspect shows the checks a task instance read
    When the user runs "jolt inspect net@linux-amd64-gcc"
    Then the output lists the check cc.has_header("sys/epoll.h") with the result true

  @DSL-044-S10
  Scenario: The language server runs a check in the background and then reports
    Given no cache has the check
    And "net/jolt.build" also sets cxx.std to "c++99", a value the param doesn't allow
    When an editor opens "net/jolt.build" with "jolt lsp"
    Then the server first publishes an information diagnostic at cc.has_header("sys/epoll.h") saying that the check is running
    And one cxx.check job runs on the machine and its artifact is in the local cache
    And the server then publishes the evaluation error of cxx.std, without the information diagnostic
