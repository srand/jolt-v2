@CMAKE-003
Feature: Run a CMake project's ctest tests with rule.cmake.test and publish a JUnit report
  As a recipe author or CI pipeline
  I want the tests a CMake project declares with add_test run against the build rule.cmake made
  So that each test is cached and distributed on its own, failed tests are named, and every run leaves a JUnit report

  Background:
    Given "calc/src" holds a CMake project that builds the library "libcalc.so" and the test programs "test_parse" and "test_eval", which link it
    And its CMakeLists.txt declares, after enable_testing(), the tests:
      """
      add_test(NAME parse_empty COMMAND test_parse empty)
      add_test(NAME parse_long  COMMAND test_parse long ${CMAKE_CURRENT_SOURCE_DIR}/data/long.txt)
      add_test(NAME eval_basic  COMMAND test_eval)
      set_tests_properties(parse_empty parse_long PROPERTIES LABELS "parse")
      set_tests_properties(eval_basic PROPERTIES LABELS "eval")
      """
    And "calc/jolt.build" contains:
      """
      task calc {
        param per_test: bool = true
        param labels: string = ""
        cmake.srcdir = "src"
        cmake.shared = true
        cmake.libs   = ["calc"]
        use rule.cmake
        use rule.cmake.test {
          test_per_test = per_test
          test_labels   = labels
        }
      }
      """
    And the configuration "linux-amd64-gcc" uses the gcc installed on the machine

  @CMAKE-003-S01
  Scenario: A listing job creates one job per test
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then one cmake.test_list job runs ctest --show-only=json-v1 and creates the cmake.test jobs "parse_empty", "parse_long" and "eval_basic"
    And the report artifact of "calc" holds "calc.xml" with the 3 test cases parse_empty, parse_long and eval_basic

  @CMAKE-003-S02
  Scenario: A test job stages the program and the shared library it links
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.test job "eval_basic" has among its inputs the outputs "test_eval" and "libcalc.so" of the imported jobs that link them
    And it has no output of the imported job that links "test_parse"

  @CMAKE-003-S03
  Scenario: A label filter selects tests
    When the user runs "jolt build calc:labels='parse'@linux-amd64-gcc"
    Then the cmake.test_list job runs ctest with -L parse and creates the cmake.test jobs "parse_empty" and "parse_long" only

  @CMAKE-003-S04
  Scenario: Without per-test jobs, one job runs ctest
    When the user runs "jolt build calc:per_test=false@linux-amd64-gcc"
    Then one cmake.test_all job runs ctest --output-junit with -j 4 and no cmake.test_list job runs
    And "calc.xml" holds the 3 test cases parse_empty, parse_long and eval_basic

  @CMAKE-003-S05
  Scenario: A failed test fails the build and is named, and the other tests still run
    Given eval_basic exits with status 1
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.test job "eval_basic" fails and the cmake.test jobs "parse_empty" and "parse_long" succeed
    And the build's error names "calc@linux-amd64-gcc" and "eval_basic"
    And the junit session artifact of "calc" holds "calc.xml" with eval_basic failed

  @CMAKE-003-S06
  Scenario: Repeating a failed build runs only the failed test again
    Given "jolt build calc@linux-amd64-gcc" failed because eval_basic failed
    When the user runs "jolt build calc@linux-amd64-gcc" again without changes
    Then the cmake.test jobs "parse_empty" and "parse_long" are found in the cache and only "eval_basic" runs

  @CMAKE-003-S07
  Scenario: Changing a test program's source reruns only the tests that run it
    Given the use block of rule.cmake.test sets test_data = ["src/data"]
    And "calc@linux-amd64-gcc" has been built
    And "calc/src/tests/test_eval.c" has been changed
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.test job "eval_basic" runs again
    And the cmake.test jobs "parse_empty" and "parse_long" are found in the cache

  @CMAKE-003-S08
  Scenario: WILL_FAIL inverts a test's result
    Given eval_basic has the property WILL_FAIL TRUE and exits with status 1
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.test job "eval_basic" succeeds and "calc.xml" holds eval_basic as passed

  @CMAKE-003-S09
  Scenario: TIMEOUT is the test job's time limit
    Given parse_long has the property TIMEOUT 2 and runs for 10 s
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.test job "parse_long" fails with the error "timed out after 2 s"

  @CMAKE-003-S10
  Scenario: A disabled test gets no job and is skipped in the report
    Given parse_long has the property DISABLED TRUE
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then there is no cmake.test job "parse_long"
    And "calc.xml" holds parse_long as a skipped test case

  @CMAKE-003-S11
  Scenario: WORKING_DIRECTORY and ENVIRONMENT reach the test
    Given parse_empty has the properties WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data" and ENVIRONMENT "CALC_MODE=strict"
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.test job "parse_empty" runs test_parse in the fixed path of "calc/src/data" with CALC_MODE=strict in its environment

  @CMAKE-003-S12
  Scenario: A test that reads a source file outside test_data fails with the sandbox's error
    Given the use block of rule.cmake.test sets test_data = ["src/tests"]
    And test_parse, when run with "empty", also opens "calc/src/README"
    When the user runs "jolt build --audit calc@linux-amd64-gcc"
    Then the cmake.test job "parse_empty" fails with the sandbox's error naming the fixed path of "calc/src/README"
    And the cmake.test job "parse_long" succeeds, reading "calc/src/data/long.txt", which its command names

  @CMAKE-003-S13
  Scenario: A fixture's setup test runs in the job of a test that requires it
    Given the test db_init has the property FIXTURES_SETUP "db" and eval_basic has FIXTURES_REQUIRED "db"
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.test job "eval_basic" runs db_init's command and then test_eval
    And the cmake.test job "db_init" runs db_init's command alone

  @CMAKE-003-S14
  Scenario: A test that runs a host program not granted fails its job
    Given the test lint_py has the command "python3 check.py", which ctest lists with the machine's "/usr/bin/python3"
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.test job "lint_py" fails without running, with an error naming "lint_py" and "/usr/bin/python3"
    And the cmake.test jobs of the other tests run

  @CMAKE-003-S15
  Scenario: rule.cmake.test needs rule.cmake's default mode
    Given "calc" sets cmake.opaque = true
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the build fails with an evaluation error naming "calc", rule.cmake.test and cmake.opaque, saying that rule.cmake.test needs cmake.opaque = false

  @CMAKE-003-S16
  Scenario: rule.cmake.test without rule.cmake is an evaluation error
    Given the task "calc" has no use rule.cmake line
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the build fails with an evaluation error naming "calc" and rule.cmake.test and the location of its use line
