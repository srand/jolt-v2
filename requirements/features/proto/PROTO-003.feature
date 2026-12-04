@PROTO-003
Feature: Generate Rust from .proto files with rule.protobuf.rust
  As a developer whose Rust uses protocol buffers
  I want the generated Rust made available to my crate
  So that I don't need a build script to run protoc

  Background:
    Given "tool/Cargo.lock" locks prost and "tool/jolt.build" contains:
      """
      task tool {
        pb = use rule.protobuf.rust { protos = ["proto/api.proto"] }
        use rule.rust.executable { generated = [pb.dir] }
      }
      """
    And "tool/src/main.rs" has include!(concat!(env!("JOLT_GENERATED_DIR"), "/api.rs"))

  @PROTO-003-S01
  Scenario: Generated Rust is included by the crate
    When the user runs "jolt build tool"
    Then one protobuf.generate job runs protoc --prost_out with protoc-gen-prost
    And the rust.build job runs with JOLT_GENERATED_DIR naming the staged directory of "api.rs", and the binary builds

  @PROTO-003-S02
  Scenario: gRPC services are generated with grpc = true
    Given the use block of the protobuf rule also sets grpc = true
    When the user runs "jolt build tool"
    Then protoc also runs protoc-gen-tonic and the generated directory holds the service code
