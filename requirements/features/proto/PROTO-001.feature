@PROTO-001
Feature: Generate C++ from .proto files with rule.protobuf.cxx
  As a developer whose C++ uses protocol buffers
  I want protoc run by a builtin rule and its output passed to my library
  So that I don't write a code generation rule for every project

  Background:
    Given "api/jolt.build" contains:
      """
      task api {
        pb = use rule.protobuf.cxx { protos = ["api.proto"] }
        use rule.cxx.library { use pb }
        requires = [syslib.protobuf]
        export headers { incpaths += pb.incpaths }
      }
      """

  @PROTO-001-S01
  Scenario: protoc generates C++ that the library compiles
    When the user runs "jolt build api"
    Then one protobuf.generate job runs protoc --cpp_out for "api/api.proto"
    And the library compiles "api.pb.cc", and tasks that require "api" include "api.pb.h"

  @PROTO-001-S02
  Scenario: gRPC services are generated with grpc = true
    Given the use block of the protobuf rule also sets grpc = true
    When the user runs "jolt build api"
    Then protoc also runs grpc_cpp_plugin and pb.sources holds "api.grpc.pb.cc"

  @PROTO-001-S03
  Scenario: protoc from a task instead of the machine
    Given the task "protobuf.tools" builds protoc and exports it as the program of its bin artifact
    And the use block of the protobuf rule sets protoc = task protobuf.tools@exec
    When the user runs "jolt build api"
    Then the protobuf.generate job starts after the jobs that produce the bin artifact of "protobuf.tools"
    And it runs the staged protoc of "protobuf.tools", not the host program protoc

  @PROTO-001-S04
  Scenario: A .proto that doesn't compile fails the job
    Given "api/api.proto" line 3 has a syntax error
    When the user runs "jolt build api"
    Then the protobuf.generate job fails and its output names "api/api.proto" line 3

  @PROTO-001-S05
  Scenario: Imports from a dependency's .proto files
    Given "api/api.proto" imports "common/types.proto" of the task "common", which uses rule.protobuf.cxx, and "api" requires "common"
    When the user runs "jolt build api"
    Then protoc runs with -I for the .proto files of "common" and generates only "api.pb.cc" and "api.pb.h"

  @PROTO-001-S06
  Scenario: The gRPC plugin from a task, set in task scope
    Given the task "grpc.plugin" exports grpc_cpp_plugin as the program of its bin artifact
    And the use block of the protobuf rule sets grpc = true
    And "api/jolt.build" sets protobuf.grpc_cpp_plugin = task grpc.plugin@exec
    When the user runs "jolt build api"
    Then the protobuf.generate job runs the host program protoc with the staged grpc_cpp_plugin of "grpc.plugin"
    And the library compiles "api.grpc.pb.cc"
