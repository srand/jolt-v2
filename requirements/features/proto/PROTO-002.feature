@PROTO-002
Feature: Generate Go from .proto files with rule.protobuf.go
  As a developer whose Go uses protocol buffers
  I want the generated Go passed into my package's build
  So that I don't check generated code in or write a generation rule

  Background:
    Given "svc/go.mod" requires google.golang.org/protobuf and "svc/jolt.build" contains:
      """
      task svc {
        pb = use rule.protobuf.go {
          protos  = ["api/api.proto"]
          package = "api"
        }
        use rule.go.executable { sources = pb.sources }
      }
      """

  @PROTO-002-S01
  Scenario: Generated Go becomes part of the program's package
    When the user runs "jolt build svc"
    Then one protobuf.generate job runs protoc --go_out with protoc-gen-go
    And the go.build job builds with "api/api.pb.go" added to the package directory "svc/api" through -overlay

  @PROTO-002-S02
  Scenario: gRPC services are generated with grpc = true
    Given the use block of the protobuf rule also sets grpc = true
    When the user runs "jolt build svc"
    Then protoc also runs protoc-gen-go-grpc and pb.sources holds "api/api_grpc.pb.go"

  @PROTO-002-S03
  Scenario: The Go module in a subdirectory of the task
    Given "svc/go/go.mod" requires google.golang.org/protobuf and "svc/jolt.build" contains:
      """
      task svc {
        go.module = "go"
        pb = use rule.protobuf.go {
          protos  = ["api/api.proto"]
          package = "go/api"
        }
        use rule.go.executable { sources = pb.sources }
      }
      """
    When the user runs "jolt build svc"
    Then pb.sources holds "api/api.pb.go", its path below the module "svc/go"
    And the go.build job builds the module "svc/go" with "api/api.pb.go" added to the package directory "svc/go/api" through -overlay

  @PROTO-002-S04
  Scenario: With grpc, only a .proto file that declares a service has a _grpc.pb.go file
    Given "svc/api/types.proto" declares no service and "svc/api/api.proto" declares the service Greeter
    And the use block of the protobuf rule sets protos = ["api/types.proto", "api/api.proto"] and grpc = true
    When the user runs "jolt build svc"
    Then the protobuf.generate job succeeds, and pb.sources holds "api/types.pb.go", "api/api.pb.go" and "api/api_grpc.pb.go" and no "api/types_grpc.pb.go"
