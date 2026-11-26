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
