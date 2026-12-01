@GO-003
Feature: Fetch Go modules pinned by go.sum
  As a developer who builds Go programs
  I want the modules of go.mod fetched by Jolt and checked against go.sum
  So that Go builds never reach the network and see exactly the pinned modules

  Background:
    Given "svc/go.mod" requires "github.com/google/uuid v1.6.0" and "svc/go.sum" has its h1: hashes
    And "svc/jolt.build" has the task "svc", which uses rule.go.executable (GO-001)

  @GO-003-S01
  Scenario: The modules of go.mod are fetched and checked against go.sum
    When the user runs "jolt build svc"
    Then one go.modules job fetches github.com/google/uuid v1.6.0 from the module proxy
    And its zip and go.mod match the hashes in "svc/go.sum"
    And the go build job reads it with the network off

  @GO-003-S02
  Scenario: Modules are found in the cache while go.sum is unchanged
    Given "jolt build svc" succeeded
    When the user edits a .go file of "svc" and runs "jolt build svc"
    Then the go.modules job is found in the cache and nothing is fetched

  @GO-003-S03
  Scenario: A module that doesn't match go.sum fails the job
    Given the module proxy serves a zip for github.com/google/uuid v1.6.0 whose hash differs from go.sum
    When the user runs "jolt build svc"
    Then the go.modules job fails with an error naming the module, its version and both hashes

  @GO-003-S04
  Scenario: A module missing from go.sum is an error
    Given "svc/go.mod" also requires "golang.org/x/sync v0.10.0", which "svc/go.sum" doesn't list
    When the user runs "jolt build svc"
    Then the go.modules job fails with an error naming golang.org/x/sync v0.10.0 and "svc/go.sum"

  @GO-003-S05
  Scenario: A worker fetches from the client's GOPROXY
    Given the client runs with GOPROXY=https://goproxy.example and the worker with GOPROXY=https://other.example
    When the user runs "jolt build --remote svc"
    Then the go.modules job runs on the worker and fetches github.com/google/uuid v1.6.0 from "https://goproxy.example"
    And its fingerprint covers "https://goproxy.example"

  @GO-003-S06
  Scenario: The first https entry of a GOPROXY list is the proxy
    Given the client runs with GOPROXY=http://plain.example,https://goproxy.example|direct
    When the user runs "jolt build svc"
    Then the go.modules job fetches from "https://goproxy.example" only

  @GO-003-S07
  Scenario: A GOPROXY without an https entry is an error
    Given the client runs with GOPROXY=direct
    When the user runs "jolt build svc"
    Then the go.modules job fails without fetching anything, with an error naming GOPROXY and "direct"
