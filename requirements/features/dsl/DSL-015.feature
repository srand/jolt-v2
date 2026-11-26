@DSL-015
Feature: Declare the host programs a rule's jobs run
  As a rule author
  I want to run programs installed on the machine inside the sandbox
  So that scripts and archivers work, and an updated program rebuilds what it produced

  Background:
    Given "build/rules/gen.rules" contains:
      """
      rule codegen {
        param script: path
        host python3 { dirs = ["/usr/lib/python3.12"] }
        job {
          inputs  = [script]
          outputs = ["gen.h"]
          run     = ["${python3}", script, "${out}/gen.h"]
        }
      }
      """
    And the task "api" has use rule.codegen { script = "gen.py" }
    And the machine running the job has "/usr/bin/python3" on its PATH

  @DSL-015-S01
  Scenario: A declared host program runs in the sandbox
    When the user runs "jolt build api" in "ws"
    Then the job runs "/usr/bin/python3" with "gen.py"
    And the job may read "/usr/lib/python3.12"
    And the job succeeds

  @DSL-015-S02
  Scenario: The host program's executable is part of the fingerprint
    Given "jolt build api" has succeeded and its artifact is cached
    And "/usr/bin/python3" is replaced by a different executable
    When the user runs "jolt build api" in "ws"
    Then the codegen job has a different fingerprint
    And the codegen job is executed

  @DSL-015-S03
  Scenario: The placeholder stays symbolic in the fingerprint
    Given a second machine with python3 at "/opt/py/bin/python3", identical to "/usr/bin/python3"
    When the codegen job's fingerprint is computed on both machines
    Then the fingerprints are equal

  @DSL-015-S04
  Scenario: A host program that isn't on the PATH fails the job
    Given the machine running the job has no "python3" on its PATH
    When the user runs "jolt build api" in "ws"
    Then the codegen job fails
    And the error names "python3" and the machine

  @DSL-015-S05
  Scenario: A relative directory is an evaluation error
    Given the host declaration on line 3 of "build/rules/gen.rules" has dirs = ["lib/python3"]
    When the task "api" is evaluated
    Then evaluation fails
    And the error names "lib/python3" and "build/rules/gen.rules" line 3

  @DSL-015-S06
  Scenario: A host program and a tool with the same name are an error
    Given the rule also declares tool python3 = task python [config = exec]
    When the task "api" is evaluated
    Then evaluation fails
    And the error names both declarations of "python3"
