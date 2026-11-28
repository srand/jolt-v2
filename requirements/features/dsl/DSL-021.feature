@DSL-021
Feature: A rule adds its generated outputs to a named artifact that another rule of the same task defines
  As a recipe author
  I want a code-generating rule to add its generated headers' directory to the library's exported headers
  So that tasks requiring the library include the generated headers without a helper rule

  Background:
    Given "build/rules/proto.rules" contains:
      """
      rule proto.cxx {
        param protos: list<path>
        tool protoc = task protoc
        for each p in protos {
          job {
            inputs  = [p]
            outputs = ["gen/", "gen/${p.stem}.pb.cc", "gen/${p.stem}.pb.h"]
            run     = ["${protoc}", "--cpp_out=${out}/gen", "-I", p.dir, p]
          }
        }
        provides cxx.sources += outputs(".pb.cc")
        provides cxx.headers += outputs(".pb.h")
        provides exports.headers.incpaths += outputs("gen/")
      }
      """
    And the task "api" in "api/jolt.build" has:
      """
      use rule.proto.cxx
      protos = ["proto/a.proto"]
      use rule.cxx.library
      """
    And the task "app" uses rule.cxx.executable, requires "api", and its "main.cpp" includes "a.pb.h"

  @DSL-021-S01
  Scenario: Tasks that require the library find the generated headers
    When the user runs "jolt build app"
    Then the compile of "app/main.cpp" gets the gen/ directory of the proto.cxx job of "api" as an include path
    And it starts only after that job has succeeded
    And the build succeeds

  @DSL-021-S02
  Scenario: A task's own export block doesn't drop what a rule contributed
    Given the task "api" also has export headers { incpaths = ["include"] }
    When the task "api" is evaluated
    Then the incpaths of its headers artifact are "api/include" followed by the gen/ directory of its proto.cxx job

  @DSL-021-S03
  Scenario: The library's own compiles see the contribution through exports.headers
    When the task "api" is evaluated
    Then the compile of "gen/a.pb.cc" gets the gen/ directory of the proto.cxx job as an include path (CXX-002)

  @DSL-021-S04
  Scenario: The contribution goes only to the artifact, not to the later rules' params
    When the task "api" is evaluated
    Then the cxx.incpaths that rule.cxx.library receives don't include the gen/ directory

  @DSL-021-S05
  Scenario: A contribution to an artifact that no rule of the task defines is an error
    Given the task "gen_only" uses rule.proto.cxx and no other rule
    When the task "gen_only" is evaluated
    Then evaluation fails with an error naming the artifact "headers", the task "gen_only" and the line of provides exports.headers.incpaths in "build/rules/proto.rules"

  @DSL-021-S06
  Scenario: A contribution to a field the artifact doesn't have is an error
    Given rule.proto.cxx has provides exports.headers.includes += outputs("gen/") instead
    When the task "api" is evaluated
    Then evaluation fails with an error naming the field "includes", the fields "files", "incpaths" and "defines", and the line of the provides

  @DSL-021-S07
  Scenario: A rule can't replace another rule's artifact field
    Given rule.proto.cxx has provides exports.headers.incpaths = outputs("gen/") instead
    When the task "api" is evaluated
    Then evaluation fails with an error naming the line of the provides and saying a rule can only add (+=) to another rule's artifact
