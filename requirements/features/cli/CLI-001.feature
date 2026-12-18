@CLI-001
Feature: Complete build requests in the shell
  As a developer
  I want the Tab key to complete task names, parameters, their values, configurations and jobs
  So that I can type a build request without looking them up in the recipes

  Background:
    Given a workspace whose "lib/jolt.build" defines the task "lib" with the parameters "debug: bool = false", "opt: int [0, 1, 2, 3] = 0" and "name: string = \"x\""
    And "net/jolt.build" defines the task "libnet" and the abstract task "lib.base"
    And "app/jolt.build" defines the task "app"
    And "jolt.workspace" defines the configurations "linux-amd64-gcc" and "windows-amd64-gcc", and includes "third_party/gopp", which defines the task "gopp.grpc"
    And the user's shell has loaded the script of "jolt completion bash"

  @CLI-001-S01
  Scenario Outline: Every supported shell completes task names
    Given the user's shell is <shell> with the script of "jolt completion <shell>" loaded
    When the user presses Tab after "jolt build li"
    Then the candidates are "lib" and "libnet"

    Examples:
      | shell      |
      | bash       |
      | zsh        |
      | fish       |
      | powershell |

  @CLI-001-S02
  Scenario: Task names include included workspaces' tasks and leave out abstract tasks
    When the user presses Tab after "jolt build "
    Then the candidates are "app", "gopp.grpc", "lib" and "libnet"
    And "lib.base" is not a candidate

  @CLI-001-S03
  Scenario: The commands that take requests complete them
    When the user presses Tab after "jolt clean ap", "jolt generate compdb ap" and "jolt inspect ap", each in turn
    Then each completes the word to "app"

  @CLI-001-S04
  Scenario: A task name is completed without a space after it
    When the user presses Tab after "jolt build app"
    Then the command line reads "jolt build app" with the cursor directly after "app"

  @CLI-001-S05
  Scenario: Parameter names after the task's colon
    When the user presses Tab after "jolt build lib:"
    Then the candidates are "lib:debug=", "lib:name=" and "lib:opt="

  @CLI-001-S06
  Scenario: A parameter already bound is not offered again
    When the user presses Tab after "jolt build lib:debug=true,"
    Then the candidates are "lib:debug=true,name=" and "lib:debug=true,opt="

  @CLI-001-S07
  Scenario: A parameter's allowed values
    When the user presses Tab after "jolt build lib:opt="
    Then the candidates are "lib:opt=0", "lib:opt=1", "lib:opt=2" and "lib:opt=3", in that order

  @CLI-001-S08
  Scenario: A bool parameter's values
    When the user presses Tab after "jolt build lib:debug="
    Then the candidates are "lib:debug=true" and "lib:debug=false"

  @CLI-001-S09
  Scenario: A parameter without allowed values offers nothing, not file names
    Given the current directory holds the files "notes.txt" and "README.md"
    When the user presses Tab after "jolt build lib:name="
    Then there are no candidates and the command line is unchanged

  @CLI-001-S10
  Scenario: An allowed value that needs quotes is offered quoted
    Given the task "test" declares the string parameter "filter" with the allowed values A*:B* and all
    When the user presses Tab after "jolt build test:filter="
    Then the candidates are "test:filter='A*:B*'" and "test:filter=all"

  @CLI-001-S11
  Scenario: Configurations after '@'
    When the user presses Tab after "jolt build lib:debug=true@"
    Then the candidates are "lib:debug=true@host", "lib:debug=true@linux-amd64-gcc" and "lib:debug=true@windows-amd64-gcc"
    And no candidate ends in ".exec"

  @CLI-001-S12
  Scenario: The value of -d completes a task with its colon, parameters and values, and no configuration
    When the user presses Tab after "jolt build -d li", then after "jolt build -d lib:o", then after "jolt build -d lib:debug=true@"
    Then the first completes to "lib:" and "libnet:", the second to "lib:opt=", and the third offers nothing

  @CLI-001-S13
  Scenario: Jobs after the configuration's colon
    Given the task instance "lib@linux-amd64-gcc" declares compile jobs with the outputs "src/a.o" and "src/b.o" and an archive job with the output "liblib.a"
    When the user presses Tab after "jolt build lib@linux-amd64-gcc:src/"
    Then the candidates are "lib@linux-amd64-gcc:src/a.o" and "lib@linux-amd64-gcc:src/b.o"

  @CLI-001-S14
  Scenario: A job's output is completed with a space after it
    Given the task instance "lib@linux-amd64-gcc" declares one job with an output starting "liblib", "liblib.a"
    When the user presses Tab after "jolt build lib@linux-amd64-gcc:liblib"
    Then the command line reads "jolt build lib@linux-amd64-gcc:liblib.a " with a space after the output

  @CLI-001-S15
  Scenario: After the task's first colon, outputs are offered when no parameter matches
    Given the default configuration is "linux-amd64-gcc" and "lib@linux-amd64-gcc" declares jobs with the outputs "src/a.o" and "src/b.o"
    When the user presses Tab after "jolt build lib:d", then after "jolt build lib:src/"
    Then the first completes to "lib:debug=" only, and the second offers "lib:src/a.o" and "lib:src/b.o"

  @CLI-001-S16
  Scenario: Only jolt build completes jobs
    When the user presses Tab after "jolt inspect lib@linux-amd64-gcc:src/", "jolt clean lib@linux-amd64-gcc:src/" and "jolt generate compdb lib@linux-amd64-gcc:src/", each in turn
    Then none of them has a candidate

  @CLI-001-S17
  Scenario: No jobs while a parameter without a default is unbound
    Given the task "fw" declares the parameter "board: string" without a default
    When the user presses Tab after "jolt build fw@linux-amd64-gcc:"
    Then there are no candidates

  @CLI-001-S18
  Scenario: jolt inspect also completes definitions
    Given "rules/c.rules" defines the rule "rule.cxx_extra" and "lib/jolt.build" defines the preset "preset.cxx_warnings"
    When the user presses Tab after "jolt inspect rule.cxx_", then after "jolt inspect preset."
    Then the first offers "rule.cxx_extra" among the rules whose name starts with "cxx_", and the second offers "preset.cxx_warnings"

  @CLI-001-S19
  Scenario: Descriptions in zsh
    Given the user's shell is zsh with the script of "jolt completion zsh" loaded
    And the line directly above "task app" in "app/jolt.build" is "# The application"
    When the user presses Tab after "jolt build ap"
    Then the candidate "app" is shown with the description "The application"

  @CLI-001-S20
  Scenario: A recipe with a syntax error offers nothing and prints nothing
    Given "lib/jolt.build" has a syntax error on line 3
    When the user presses Tab after "jolt build li"
    Then there are no candidates, no file name is offered, and nothing is printed on the terminal

  @CLI-001-S21
  Scenario: Completing jobs runs nothing and changes nothing
    Given the local cache holds no artifact of "lib@linux-amd64-gcc"
    When the user presses Tab after "jolt build lib@linux-amd64-gcc:src/"
    Then no job's command has run
    And ".jolt" and the local cache hold the same files as before

  @CLI-001-S22
  Scenario: Outputs are completed one directory level at a time
    Given the task instance "lib@linux-amd64-gcc" declares jobs with the outputs "src/a.o", "src/cli/main.o" and "liblib.a"
    When the user presses Tab after "jolt build lib@linux-amd64-gcc:", then after "jolt build lib@linux-amd64-gcc:src/"
    Then the first offers "lib@linux-amd64-gcc:src/" and "lib@linux-amd64-gcc:liblib.a", and the second offers "lib@linux-amd64-gcc:src/a.o" and "lib@linux-amd64-gcc:src/cli/"
    And no space follows "lib@linux-amd64-gcc:src/cli/" when it is the only candidate
