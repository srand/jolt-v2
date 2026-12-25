@CXX-007
Feature: Run googletest programs with rule.googletest.run and publish their JUnit reports
  As a developer or CI pipeline
  I want to run googletest programs as a task, with googletest's options from the recipe or the command line
  So that a failed build names the failed tests and every run leaves a JUnit report

  Background:
    Given the task "lib.tests" uses rule.cxx.executable and links googletest
    And its program has the tests "Parser.Empty", "Parser.Nested" and "Lexer.Numbers"
    And "tests/jolt.build" contains:
      """
      task unittests {
        param filter: string = "*"
        requires = [lib, lib.tests]
        use rule.googletest.run { filter = filter }
      }
      """

  @CXX-007-S01
  Scenario: The task runs the programs it requires and publishes their reports
    When the user runs "jolt build unittests"
    Then one googletest.run job runs the program of "lib.tests", and none runs for "lib"
    And all 3 tests run
    And the report artifact of "unittests" holds "lib.tests.xml"
    And the build succeeds

  @CXX-007-S02
  Scenario: A param forwarded from the command line selects the tests
    When the user runs "jolt build unittests:filter='Parser*'"
    Then the program runs with --gtest_filter=Parser*
    And only "Parser.Empty" and "Parser.Nested" run

  @CXX-007-S03
  Scenario: A failed test fails the build and is named in the error
    Given "Parser.Nested" fails
    When the user runs "jolt build unittests"
    Then the googletest.run job fails and its line is followed by the program's output
    And the build's error names "unittests", "lib.tests" and "Parser.Nested"

  @CXX-007-S04
  Scenario: A program that crashes without a report is reported with its signal
    Given the program of "lib.tests" is killed by SIGSEGV before it writes its report
    When the user runs "jolt build unittests"
    Then the build fails with an error naming "lib.tests", saying it wrote no report and was killed by SIGSEGV

  @CXX-007-S05
  Scenario: A passing run with the same program and options is found in the cache
    Given "jolt build unittests" succeeded
    When the user runs "jolt build unittests" again
    Then the googletest.run job is found in the cache and the program doesn't run

  @CXX-007-S06
  Scenario: Changing an option runs the program again
    Given "jolt build unittests" succeeded
    When the user runs "jolt build unittests:filter='Lexer*'"
    Then the googletest.run job runs, and only "Lexer.Numbers" runs

  @CXX-007-S07
  Scenario: The recipe sets googletest's options
    Given the use block of "unittests" also sets shuffle = true, seed = 42 and repeat = 3
    When the user runs "jolt build unittests"
    Then the program runs with --gtest_shuffle, --gtest_random_seed=42 and --gtest_repeat=3

  @CXX-007-S08
  Scenario: An option outside googletest's range is an evaluation error
    Given the use block of "unittests" sets repeat = 0
    When the user runs "jolt build unittests"
    Then the build fails with an evaluation error naming googletest.repeat, the value 0 and the range "at least 1"

  @CXX-007-S09
  Scenario: A runner that requires no program is an evaluation error
    Given "unittests" requires only "lib"
    When the user runs "jolt build unittests"
    Then the build fails with an evaluation error naming "unittests" and saying it requires no task with a program to run

  @CXX-007-S10
  Scenario: A program runs a host program the task grants in its use block
    Given the test "Shell.Runs" of the program of "lib.tests" runs /bin/sh through the host program "sh", which the workspace defines
    And the use block of "unittests" also has use host.sh
    When the user runs "jolt build unittests"
    Then "Shell.Runs" passes
    And without use host.sh the googletest.run job of "jolt build --audit unittests" fails with the sandbox's error naming the path of sh

  @CXX-007-S11
  Scenario: A task runs a googletest program it builds itself
    Given "tests/jolt.build" contains:
      """
      task selftest {
        exe = use rule.cxx.executable { sources = ["test.cpp"] }
        use rule.googletest.run { program = [exe.program] }
        requires = [syslib.googletest]
      }
      """
    When the user runs "jolt build selftest"
    Then one googletest.run job runs the program that the link job of "selftest" produces, after that job
    And the report artifact of "selftest" holds "selftest.xml"
