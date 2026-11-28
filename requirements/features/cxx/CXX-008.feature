@CXX-008
Feature: Run each googletest test case as its own job, from a job that lists them
  As a developer or CI pipeline with a large googletest program
  I want its test cases to run as separate jobs
  So that they run side by side and only a failed one runs again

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
  Scenario: A listing job creates one job per test case
    When the user runs "jolt build unittests:parallel=true"
    Then one googletest.list job runs the program of "lib.tests" with --gtest_list_tests
    And it creates the googletest.test jobs "Parser.Empty", "Parser.Nested" and "Lexer.Numbers", and none for "Lexer.DISABLED_Unicode"
    And each googletest.test job runs the program with --gtest_filter set to its test case
    And the build succeeds

  @CXX-008-S02
  Scenario: The merged report looks as it does for one job per program
    When the user runs "jolt build unittests:parallel=true"
    Then the report artifact of "unittests" holds only "lib.tests.xml"
    And "lib.tests.xml" holds the 3 test cases "Parser.Empty", "Parser.Nested" and "Lexer.Numbers"

  @CXX-008-S03
  Scenario: The filter selects which test cases get jobs
    When the user runs "jolt build unittests:parallel=true:filter='Parser*'"
    Then googletest.test jobs are created for "Parser.Empty" and "Parser.Nested" only

  @CXX-008-S04
  Scenario: A failed test case is named by its job
    Given "Parser.Nested" fails
    When the user runs "jolt build unittests:parallel=true"
    Then the googletest.test job "Parser.Nested" fails and its line is followed by the program's output
    And the build's error names "unittests", "lib.tests" and "Parser.Nested"
    And the report artifact isn't published

  @CXX-008-S05
  Scenario: Repeating the build runs only the test case that failed
    Given "jolt build unittests:parallel=true" failed only because "Parser.Nested" failed, after the other 2 test jobs succeeded
    When the user runs "jolt build unittests:parallel=true" again with the same program
    Then the googletest.list job and the test jobs "Parser.Empty" and "Lexer.Numbers" are found in the cache
    And only the googletest.test job "Parser.Nested" runs

  @CXX-008-S06
  Scenario: A filter that matches no test case creates no test job
    When the user runs "jolt build unittests:parallel=true:filter='Nothing*'"
    Then no googletest.test job is created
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
  Scenario: Test jobs run side by side
    Given the build may use 4 CPUs
    When the user runs "jolt build unittests:parallel=true"
    Then the googletest.test jobs of "Parser.Empty", "Parser.Nested" and "Lexer.Numbers" can be running at the same time
