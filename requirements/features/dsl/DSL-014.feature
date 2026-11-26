@DSL-014
Feature: Declare the CPUs, memory and time a job needs
  As a rule or recipe author
  I want to state how many CPUs and how much memory a job needs
  So that heavy jobs get what they need without overloading the machine or changing fingerprints

  Background:
    Given "build/rules/lto.rules" contains:
      """
      rule lto_link {
        param objects: list<path>
        job {
          inputs    = objects
          outputs   = ["app"]
          resources {
            cpus   = 8
            memory = 12 GiB
          }
          run       = ["g++", "-flto=${cpus}", "-o", "${out}/app"] + objects
        }
      }
      """

  @DSL-014-S01
  Scenario: A job's own resources block sets its resources
    Given the task "app" has use rule.lto_link
    When the task "app" is evaluated
    Then its link job needs 8 CPUs and 12 GiB of memory

  @DSL-014-S02
  Scenario: A job without a resources block needs 1 CPU and reserves no memory
    Given a rule whose job block has no resources block
    When a task using that rule is evaluated
    Then the job needs 1 CPU and reserves no memory

  @DSL-014-S03
  Scenario: A task overrides resources by job kind, field by field
    Given "app/jolt.build" contains:
      """
      task app {
        use rule.cxx.executable
        resources             { memory = 1 GiB }
        resources cxx.link {
          memory = 16 GiB
          cpus   = 4
        }
      }
      """
    When the task "app" is evaluated
    Then its cxx.link job needs 4 CPUs and 16 GiB of memory
    And each of its cxx.compile jobs needs 1 CPU and 1 GiB of memory

  @DSL-014-S04
  Scenario: A task's resources block beats the rule's own values
    Given the task "app" has use rule.lto_link and resources job { cpus = 2 }
    When the task "app" is evaluated
    Then its link job needs 2 CPUs and 12 GiB of memory

  @DSL-014-S05
  Scenario: Changing resources doesn't change fingerprints
    Given the task "app" has use rule.lto_link
    And the fingerprint of its link job is known
    When the rule's resources block is changed to cpus = 16 and memory = 24 GiB
    Then the fingerprint of its link job is unchanged

  @DSL-014-S06
  Scenario: A decimal size unit is an error suggesting the binary one
    Given a resources block on line 5 of "build/rules/big.rules" with memory = 12 GB
    When a task using that rule is evaluated
    Then evaluation fails
    And the error names "build/rules/big.rules" line 5 and says "12 GB: use 12 GiB"

  @DSL-014-S07
  Scenario: A resources block can't read configuration attributes
    Given a resources block on line 5 of "build/rules/big.rules" with cpus = config.cores
    When a task using that rule is evaluated
    Then evaluation fails
    And the error names the attribute "cores" and "build/rules/big.rules" line 5

  @DSL-014-S08
  Scenario Outline: Invalid resources are errors
    Given a resources block on line 5 of "build/rules/big.rules" containing <field>
    When a task using that rule is evaluated
    Then evaluation fails
    And the error names "<name>", "build/rules/big.rules" line 5 and <what>

    Examples:
      | field          | name   | what              |
      | cpus = 0       | cpus   | the value 0       |
      | memory = 0 B   | memory | the value 0 B     |
      | gpus = 1       | gpus   | that it's unknown |

  @DSL-014-S09
  Scenario: A task naming an unknown job kind is an error
    Given "app/jolt.build" has resources cxx.lnk { memory = 8 GiB } on line 3
    When the task "app" is evaluated
    Then evaluation fails
    And the error names the kind "cxx.lnk" and "app/jolt.build" line 3

  @DSL-014-S10
  Scenario Outline: Duration literals
    Given a resources block on line 5 of "build/rules/big.rules" with timeout = <value>
    When a task using that rule is evaluated
    Then <outcome>

    Examples:
      | value  | outcome                                                                  |
      | 90 s   | the job's timeout is 90 seconds                                          |
      | 2 h    | the job's timeout is 7200 seconds                                        |
      | 30 m   | evaluation fails with an error naming line 5 and saying "30 m: use 30 min" |
      | 0 s    | evaluation fails with an error naming "timeout" and the value 0 s        |
