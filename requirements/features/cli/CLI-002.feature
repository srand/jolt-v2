@CLI-002
Feature: Generate files for other tools with jolt generate <generator>
  As a developer
  I want one command that writes compilation databases, lock files and other files for tools
  So that I find them in one place and new generators don't add top-level commands

  Background:
    Given a workspace at "/home/dev/ws"
    And "app/jolt.build" defines a task "app" that uses rule.cxx.executable with cxx.sources = ["main.cpp"]
    And "rules/toolchains.rules" defines a java toolchain "jdk21" that sets artifacts and lock = "jdk21.lock"

  @CLI-002-S01
  Scenario: jolt generate compdb writes the compilation database as jolt compdb did
    When the user runs "jolt generate compdb app"
    Then "/home/dev/ws/compile_commands.json" holds 1 entry, for "app/main.cpp"
    And the last line printed names "/home/dev/ws/compile_commands.json" and 1 entry
    And the command exits with code 0

  @CLI-002-S02
  Scenario: A lock generator writes the lock file of its toolchain
    When the user runs "jolt generate maven.lock jdk21"
    Then "rules/jdk21.lock" is written as JAVA-002 gives it
    And the last line printed names the lock file and its number of artifacts

  @CLI-002-S03
  Scenario: Without a generator, the generators are listed
    When the user runs "jolt generate"
    Then the output lists "compdb", "helm.lock", "maven.lock" and "nuget.lock" in that order, each with a one-line description
    And the command exits with code 0

  @CLI-002-S04
  Scenario: A generator's help shows its arguments and options
    When the user runs "jolt generate compdb --help"
    Then the output shows the usage "jolt generate compdb" with build requests as its arguments and the options -o, -d, -j and --salt

  @CLI-002-S05
  Scenario: An unknown generator is a usage error with a suggestion
    When the user runs "jolt generate compbd app"
    Then it fails with exit code 2 and an error naming "compbd"
    And the error suggests "compdb" and lists the generators
    And no job ran and no file was written

  @CLI-002-S06
  Scenario Outline: The replaced commands no longer exist
    When the user runs "<command>"
    Then it fails with exit code 2 and the error for an unknown command naming "<name>"

    Examples:
      | command             | name   |
      | jolt compdb app     | compdb |
      | jolt maven lock     | maven  |
      | jolt nuget lock     | nuget  |
      | jolt helm lock      | helm   |

  @CLI-002-S07
  Scenario: Tab completes generators and then compdb's build requests
    Given the user's shell has loaded the script of "jolt completion bash"
    When the user presses Tab after "jolt generate " and then after "jolt generate compdb ap"
    Then the first offers "compdb", "helm.lock", "maven.lock" and "nuget.lock"
    And the second completes to "jolt generate compdb app"

  @CLI-002-S08
  Scenario: jolt generate compdb keeps the placement directory and jolt clean removes it
    Given "jolt generate compdb app" has succeeded
    When the user runs "jolt clean --yes"
    Then ".jolt/compdb" doesn't exist and "compile_commands.json" is unchanged
