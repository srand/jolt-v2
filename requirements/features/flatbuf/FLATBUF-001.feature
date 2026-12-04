@FLATBUF-001
Feature: Generate code from FlatBuffers schemas with rule.flatbuffers.cxx, go and rust
  As a developer whose code uses FlatBuffers
  I want flatc run by a builtin rule and its output passed to my build
  So that I don't write a code generation rule for every project

  Background:
    Given "msg/jolt.build" contains:
      """
      task msg {
        fb = use rule.flatbuffers.cxx { schemas = ["monster.fbs"] }
        use rule.cxx.library { use fb }
        export headers { incpaths += fb.incpaths }
      }
      """

  @FLATBUF-001-S01
  Scenario: flatc generates C++ headers that tasks include
    When the user runs "jolt build msg"
    Then one flatbuffers.generate job runs flatc --cpp for "msg/monster.fbs"
    And tasks that require "msg" include "monster_generated.h"

  @FLATBUF-001-S02
  Scenario: Generated Go becomes part of a Go package
    Given the task "svc" has fb = use rule.flatbuffers.go { schemas = ["msg/monster.fbs"]  package = "msg" } and use rule.go.executable { sources = fb.sources }
    When the user runs "jolt build svc"
    Then flatc runs with --go and the go.build job builds with the generated .go files added to "msg" through -overlay

  @FLATBUF-001-S03
  Scenario: Generated Rust is included by the crate
    Given the task "tool" has fb = use rule.flatbuffers.rust { schemas = ["msg/monster.fbs"] } and use rule.rust.executable { generated = [fb.dir] }
    When the user runs "jolt build tool"
    Then flatc runs with --rust and the rust.build job runs with JOLT_GENERATED_DIR naming the directory of "monster_generated.rs"

  @FLATBUF-001-S04
  Scenario: gRPC services are generated with grpc = true
    Given the use block of the flatbuffers rule of "msg" also sets grpc = true
    When the user runs "jolt build msg"
    Then flatc runs with --grpc and fb.sources holds "monster.grpc.fb.cc"

  @FLATBUF-001-S05
  Scenario: A schema that doesn't compile fails the job
    Given "msg/monster.fbs" line 3 has a syntax error
    When the user runs "jolt build msg"
    Then the flatbuffers.generate job fails and its output names "msg/monster.fbs" line 3

  @FLATBUF-001-S06
  Scenario: Includes from a dependency's schemas
    Given "msg/monster.fbs" includes "common/vec.fbs" of the task "common", which uses rule.flatbuffers.cxx, and "msg" requires "common"
    When the user runs "jolt build msg"
    Then flatc runs with -I for the schemas of "common" and generates only "monster_generated.h"

  @FLATBUF-001-S07
  Scenario: gRPC with a schema the task generates is an evaluation error
    Given the task "msg" has fbs = use rule.gen.fbs, which produces "monster.fbs"
    And its use block of rule.flatbuffers.cxx sets schemas = fbs.schemas and grpc = true
    When the user runs "jolt build msg"
    Then the build fails with an evaluation error naming the schema "monster.fbs" and the param grpc

  @FLATBUF-001-S08
  Scenario: Go code is one file per schema, in the package named after package
    Given the task "svc" has fb = use rule.flatbuffers.go { schemas = ["msg/monster.fbs"]  package = "internal/msg" }
    When the user runs "jolt build svc"
    Then flatc runs with --go --gen-onefile --go-namespace msg, and fb.sources holds "internal/msg/monster_generated.go" in the package msg

  @FLATBUF-001-S09
  Scenario: A gRPC schema whose namespace doesn't match the Go package is an evaluation error
    Given "msg/monster.fbs" has namespace game.data and an rpc_service
    And the task "svc" has fb = use rule.flatbuffers.go { schemas = ["msg/monster.fbs"]  package = "msg"  grpc = true }
    When the user runs "jolt build svc"
    Then the build fails with an evaluation error naming "msg/monster.fbs", the namespace "game.data" and the package "msg"

  @FLATBUF-001-S10
  Scenario: With grpc, a schema that declares no rpc_service isn't checked against the Go package
    Given "msg/types.fbs" has namespace game.data and no rpc_service, and "msg/monster.fbs" has namespace game.msg and the rpc_service Greeter
    And the task "svc" has fb = use rule.flatbuffers.go { schemas = ["msg/types.fbs", "msg/monster.fbs"]  package = "msg"  grpc = true }
    When the user runs "jolt build svc"
    Then flatc runs with --go --grpc, and fb.sources holds "msg/types_generated.go", "msg/monster_generated.go" and "msg/Greeter_grpc.go"

  @FLATBUF-001-S11
  Scenario: With --go-namespace in flags, a gRPC schema's namespace is checked against that name
    Given "msg/monster.fbs" has namespace game.data and an rpc_service
    And the task "svc" has fb = use rule.flatbuffers.go { schemas = ["msg/monster.fbs"]  package = "msg"  grpc = true  flags = ["--go-namespace", "data"] }
    When the user runs "jolt build svc"
    Then flatc runs with --go-namespace data after --go-namespace msg, and the generated Go is in the package data

  @FLATBUF-001-S12
  Scenario: A gRPC schema without a namespace is an evaluation error
    Given "msg/monster.fbs" declares no namespace and has an rpc_service
    And the task "svc" has fb = use rule.flatbuffers.go { schemas = ["msg/monster.fbs"]  package = "msg"  grpc = true }
    When the user runs "jolt build svc"
    Then the build fails with an evaluation error naming "msg/monster.fbs", saying that it declares no namespace, and naming the package "msg"

  @FLATBUF-001-S13
  Scenario: gRPC with a schema a dependency generates is an evaluation error
    Given the task "fbsgen" has fbs = use rule.gen.fbs, which produces "monster.fbs", and export schemas { files = fbs.schemas }
    And the task "msg" requires "fbsgen", and its use block of rule.flatbuffers.cxx sets schemas = fbsgen.schemas.files and grpc = true
    When the user runs "jolt build msg"
    Then the build fails with an evaluation error naming the schema "monster.fbs" and the param grpc

  @FLATBUF-001-S14
  Scenario: The Go module in a subdirectory of the task
    Given "svc/go/go.mod" requires github.com/google/flatbuffers, and "svc/jolt.build" contains:
      """
      task svc {
        go.module = "go"
        fb = use rule.flatbuffers.go {
          schemas = ["msg/monster.fbs"]
          package = "go/msg"
        }
        use rule.go.executable { sources = fb.sources }
      }
      """
    When the user runs "jolt build svc"
    Then fb.sources holds "msg/monster_generated.go", its path below the module "svc/go"
    And the go.build job builds the module "svc/go" with it added to "svc/go/msg" through -overlay

  @FLATBUF-001-S15
  Scenario: Includes through a dependency's dependency
    Given the tasks "a", "b" and "c" each use rule.flatbuffers.cxx for "a/a.fbs", "b/b.fbs" and "c/c.fbs"
    And "a/a.fbs" has include "b.fbs", and "b/b.fbs" has include "c.fbs"
    And "a" requires only "b", and "b" requires "c"
    When the user runs "jolt build a"
    Then the flatbuffers.generate job of "a" runs flatc with -I for the schemas of "b" and of "c", and generates only "a_generated.h"
