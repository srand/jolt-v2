@DSL-046
Feature: Host programs at a fixed path
  As a recipe author who writes a rule for a project's own build system
  I want its jobs to have /bin/sh at that path
  So that make and Perl can start the shell as they do outside Jolt

  Background:
    Given "rules/build.rules" defines host sh { path = "/bin/sh" } and host make
    And a rule "project.make" whose job uses host.sh and host.make

  @DSL-046-S01
  Scenario: A makefile whose commands need a shell
    Given the project's makefile runs "for f in a b; do echo $$f; done > list"
    When the user builds a task that uses rule.project.make
    Then the build succeeds and "list" holds "a" and "b"

  @DSL-046-S02
  Scenario: Nothing else of the directory is visible
    Given the machine has /bin/ls, and the rule doesn't use a host program ls
    When the job runs "/bin/ls"
    Then the job fails because /bin/ls doesn't exist

  @DSL-046-S03
  Scenario: Another shell on the machine
    Given the task was built and is in the cache
    When /bin/sh of the machine is replaced by another shell and the user builds the task
    Then its job runs again

  @DSL-046-S04
  Scenario: A machine without the program
    Given a definition host tool { path = "/opt/none/tool" }
    And the machine has no file /opt/none/tool
    When the user builds a task whose rule uses host.tool
    Then the job fails with an error that names "tool", "/opt/none/tool" and the machine

  @DSL-046-S05
  Scenario: A relative path
    Given "rules/build.rules" line 4 defines host tool { path = "bin/tool" }
    When the user builds a task whose rule uses host.tool
    Then the build fails before any job runs, with an error that names "tool", "bin/tool" and line 4 of "rules/build.rules"

  @DSL-046-S06
  Scenario: Perl starts the shell for a pipe
    Given a job that runs "${toolchain.perl}" with a script that opens a pipe to "echo a | sort"
    And its rule uses host.sh and the host program sort
    When the user builds the task
    Then the script reads "a" from the pipe
