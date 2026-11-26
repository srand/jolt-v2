@DSL-008
Feature: Write rules that declare jobs and compose within a task
  As a builtin maintainer or recipe author
  I want rules that state each job's inputs, outputs and command
  So that builds are debuggable and cache correctly

  Background:
    Given "build/rules/protobuf.rules" contains:
      """
      rule protobuf {
        param protos: list<path>
        tool  protoc = task protoc [config = exec]
        for each p in protos {
          job {
            inputs  = [p]
            outputs = ["${p.stem}.pb.cc", "${p.stem}.pb.h"]
            run     = ["${protoc}", "--cpp_out=${out}", p]
          }
        }
        provides sources += outputs(".pb.cc")
        provides headers += outputs(".pb.h")
      }
      """
    And "api/proto" contains "a.proto" and "b.proto"

  @DSL-008-S01
  Scenario: One job per file
    Given the task "api" has use rule.protobuf { protos = glob("proto/*.proto") }
    When the task "api" is evaluated
    Then it has a protobuf job for "api/proto/a.proto" and one for "api/proto/b.proto"

  @DSL-008-S02
  Scenario: Provided outputs feed the next rule
    Given the task "api" uses rule.protobuf and then rule.cxx.library
    When the task "api" is evaluated
    Then the sources that rule.cxx.library receives include "a.pb.cc" and "b.pb.cc"

  @DSL-008-S03
  Scenario: Values in a use block are seen only by that rule
    Given the task "api" sets defines = ["API"]
    And has use rule.cxx.library { defines += ["EXTRA"] }
    And has use rule.clang_tidy
    When the task "api" is evaluated
    Then rule.cxx.library receives defines ["API", "EXTRA"]
    And rule.clang_tidy receives defines ["API"]

  @DSL-008-S04
  Scenario: Assignment order doesn't matter
    Given the task "api" assigns sources after its use lines
    When the task "api" is evaluated
    Then the result is the same as when sources is assigned before its use lines

  @DSL-008-S05
  Scenario: An undeclared name is an error
    Given line 4 of "api/jolt.build" is "  sorces = [\"x.cpp\"]"
    When the user runs "jolt build api"
    Then the build fails
    And the error names "sorces" and "api/jolt.build" line 4

  @DSL-008-S06
  Scenario: Fingerprints don't depend on machine-specific paths
    Given a protobuf job of "api" for "api/proto/a.proto"
    When the job is fingerprinted on a Linux worker and on a Windows worker
    Then both fingerprints are equal

  @DSL-008-S07
  Scenario: Arguments are passed without a shell
    Given a job with run = ["echo", "a b", "$HOME"]
    When the job runs
    Then the command receives exactly the two arguments "a b" and "$HOME"
