@ZIG-002
Feature: Run Zig tests with rule.zig.test and publish a JUnit report
  As a developer or CI pipeline
  I want the tests of my Zig sources run by Jolt
  So that a failed test is named and every run leaves a JUnit report

  Background:
    Given "rules/toolchains.rules" defines toolchain zig014 : zig { version = "0.14" } (DSL-023)
    And the configuration "linux-amd64" has os = "linux", arch = "amd64" and toolchain = ["gcc", "zig014"]
    And "parse/main.zig" holds the tests "parse empty input" and "parse number"
    And "parse/jolt.build" contains:
      """
      task parse.test {
        param filter: string = ""
        use rule.zig.test { filter = filter }
      }
      """

  @ZIG-002-S01
  Scenario: The tests run and their report is published
    When the user runs "jolt build parse.test@linux-amd64"
    Then one zig.test job runs zig test on "parse/main.zig"
    And the report artifact of "parse.test" holds "parse.test.xml" with the passed test cases "parse empty input" and "parse number"

  @ZIG-002-S02
  Scenario: A failed test fails the build and is named
    Given the test "parse number" fails with error.TestUnexpectedResult
    When the user runs "jolt build parse.test@linux-amd64"
    Then the zig.test job fails and the build's error names "parse.test" and "parse number"

  @ZIG-002-S03
  Scenario: A filter forwarded from the command line selects tests
    When the user runs "jolt build parse.test:filter='number'@linux-amd64"
    Then zig test runs with --test-filter number
    And the report holds the test case "parse number" only

  @ZIG-002-S04
  Scenario: A passing run is found in the cache
    Given "jolt build parse.test@linux-amd64" succeeded
    When the user runs "jolt build parse.test@linux-amd64" again
    Then the zig.test job is found in the cache and zig test doesn't run

  @ZIG-002-S05
  Scenario: Tests can't run for another platform than the execution platform
    Given the configuration "linux-arm64" has os = "linux", arch = "arm64", toolchain = ["zig014"] and exec { os = "linux"  arch = "amd64" }
    When the user runs "jolt build parse.test@linux-arm64"
    Then the build fails with an evaluation error naming "parse.test" and the configuration "linux-arm64", saying that Zig tests run only for the execution platform

  @ZIG-002-S06
  Scenario: A skipped test is reported as skipped
    Given the test "parse number" returns error.SkipZigTest
    When the user runs "jolt build parse.test@linux-amd64"
    Then the build succeeds and "parse.test.xml" reports "parse number" as skipped
