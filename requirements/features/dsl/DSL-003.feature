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

  @DSL-003-S10
  Scenario: A comprehension over a map is an error
    Given line 5 of "lib/jolt.build" evaluates [for k in { a = "1" }: k]
    When the task "lib" is evaluated
    Then evaluation fails
    And the error names "lib/jolt.build" line 5 and the type map

  @DSL-003-S11
  Scenario: for each in a task's body is an error
    Given "lib/jolt.build" contains:
      """
      task lib {
        use rule.cxx.library
        cxx.sources = ["a.c"]
        for each f in ["a.c"] {
          cxx.defines += ["X"]
        }
      }
      """
    When the task "lib" is evaluated
    Then evaluation fails
    And the error names "lib/jolt.build" line 4

  @DSL-003-S12
  Scenario: A job on a worker gets the client's value of a listed variable
    Given the task "lib" declares env = ["CC_LAUNCHER"]
    And the client's environment has CC_LAUNCHER="ccache" and the worker's has CC_LAUNCHER="sccache"
    When a job of "lib" runs on the worker in "jolt build --remote lib"
    Then the job's environment contains CC_LAUNCHER with the value "ccache"

  @DSL-003-S13
  Scenario: A listed variable the client doesn't set isn't set in the job
    Given the task "lib" declares env = ["CC_LAUNCHER"]
    And the client's environment doesn't set CC_LAUNCHER
    When a job of "lib" runs
    Then the job's environment doesn't contain CC_LAUNCHER
    And setting CC_LAUNCHER to "" in the client's environment changes the fingerprints of the jobs of "lib"

  @DSL-003-S14
  Scenario: ${out} in a task's body is an error
    Given line 4 of "lib/jolt.build" is:
      """
        cxx.defines = ["OUT=${out}"]
      """
    When the task "lib" is evaluated
    Then evaluation fails
    And the error names "lib/jolt.build" line 4 and the unknown name "out"

  @DSL-003-S15
  Scenario: A placeholder where evaluation needs the text is an error
    Given line 6 of "rules/gen.rules", in a job block of the rule "gen", is:
      """
          outputs = ["${out}/a.h"]
      """
    And the task "app" uses rule.gen
    When the task "app" is evaluated
    Then evaluation fails
    And the error names "rules/gen.rules" line 6 and says that outputs are relative to ${out}, without placeholders

  @DSL-003-S16
  Scenario: \${ reaches the command as written
    Given a job of the rule "show" uses host.sh and has:
      """
          run = ["${host.sh}", "-c", "echo \${HOME}"]
      """
    When the job runs
    Then its command's third argument is "echo ${HOME}"
    And the job prints the path of its private home directory

  @DSL-003-S17
  Scenario: Two entries of a map literal with the same key are an error
    Given line 4 of "lib/jolt.build" evaluates { a = "1", "a" = "2" }
    When the task "lib" is evaluated
    Then evaluation fails
    And the error names "lib/jolt.build" line 4 and the key "a"

  @DSL-003-S18
  Scenario: A map literal's entries are ordered by key
    When a recipe evaluates { b = "1", a = "2" } == { a = "2", b = "1" }
    Then the value is true
    And the keys of { b = "1", a = "2" } are "a" and "b", in that order

  @DSL-003-S19
  Scenario: Listing a variable the sandbox sets in env is an error
    Given line 3 of "lib/jolt.build" is:
      """
        env         = ["PATH"]
      """
    When the task "lib" is evaluated
    Then evaluation fails
    And the error names the variable "PATH" and "lib/jolt.build" line 3

  @DSL-003-S20
  Scenario: An exported variable takes precedence over the env list
    Given the task "lib" declares env = ["SDK_ROOT"] and requires "sdk"
    And "sdk" exports SDK_ROOT = "${root}/sdk" with export env
    And the client's environment has SDK_ROOT="/opt/sdk"
    When a job of "lib" runs
    Then the job's environment contains SDK_ROOT with the path of the staged outputs of "sdk" followed by "/sdk", not "/opt/sdk"
