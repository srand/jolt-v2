@GO-001
Feature: Build a Go program with rule.go.executable
  As a developer who writes Go
  I want Jolt to build my Go programs with the configuration's Go toolchain
  So that they are cached and built on workers like C/C++ programs

  Background:
    Given "rules/toolchains.rules" defines toolchain go123 : go { version = "1.23" } (DSL-023)
    And the configuration "linux-amd64" has toolchain = ["gcc", "go123"]
    And "svc/go.mod" declares module example.com/svc and "svc/main.go" is package main
    And "svc/jolt.build" contains:
      """
      task svc {
        use rule.go.executable
      }
      """

  @GO-001-S01
  Scenario: A Go program is built and published as the task's program
    When the user runs "jolt build svc"
    Then one go.build job runs go build with GOOS=linux, GOARCH=amd64, -trimpath and CGO_ENABLED=0
    And the bin artifact of "svc" holds the program "svc" as its program (DSL-008)

  @GO-001-S02
  Scenario: Editing a Go source builds the program again
    Given "jolt build svc" succeeded
    When the user edits "svc/main.go" and runs "jolt build svc"
    Then the go.build job runs again, and the go.modules job is found in the cache

  @GO-001-S03
  Scenario: A configuration without a Go toolchain can't build Go
    Given the configuration "linux-amd64" has toolchain = "gcc"
    When the user runs "jolt build svc"
    Then the build fails with an evaluation error naming "svc", rule.go.executable and the configuration "linux-amd64", saying it names no go toolchain

  @GO-001-S04
  Scenario: A Go toolchain of another version is not used
    Given the only go on PATH is go1.22.5
    When the user runs "jolt build svc"
    Then the build fails with an error naming the toolchain "go123", the version "1.23" and the version found, 1.22.5

  @GO-001-S05
  Scenario: cgo links a C library of a dependency
    Given the task "crc" builds a static C library with rule.cxx.library and exports its headers
    And "svc" requires "crc", sets go.cgo = true, and "svc/crc.go" includes "crc.h" through cgo
    When the user runs "jolt build svc"
    Then the go.build job runs with CGO_ENABLED=1, CC from the gcc toolchain, -I the headers of "crc" and the archive of "crc"
    And the program runs and calls the C function

  @GO-001-S06
  Scenario: Build tags and ldflags reach go build
    Given the use block of "svc" sets tags = ["netgo"] and ldflags = ["-X", "main.version=1.0"]
    When the user runs "jolt build svc"
    Then go build runs with -tags netgo and -ldflags "-X main.version=1.0"

  @GO-001-S07
  Scenario: The program is named after the package's directory
    Given "svc/cmd/server/main.go" is package main and the use block of "svc" sets package = "./cmd/server"
    When the user runs "jolt build svc"
    Then the bin artifact of "svc" holds the program "server" as its program

  @GO-001-S08
  Scenario: Editing a file that no package reads doesn't build the program again
    Given "jolt build svc" succeeded
    When the user edits "svc/README.md" and runs "jolt build svc"
    Then the go.build job is found in the cache and go build doesn't run

  @GO-001-S09
  Scenario: An embedded file counts by its content
    Given "svc/main.go" embeds "svc/static/index.html" with //go:embed and "jolt build svc" succeeded
    When the user edits "svc/static/index.html" and runs "jolt build svc"
    Then the go.build job runs again, since its depfile names "svc/static/index.html"

  @GO-001-S10
  Scenario: preset.go.race builds the program with the race detector and cgo
    Given a configuration "race" like "linux-amd64" whose config block holds "use preset.go.race", and "svc" leaves go.cgo false
    When the user runs "jolt build svc@race"
    Then go build runs with -race, CGO_ENABLED=1 and CC from the gcc toolchain, and the program runs

  @GO-001-S11
  Scenario: The race detector needs a C/C++ toolchain
    Given the configuration "linux-amd64-go" has toolchain = ["go123"] only, and "svc" sets go.race = true
    When the user runs "jolt build svc@linux-amd64-go"
    Then the build fails with an evaluation error naming "svc", "race" and "linux-amd64-go"

  @GO-001-S12
  Scenario: The race detector on an unsupported platform is an error
    Given the configuration "windows-arm64" has os = "windows", arch = "arm64" and toolchain = ["clang", "go123"], and "svc" sets go.race = true
    When the user runs "jolt build svc@windows-arm64"
    Then the build fails with an evaluation error naming "svc", "race" and "windows-arm64"

  @GO-001-S13
  Scenario: The standard library and the modules are compiled once, not by every build
    Given "jolt build greeter" succeeded, and a line of "greeter/cmd/greeter/main.go" was changed
    When the user runs "jolt build greeter"
    Then the go.stdcache and go.depcache jobs are cache hits, the go.build job runs, and it compiles only the module's own packages

  @GO-001-S14
  Scenario: Two Go tasks with the same toolchain share the standard library's cache
    Given two tasks "a" and "b" that use rule.go.executable with different modules and the same configuration
    When the user runs "jolt build a b"
    Then one go.stdcache job runs, and the go.build jobs of "a" and "b" both start from its cache
