@RUST-003
Feature: Fetch the crates of Cargo.lock pinned by their checksums
  As a developer who builds Rust programs
  I want the crates of Cargo.lock fetched by Jolt and checked against their checksums
  So that cargo builds never reach the network and see exactly the locked crates

  Background:
    Given "tool/Cargo.lock" locks "serde 1.0.210" from crates.io with its checksum
    And the task "tool" uses rule.rust.executable with workspace = "tool" (RUST-001)

  @RUST-003-S01
  Scenario: The crates of Cargo.lock are fetched and checked
    When the user runs "jolt build tool"
    Then one rust.crates job fetches serde 1.0.210 from crates.io and checks it against its checksum in "tool/Cargo.lock"
    And the cargo build job reads it as a vendored source with the network off

  @RUST-003-S02
  Scenario: Crates are found in the cache while Cargo.lock is unchanged
    Given "jolt build tool" succeeded
    When the user edits a .rs file of "tool" and runs "jolt build tool"
    Then the rust.crates job is found in the cache and nothing is fetched

  @RUST-003-S03
  Scenario: A crate that doesn't match its checksum fails the job
    Given the registry serves a serde-1.0.210.crate whose sha256 differs from "tool/Cargo.lock"
    When the user runs "jolt build tool"
    Then the rust.crates job fails with an error naming serde 1.0.210 and both checksums

  @RUST-003-S04
  Scenario: A git dependency is an error
    Given "tool/Cargo.lock" has a package with a git source
    When the user runs "jolt build tool"
    Then the build fails with an error naming the package, "tool/Cargo.lock" and saying git dependencies aren't supported
