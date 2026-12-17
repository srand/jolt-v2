@DSL-011
Feature: Configure the workspace in jolt.workspace
  As a developer or cluster operator
  I want the workspace's shared settings in one checked file
  So that every build uses the same settings

  Background:
    Given "jolt.workspace" contains:
      """
      workspace {
        default_config = linux-amd64-gcc
        exclude        = ["third_party"]
        rules          = "build/rules"
        cache { url = "https://cache.example:9090" }
        scheduler { url = "https://sched.example:9091" }
      }
      """

  @DSL-011-S01
  Scenario: Excluded directories are not discovered
    Given a recipe "third_party/zlib/jolt.build"
    When the user runs "jolt build"
    Then the build has no parse job for "third_party/zlib/jolt.build"

  @DSL-011-S02
  Scenario: Workspace rules are found in the rules directory
    Given "build/rules/pb.rules" defines rule "pb"
    And the task "api" has use rule.pb
    When the task "api" is evaluated
    Then it uses the rule defined in "build/rules/pb.rules"

  @DSL-011-S03
  Scenario: A clear-text address is rejected
    Given the cache url is "http://cache.example:9090"
    When the user runs "jolt build"
    Then the build fails
    And the error names the cache url and says https is required

  @DSL-011-S04
  Scenario: A workspace rule can't shadow a builtin rule
    Given "build/rules/cxx.rules" defines a rule named like the builtin rule "cxx.library"
    When the user runs "jolt build"
    Then the build fails
    And the error names the workspace rule and the builtin rule

  @DSL-011-S05
  Scenario: A Nix shell outside the workspace is an error
    Given line 4 of "jolt.workspace" is "  nix { shell = \"../shell.nix\" }"
    When the user runs "jolt build app"
    Then the build fails with an error naming the setting nix.shell and "jolt.workspace" line 4

  @DSL-011-S06
  Scenario: host_toolchain names the toolchain of the builtin configuration host
    Given "build/rules/toolchains.rules" defines toolchain gcc-gnu : gcc { cc = "x86_64-unknown-linux-gnu-gcc" }
    And the workspace block of "jolt.workspace" sets host_toolchain = "gcc-gnu"
    When the user runs "jolt build lib@host"
    Then the client prints that the builtin configuration host uses gcc-gnu
    And the compiles of "lib" run x86_64-unknown-linux-gnu-gcc

  @DSL-011-S07
  Scenario: host_toolchain naming a rust toolchain is an error
    Given line 4 of "jolt.workspace" is "  host_toolchain = \"rust\""
    When the user runs "jolt build lib"
    Then the build fails before it starts, with an error naming "rust", "jolt.workspace" line 4 and saying that host_toolchain names a C/C++ toolchain

  @DSL-011-S08
  Scenario: Rules are found in each of the listed rules directories
    Given the workspace block of "jolt.workspace" sets rules = ["build/rules", "tools/rules"]
    And "build/rules/pb.rules" defines rule "pb"
    And "tools/rules/lint.rules" defines rule "lint"
    And the task "api" has use rule.pb and use rule.lint
    When the task "api" is evaluated
    Then it uses the rule defined in "build/rules/pb.rules" and the rule defined in "tools/rules/lint.rules"

  @DSL-011-S09
  Scenario: A rule defined in two rules directories is an error
    Given the workspace block of "jolt.workspace" sets rules = ["build/rules", "tools/rules"]
    And line 3 of "build/rules/pb.rules" defines rule "pb"
    And line 7 of "tools/rules/more.rules" defines rule "pb"
    When the user runs "jolt build"
    Then the build fails
    And the error names the rule "pb", "build/rules/pb.rules" line 3 and "tools/rules/more.rules" line 7

  @DSL-011-S10
  Scenario: A rules directory that doesn't exist is an error naming its entry
    Given line 5 of "jolt.workspace" is "  rules = [\"build/rules\", \"tools/rulez\"]"
    And "tools/rulez" doesn't exist
    When the user runs "jolt build"
    Then the build fails
    And the error names "tools/rulez" and "jolt.workspace" line 5

  @DSL-011-S11
  Scenario: A rules directory listed twice is an error
    Given lines 5 to 8 of "jolt.workspace" are:
      """
        rules = [
          "build/rules",
          "./build/rules/",
        ]
      """
    When the user runs "jolt build"
    Then the build fails
    And the error names "build/rules" and "jolt.workspace" lines 6 and 7

  @DSL-011-S12
  Scenario: An error in jolt.workspace exits with code 2
    Given jolt.workspace has cache { url = "http://cache.example:9090" } in its workspace block on line 4
    When the user runs "jolt build"
    Then the command exits with exit code 2 before any job runs
    And the error names jolt.workspace line 4
