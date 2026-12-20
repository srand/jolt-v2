@GO-002
Feature: Run Go tests with rule.go.test and publish a JUnit report
  As a developer or CI pipeline
  I want Go packages tested by Jolt, one job per package
  So that a failed test is named and every run leaves a JUnit report

  Background:
    Given the module "svc" has the packages "example.com/svc/parse" and "example.com/svc/store", each with tests
    And "svc/jolt.build" contains:
      """
      task svc.test {
        param run: string = ""
        param parallel: bool = false
        use rule.go.test { run = run  parallel = parallel }
      }
      """

  @GO-002-S01
  Scenario: With parallel on, a listing job creates one test job per package
    When the user runs "jolt build svc.test:parallel=true"
    Then one go.list job lists the packages of "./..." and creates the go.test jobs "example.com/svc/parse" and "example.com/svc/store"
    And the report artifact of "svc.test" holds "svc.test.xml" with every test of both packages

  @GO-002-S02
  Scenario: A failed test fails the build and is named
    Given the test "TestEscape" of "example.com/svc/parse" fails
    When the user runs "jolt build svc.test:parallel=true"
    Then the go.test job "example.com/svc/parse" fails and its line is followed by go test's output
    And the build's error names "svc.test", "example.com/svc/parse" and "TestEscape"

  @GO-002-S03
  Scenario: A passing package is found in the cache
    Given "jolt build svc.test:parallel=true" succeeded
    When the user edits a file of "example.com/svc/store" only and runs "jolt build svc.test:parallel=true"
    Then the go.test job "example.com/svc/parse" is found in the cache and only "example.com/svc/store" runs

  @GO-002-S04
  Scenario: A param forwarded from the command line selects tests
    When the user runs "jolt build svc.test:run=TestEscape"
    Then each go.test job runs go test with -run TestEscape

  @GO-002-S05
  Scenario: A count other than 1 or a negative timeout is an evaluation error
    Given the use block of "svc.test" sets count = 0
    When the user runs "jolt build svc.test"
    Then the build fails with an evaluation error naming go.count, the value 0 and "at least 1"

  @GO-002-S06
  Scenario: Without parallel, one job tests every package
    When the user runs "jolt build svc.test"
    Then one go.test job runs go test for "./..." and no go.list job runs
    And "svc.test.xml" holds every test of "example.com/svc/parse" and "example.com/svc/store"

  @GO-002-S07
  Scenario: Without parallel, a file no package reads doesn't run the tests again
    Given "jolt build svc.test" succeeded
    When the user edits "svc/docs/notes.md", which no package of the module embeds or holds, and runs "jolt build svc.test"
    Then the go.test job is found in the cache and go test doesn't run

  @GO-002-S08
  Scenario: race turns on cgo for the tests
    Given the use block of "svc.test" sets race = true and leaves cgo false
    When the user runs "jolt build svc.test"
    Then go test runs with -race and CGO_ENABLED=1 with the configuration's C/C++ toolchain, and the build succeeds

  @GO-002-S09
  Scenario: vet = false runs the tests without go vet
    Given the use block of "svc.test" sets vet = false
    When the user runs "jolt build svc.test"
    Then go test runs with -vet=off, and a test file that go vet would reject still runs its tests
