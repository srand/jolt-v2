@DSL-003
Feature: Evaluate recipes without hidden inputs
  As any user of the shared cache
  I want recipe evaluation to depend only on recorded inputs
  So that cached results are never reused for different inputs

  @DSL-003-S01
  Scenario: Glob results are sorted and become influences
    Given "lib/src" contains "b.cpp" and "a.cpp"
    And the task "lib" sets sources to glob("src/*.cpp")
    When the task "lib" is evaluated
    Then its sources are "lib/src/a.cpp" and "lib/src/b.cpp" in that order
    And adding "lib/src/c.cpp" changes the fingerprints of the jobs of "lib"

  @DSL-003-S02
  Scenario: Only declared environment variables reach jobs
    Given the task "lib" declares env = ["CC_LAUNCHER"]
    And the client's environment has CC_LAUNCHER="ccache" and SECRET="x"
    When a job of "lib" runs
    Then the job's environment contains CC_LAUNCHER with the value "ccache"
    And the job's environment doesn't contain SECRET

  @DSL-003-S03
  Scenario: A declared environment variable influences the fingerprint
    Given the task "lib" declares env = ["CC_LAUNCHER"]
    When CC_LAUNCHER changes from "ccache" to "sccache"
    Then the fingerprints of the jobs of "lib" change

  @DSL-003-S04
  Scenario: A list comprehension filters and maps a list
    Given a list ["a.cpp", "b.h", "c.cpp"]
    When a recipe evaluates [for f in files if ends_with(f, ".cpp"): replace(f, ".cpp", ".o")]
    Then the value is ["a.o", "c.o"]

  @DSL-003-S05
  Scenario: Lists and maps are indexed
    Given the values programs = ["protoc", "protoc-gen-cpp"] and counts = { a = 1, b = 2 }
    When a recipe evaluates programs[0], programs[1] and counts["b"]
    Then the values are "protoc", "protoc-gen-cpp" and 2

  @DSL-003-S06
  Scenario: An index past the end of a list is an error
    Given line 4 of "lib/jolt.build" evaluates programs[2] where programs = ["protoc", "protoc-gen-cpp"]
    When the task "lib" is evaluated
    Then evaluation fails
    And the error names "lib/jolt.build" line 4, the index 2 and the length 2

  @DSL-003-S07
  Scenario: A key a map doesn't have is an error
    Given line 4 of "lib/jolt.build" evaluates counts["c"] where counts = { a = 1, b = 2 }
    When the task "lib" is evaluated
    Then evaluation fails
    And the error names "lib/jolt.build" line 4, the key "c" and the keys "a" and "b"

  @DSL-003-S08
  Scenario: A map comprehension builds a map from a list
    Given the value programs = ["protoc", "protoc-gen-cpp", "README"]
    When a recipe evaluates {for p in programs if p != "README": p = "bin/${p}"}
    Then the value is the map { protoc = "bin/protoc", "protoc-gen-cpp" = "bin/protoc-gen-cpp" }

  @DSL-003-S09
  Scenario: Two equal keys in a map comprehension are an error
    Given line 6 of "lib/jolt.build" evaluates {for f in ["a.c", "a.h"]: replace(f, ".h", ".c") = f}
    When the task "lib" is evaluated
    Then evaluation fails
    And the error names "lib/jolt.build" line 6 and the key "a.c"
