@NODE-003
Feature: Run a package's tests with rule.npm.test and publish their JUnit report, with the reporter chosen in the recipe
  As a developer of a Node.js package
  I want its tests run as cached jobs with a JUnit report
  So that failures are named in the build and reach the report, whatever test framework the package uses

  Background:
    Given the configuration "linux-amd64" names the toolchain node
    And "web/package.json" has the script "test": "node --test", and tests "parse empty" and "parse nested"
    And "web/jolt.build" has:
      """
      task web.tests {
        use rule.npm.test {
          use preset.npm.node_test
        }
      }
      """

  @NODE-003-S01
  Scenario: The tests run and their report is published
    When the user runs "jolt build web.tests"
    Then an npm.test job runs npm run test -- --test-reporter=junit --test-reporter-destination=<the report path>
    And ".jolt/out/linux-amd64/web.tests/report/web.tests.xml" holds "parse empty" and "parse nested"

  @NODE-003-S02
  Scenario: A failed test is named and its report reaches the junit session artifact
    Given "parse nested" fails
    When the user runs "jolt build web.tests"
    Then the build fails with an error naming "web.tests" and "parse nested"
    And ".jolt/out/linux-amd64/web.tests/junit/web.tests.xml" names "parse nested" as failed

  @NODE-003-S03
  Scenario: A passing run is found in the cache
    Given "jolt build web.tests" succeeded
    When the user runs "jolt build web.tests" again
    Then the npm.test job is a cache hit

  @NODE-003-S04
  Scenario: A framework that writes no report is an error that says how to fix it
    Given the task uses rule.npm.test without a preset, test_args or test_env
    When the user runs "jolt build web.tests" and the tests pass
    Then the npm.test job fails naming the report path and saying the test framework must be told to write its JUnit report there

  @NODE-003-S05
  Scenario: The Vitest preset needs no change to the package
    Given "web" uses Vitest, its script "test" is "vitest run", and the task applies preset.npm.vitest
    When the user runs "jolt build web.tests"
    Then the report artifact holds Vitest's JUnit report, and "web/package.json" is unchanged

  @NODE-003-S06
  Scenario: Each workspace's tests run in a job of their own, and all run when one fails
    Given "web" has the npm workspaces "packages/ui" and "packages/api", the task sets npm.workspaces to both, and a test of "packages/ui" fails
    When the user runs "jolt build web.tests"
    Then two npm.test jobs run, the one of "packages/api" too, and the npm.report job merges both reports into the junit session artifact

  @NODE-003-S07
  Scenario: JOLT_JUNIT tells a custom script where to write
    Given the script "test" is "node scripts/run-tests.js", which writes its JUnit report to the path in JOLT_JUNIT
    When the user runs "jolt build web.tests" without a preset
    Then the report artifact holds that report
