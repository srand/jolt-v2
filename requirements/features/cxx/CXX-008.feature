@CXX-008
Feature: Run each googletest test suite as its own job, from a job that lists them
  As a developer or CI pipeline with a large googletest program
  I want its test suites to run as separate jobs
  So that they run side by side and only the suite of a failed test runs again

  Background:
    Given the task "lib.tests" uses rule.cxx.executable and links googletest
    And its program has the tests "Parser.Empty", "Parser.Nested", "Lexer.Numbers" and "Lexer.DISABLED_Unicode"
    And "tests/jolt.build" contains:
      """
      task unittests {
        param filter: string = "*"
        param parallel: bool = false
        requires = [lib.tests]
        use rule.googletest.run {
          filter   = filter
          parallel = parallel
        }
      }
      """

  @CXX-008-S01
  Scenario: A listing job creates one job per test suite
    When the user runs "jolt build unittests:parallel=true"
    Then one googletest.list job runs the program of "lib.tests" with --gtest_list_tests
    And it creates the googletest.suite jobs "Parser" and "Lexer"
    And the "Parser" job runs the program with --gtest_filter=Parser.Empty:Parser.Nested
    And the "Lexer" job runs the program with --gtest_filter=Lexer.Numbers, without "Lexer.DISABLED_Unicode"
    And the build succeeds

  @CXX-008-S02
  Scenario: The merged report looks as it does for one job per program
    When the user runs "jolt build unittests:parallel=true"
    Then the report artifact of "unittests" holds only "lib.tests.xml"
    And "lib.tests.xml" holds the 3 test cases "Parser.Empty", "Parser.Nested" and "Lexer.Numbers"

  @CXX-008-S03
  Scenario: The filter selects which suites get jobs
    When the user runs "jolt build unittests:parallel=true,filter='Parser*'"
    Then only the googletest.suite job "Parser" is created, and it runs "Parser.Empty" and "Parser.Nested"

  @CXX-008-S04
  Scenario: A failed test case is named with its suite job
    Given "Parser.Nested" fails
    When the user runs "jolt build unittests:parallel=true"
    Then the googletest.suite job "Parser" fails and its line is followed by the program's output
    And the build's error names "unittests", "lib.tests", "Parser" and "Parser.Nested"
    And the report artifact isn't published

  @CXX-008-S05
  Scenario: Repeating the build runs only the suite of the test case that failed
    Given "jolt build unittests:parallel=true" failed only because "Parser.Nested" failed, after the suite job "Lexer" succeeded
    When the user runs "jolt build unittests:parallel=true" again with the same program
    Then the googletest.list job and the suite job "Lexer" are found in the cache
    And only the googletest.suite job "Parser" runs

  @CXX-008-S06
  Scenario: A filter that matches no test case creates no test job
    When the user runs "jolt build unittests:parallel=true,filter='Nothing*'"
    Then no googletest.suite job is created
    And "lib.tests.xml" holds no test case
    And the build succeeds

  @CXX-008-S07
  Scenario: Shuffling with parallel on is an evaluation error
    Given the use block of "unittests" also sets shuffle = true
    When the user runs "jolt build unittests:parallel=true"
    Then the build fails with an evaluation error naming googletest.shuffle, googletest.parallel and the location of the assignment

  @CXX-008-S08
  Scenario: A listing that fails is reported with the program's exit status
    Given the program of "lib.tests" exits with status 1 when run with --gtest_list_tests
    When the user runs "jolt build unittests:parallel=true"
    Then the googletest.list job fails with an error naming "lib.tests" and exit status 1

  @CXX-008-S09
  Scenario: Suite jobs run side by side
    Given the build may use 4 CPUs
    When the user runs "jolt build unittests:parallel=true"
    Then the googletest.suite jobs "Parser" and "Lexer" can be running at the same time

  @CXX-008-S10
  Scenario: A filter across suites runs only the matching cases of each suite
    When the user runs "jolt build \"unittests:parallel=true,filter='*.Empty:*.Numbers'\""
    Then the googletest.suite job "Parser" runs the program with --gtest_filter=Parser.Empty
    And the googletest.suite job "Lexer" runs the program with --gtest_filter=Lexer.Numbers
    And "lib.tests.xml" holds the 2 test cases "Parser.Empty" and "Lexer.Numbers"
