@DSL-013
Feature: Choose values with a switch
  As a recipe author
  I want to choose values, dependencies and rules by a parameter or the configuration
  So that variants are explicit instead of encoded in attribute names

  Background:
    Given the workspace defines configurations with os "linux", "macos", "windows" and "none"
    And "nng/jolt.build" contains:
      """
      task nng {
        param tls: bool = false
        use rule.cmake
        switch tls {
          case true {
            requires      += [mbedtls]
            cmake.options += ["NNG_ENABLE_TLS=ON"]
          }
          case false { cmake.options += ["NNG_ENABLE_TLS=OFF"] }
        }
        switch config.os {
          case "windows" { cmake.libs += ["ws2_32"] }
          case "linux", "macos" { cmake.libs += ["pthread"] }
        }
      }
      """

  @DSL-013-S01
  Scenario Outline: A switch on a parameter selects its case
    When the user runs "jolt build nng:tls=<tls>"
    Then the task instance of "nng" has options containing "<option>"
    And it <requires> "mbedtls"

    Examples:
      | tls   | option             | requires          |
      | true  | NNG_ENABLE_TLS=ON  | requires          |
      | false | NNG_ENABLE_TLS=OFF | doesn't require   |

  @DSL-013-S02
  Scenario Outline: One case can list several values
    When the user builds "nng" for a configuration with os "<os>"
    Then the task instance of "nng" has libs ["<lib>"]

    Examples:
      | os      | lib     |
      | linux   | pthread |
      | macos   | pthread |
      | windows | ws2_32  |

  @DSL-013-S03
  Scenario: default applies when no case matches
    Given the switch on config.os also has default { cmake.libs += ["c"] }
    When the user builds "nng" for a configuration with os "none"
    Then the task instance of "nng" has libs ["c"]

  @DSL-013-S04
  Scenario: No match and no default adds nothing
    When the user builds "nng" for a configuration with os "none"
    Then the task instance of "nng" has no libs
    And the build doesn't fail because of the switch

  @DSL-013-S05
  Scenario: An impossible case value is an error
    Given line 9 of "nng/jolt.build" is "    case \"widnows\" { cmake.libs += [\"ws2_32\"] }"
    When the user runs "jolt build nng"
    Then the build fails
    And the error names the value "widnows", the subject "config.os" and "nng/jolt.build" line 9

  @DSL-013-S06
  Scenario: The same value in two cases is an error
    Given the switch on config.os has "linux" in two cases
    When the user runs "jolt build nng"
    Then the build fails
    And the error names the value "linux" and both cases

  @DSL-013-S07
  Scenario: A case can apply a rule
    Given a task "lib" with switch config.toolchain { case "msvc" { use rule.msvc_manifest } }
    When the user builds "lib" for a configuration with toolchain "msvc"
    Then the task instance of "lib" uses rule.msvc_manifest
    And building "lib" for a configuration with toolchain "gcc" doesn't use it

  @DSL-013-S08
  Scenario: A class can generate a task conditionally
    Given class "cxx_component" contains switch config.os { case "linux" { task ${name}.valgrind { use rule.valgrind } } }
    And a component "net" uses class.cxx_component
    When the workspace is evaluated for a configuration with os "windows"
    Then there is no task "net.valgrind"

  @DSL-013-S09
  Scenario: Only the matched case's reads are recorded
    Given a task "fw" with switch config.os { case "none" { defines += ["BOARD_${config.board}"] } default { } }
    And a configuration "c" with os "linux" that defines board = "x"
    When board changes from "x" to "y" in "c"
    Then the fingerprints of the jobs of "fw" in "c" are unchanged

  @DSL-013-S10
  Scenario: A case for a target the workspace hasn't configured is allowed
    Given no configuration in "jolt.workspace" has toolchain "msvc"
    And a task "lib" with switch config.toolchain { case "msvc" { defines += ["MSVC"] } default { } }
    When the user runs "jolt build lib"
    Then the build doesn't fail because of the case "msvc"

  @DSL-013-S11
  Scenario: A task generated for other configurations can't be requested
    Given class "cxx_component" contains switch config.os { case "linux" { task ${name}.valgrind { use rule.valgrind } } }
    And a component "net" uses class.cxx_component
    When the user builds "net.valgrind" for a configuration with os "windows"
    Then the build fails
    And the error names the task "net.valgrind" and the configuration

  @DSL-013-S12
  Scenario: jolt list lists tasks generated in a switch
    Given class "cxx_component" contains switch config.os { case "linux" { task ${name}.valgrind { use rule.valgrind } } }
    And a component "net" uses class.cxx_component
    When the user runs "jolt list"
    Then the output has the line "net.valgrind"

  @DSL-013-S13
  Scenario: Two cases that generate one task name are an error
    Given class "cxx_component" contains switch config.os { case "linux" { task ${name}.check { use rule.valgrind } } case "macos" { task ${name}.check { use rule.leaks } } }
    And a component "net" uses class.cxx_component
    When the user runs "jolt build net"
    Then the build fails
    And the error names "net.check" and both task blocks

  @DSL-013-S14
  Scenario Outline: A switch inside an export block chooses an exported value
    Given "lib/jolt.build" contains:
      """
      task lib {
        use rule.cxx.library
        export headers {
          incpaths = ["include"]
          switch config.os {
            case "windows" { defines += ["LIB_WIN32"] }
            default { defines += ["LIB_POSIX"] }
          }
        }
      }
      """
    When the task "lib" is evaluated in a configuration with os "<os>"
    Then the headers artifact of "lib" has the defines <defines> and the incpath "lib/include"
    And the task instance records a read of config.os

    Examples:
      | os      | defines         |
      | windows | ["LIB_WIN32"]   |
      | linux   | ["LIB_POSIX"]   |

  @DSL-013-S15
  Scenario: A typed field declared in a switch of a rule's export block is an error
    Given line 6 of "build/rules/gen.rules" is "      case \"windows\" { defines: list<string> = [\"WIN\"] }", inside a switch config.os in the export headers block of rule gen.lib
    When the user runs "jolt build lib"
    Then evaluation fails with an error naming "build/rules/gen.rules" line 6
