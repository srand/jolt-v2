@MESON-003
Feature: Run a Meson project's tests with rule.meson.test and publish a JUnit report
  As a recipe author or CI pipeline
  I want the tests a Meson project declares with test() run against the build rule.meson made
  So that each test is cached and distributed on its own, failed tests are named, and every run leaves a JUnit report

  Background:
    Given "calc/src" holds a Meson project that builds the library "libcalc.so" and the test programs "test_parse" and "test_eval", which link it
    And its meson.build declares the tests and the benchmark:
      """
      test('parse_empty', test_parse, args : ['empty'], suite : 'parse')
      test('parse_long', test_parse, args : ['long', files('data/long.txt')], suite : 'parse')
      test('eval_basic', test_eval, suite : 'eval')
      benchmark('eval_speed', test_eval, args : ['--bench'])
      """
    And "calc/jolt.build" contains:
      """
      task calc {
        param per_test: bool = true
        meson.srcdir = "src"
        meson.shared = true
        meson.libs   = ["calc"]
        use rule.meson
        use rule.meson.test {
          test_per_test = per_test
        }
      }
      """
    And the configuration "linux-amd64-gcc" uses the gcc installed on the machine

  @MESON-003-S01
  Scenario: A listing job creates one job per test and none for benchmarks
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then one meson.test_list job runs meson introspect --tests and creates the meson.test jobs "parse_empty", "parse_long" and "eval_basic"
    And there is no job for "eval_speed"
    And the report artifact of "calc" holds "calc.xml" with the 3 test cases parse_empty, parse_long and eval_basic

  @MESON-003-S02
  Scenario: A suite filter selects tests
    Given "calc" sets meson.test_suites = ["eval"]
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the meson.test_list job creates the meson.test job "eval_basic" only

  @MESON-003-S03
  Scenario: Without per-test jobs, one job runs meson test
    When the user runs "jolt build calc:per_test=false@linux-amd64-gcc"
    Then one meson.test_all job runs meson test --no-rebuild --num-processes 4 and no meson.test_list job runs
    And "calc.xml" holds the test cases of meson-logs/testlog.junit.xml: parse_empty, parse_long and eval_basic

  @MESON-003-S04
  Scenario: A failed test fails the build and is named, and the other tests still run
    Given eval_basic exits with status 1
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the meson.test job "eval_basic" fails and the meson.test jobs "parse_empty" and "parse_long" succeed
    And the build's error names "calc@linux-amd64-gcc" and "eval_basic"
    And the junit session artifact of "calc" holds "calc.xml" with eval_basic failed

  @MESON-003-S05
  Scenario: Repeating a failed build runs only the failed test again
    Given "jolt build calc@linux-amd64-gcc" failed because eval_basic failed
    When the user runs "jolt build calc@linux-amd64-gcc" again without changes
    Then the meson.test jobs "parse_empty" and "parse_long" are found in the cache and only "eval_basic" runs

  @MESON-003-S06
  Scenario: should_fail inverts a test's result
    Given eval_basic is declared with should_fail : true and exits with status 1
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the meson.test job "eval_basic" succeeds and "calc.xml" holds eval_basic as passed

  @MESON-003-S07
  Scenario: Exit status 77 skips a test
    Given parse_long exits with status 77
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the meson.test job "parse_long" succeeds and "calc.xml" holds parse_long as a skipped test case

  @MESON-003-S08
  Scenario: A test's timeout, multiplied, is its job's time limit
    Given parse_long is declared with timeout : 2, "calc" sets meson.test_timeout_multiplier = 3, and parse_long runs for 10 s
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the meson.test job "parse_long" fails with the error "timed out after 6 s"

  @MESON-003-S09
  Scenario: env and workdir reach the test
    Given parse_empty is declared with env : {'CALC_MODE' : 'strict'} and workdir : meson.current_source_dir() / 'data'
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the meson.test job "parse_empty" runs test_parse in the fixed path of "calc/src/data" with CALC_MODE=strict in its environment

  @MESON-003-S10
  Scenario: A test that isn't parallel runs alone among the task's test jobs
    Given eval_basic is declared with is_parallel : false
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the meson.test job "eval_basic" doesn't run at the same time as "parse_empty" or "parse_long"

  @MESON-003-S11
  Scenario: A TAP test with a not ok line fails
    Given parse_long is declared with protocol : 'tap' and prints "1..2", "ok 1" and "not ok 2" and exits with status 0
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the meson.test job "parse_long" fails and the build's error names "parse_long"

  @MESON-003-S12
  Scenario: rule.meson.test needs rule.meson's default mode
    Given "calc" sets meson.opaque = true
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the build fails with an evaluation error naming "calc", rule.meson.test and meson.opaque, saying that rule.meson.test needs meson.opaque = false

  @MESON-003-S13
  Scenario: rule.meson.test without rule.meson is an evaluation error
    Given the task "calc" has no use rule.meson line
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the build fails with an evaluation error naming "calc" and rule.meson.test and the location of its use line
