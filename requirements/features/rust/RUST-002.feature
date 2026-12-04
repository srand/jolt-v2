@RUST-002
Feature: Run Rust tests with rule.rust.test and publish a JUnit report
  As a developer or CI pipeline
  I want Rust packages tested by Jolt, in one job or one job per package
  So that a failed test is named and every run leaves a JUnit report

  Background:
    Given the Cargo workspace "tool" has the packages "parse" and "store", each with tests
    And "tool/jolt.build" contains:
      """
      task tool.test {
        param filter: string = ""
        param parallel: bool = false
        use rule.rust.test { workspace = "tool"  filter = filter  parallel = parallel }
      }
      """

  @RUST-002-S01
  Scenario: Without parallel, one job tests the whole workspace
    When the user runs "jolt build tool.test"
    Then one rust.test job runs cargo test --workspace --offline --locked
    And the report artifact of "tool.test" holds "tool.test.xml" with every test of "parse" and "store"

  @RUST-002-S02
  Scenario: With parallel on, a listing job creates one test job per package
    When the user runs "jolt build tool.test:parallel=true"
    Then one rust.list job lists the workspace's packages and creates the rust.test jobs "parse" and "store"

  @RUST-002-S03
  Scenario: A failed test fails the build and is named
    Given the test "parse::tests::escape" fails
    When the user runs "jolt build tool.test:parallel=true"
    Then the rust.test job "parse" fails and its line is followed by cargo test's output
    And the build's error names "tool.test", "parse" and "parse::tests::escape"

  @RUST-002-S04
  Scenario: A passing package is found in the cache
    Given "jolt build tool.test:parallel=true" succeeded
    When the user edits a file of "store" only and runs "jolt build tool.test:parallel=true"
    Then the rust.test job "parse" is found in the cache and only "store" runs

  @RUST-002-S05
  Scenario: A filter forwarded from the command line selects tests
    When the user runs "jolt build tool.test:filter=escape"
    Then cargo test runs with escape as its test name filter

  @RUST-002-S06
  Scenario: Doc tests run with the rustdoc beside rustc, for the target
    Given the configuration names toolchain rust-musl : rust { target = "x86_64-unknown-linux-musl" }, and the first rustdoc on PATH isn't the one beside rustc and has no standard library for that target
    And "tool/parse/src/lib.rs" documents escape with an example, a doc test
    When the user runs "jolt build tool.test"
    Then cargo test runs the doc test with the rustdoc beside rustc, and it passes
