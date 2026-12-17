@DSL-019
Feature: Define a task from another task with task <name> : <base>, and a task that is only a base with abstract task
  As a recipe author
  I want a task that builds like another task with a few changes, and tasks that share settings through a base that is never built
  So that I don't repeat the other task's settings

  Background:
    Given "cli/jolt.build" contains:
      """
      task jolt.cli {
        use rule.cxx.executable
        requires    = [jolt.lib]
        cxx.sources = glob("src/*.cpp")
        cxx.defines = ["JOLT_CLI"]
      }

      task jolt.cli.debug : jolt.cli {
        cxx.optimize = "none"
      }
      """

  @DSL-019-S01
  Scenario: The new task gets the base task's values and dependencies
    When the task "jolt.cli.debug" is evaluated
    Then rule.cxx.executable receives the sources "cli/src/*.cpp", the defines ["JOLT_CLI"] and the optimize "none"
    And "jolt.cli.debug" requires "jolt.lib"

  @DSL-019-S02
  Scenario: It gets the base task's rules
    When the user runs "jolt build jolt.cli.debug"
    Then a link job runs for "jolt.cli.debug"
    And its bin artifact names the executable that job links as its program

  @DSL-019-S03
  Scenario: Values can be replaced or extended
    Given the body of jolt.cli.debug also has cxx.defines += ["DEBUG"] and cxx.sources = ["src/main.cpp"]
    When the task "jolt.cli.debug" is evaluated
    Then rule.cxx.executable receives the defines ["JOLT_CLI", "DEBUG"] and the sources ["cli/src/main.cpp"]

  @DSL-019-S04
  Scenario: A missing base is an error
    Given line 8 of "cli/jolt.build" is "task jolt.cli.debug : jolt.cly {"
    When the task "jolt.cli.debug" is evaluated
    Then evaluation fails with an error naming "jolt.cly" and "cli/jolt.build" line 8

  @DSL-019-S05
  Scenario: A cycle of inheriting tasks is an error
    Given task a : b { } and task b : a { }
    When the task "a" is evaluated
    Then evaluation fails with an error naming "a" and "b"

  @DSL-019-S06
  Scenario: An inherited path stays relative to the base task's recipe
    Given "analysis/jolt.build" contains task cli.debug : jolt.cli { cxx.optimize = "none" }
    When the task "cli.debug" is evaluated
    Then rule.cxx.executable receives the sources "cli/src/*.cpp", not "analysis/src/*.cpp"

  @DSL-019-S07
  Scenario: Values inside the base task's use blocks are passed on
    Given the use line of jolt.cli is use rule.cxx.executable { defines += ["MAIN"] }
    When the task "jolt.cli.debug" is evaluated
    Then rule.cxx.executable receives the defines ["JOLT_CLI", "MAIN"]

  @DSL-019-S08
  Scenario: A use block of the new task amends the inherited one, and the rule runs once
    Given the use line of jolt.cli is use rule.cxx.executable { defines += ["MAIN"] }
    And the body of jolt.cli.debug also has use rule.cxx.executable { defines += ["TRACE"] }
    When the user runs "jolt build jolt.cli.debug"
    Then each compile of "jolt.cli.debug" runs g++ with -DJOLT_CLI, -DMAIN and -DTRACE, in that order
    And exactly one link job runs for "jolt.cli.debug"

  @DSL-019-S09
  Scenario: = in the new task's use block replaces the inherited block's value
    Given the use line of jolt.cli is use rule.cxx.executable { sources = ["src/main.cpp"] }
    And the body of jolt.cli.debug also has use rule.cxx.executable { sources = ["src/debug_main.cpp"] }
    When the task "jolt.cli.debug" is evaluated
    Then rule.cxx.executable receives the sources ["cli/src/debug_main.cpp"]

  @DSL-019-S10
  Scenario: Inherited rules run first, in the base task's order, each once
    Given the workspace rules pp.gen, whose param inputs is a list<path>, and tidy.run, whose params all have defaults
    And "gen/jolt.build" contains:
      """
      task gen.lib {
        use rule.pp.gen
        use rule.cxx.library
        pp.inputs = ["a.in"]
      }

      task gen.lib.tidy : gen.lib {
        use rule.tidy.run
        use rule.pp.gen { inputs += ["b.in"] }
      }
      """
    When the user runs "jolt inspect gen.lib.tidy"
    Then it shows the rules rule.pp.gen, rule.cxx.library and rule.tidy.run, in that order, each once
    And it shows pp.inputs with the value ["gen/a.in", "gen/b.in"]

  @DSL-019-S11
  Scenario: The new task reads an inherited result
    Given the workspace rule pp.gen, which provides sources, the C++ files it generates from its inputs
    And "gen/jolt.build" contains:
      """
      task gen.base {
        pp = use rule.pp.gen { inputs = ["a.in"] }
      }

      task gen.lib : gen.base {
        use rule.cxx.library { sources = pp.sources }
      }
      """
    When the user runs "jolt build gen.lib"
    Then rule.cxx.library of "gen.lib" compiles the C++ file that the job of rule.pp.gen generated from "gen/a.in"

  @DSL-019-S12
  Scenario: An assigned use line of an inherited rule is an error
    Given the "gen/jolt.build" of DSL-019-S11
    And line 6 of "gen/jolt.build" is "  pp2 = use rule.pp.gen { inputs += [\"b.in\"] }", in the task "gen.lib"
    When the task "gen.lib" is evaluated
    Then evaluation fails with an error naming "gen/jolt.build" line 6 and the inherited use line, "gen/jolt.build" line 2
    And the error says to amend it with use rule.pp.gen { ... }

  @DSL-019-S13
  Scenario: The base task's export block applies before the new task's
    Given "lib/jolt.build" contains:
      """
      task jolt.lib {
        use rule.cxx.library
        cxx.sources = glob("src/*.cpp")
        export headers { incpaths = ["include"] }
      }

      task jolt.lib.gen : jolt.lib {
        export headers { incpaths += ["gen"] }
      }
      """
    When the task "jolt.lib.gen" is evaluated
    Then the incpaths of its headers artifact are ["lib/include", "lib/gen"]

  @DSL-019-S14
  Scenario: Amending a rule that the base task uses twice is an error
    Given the task "gen.all" has use rule.pp.gen { inputs = ["a.in"] } on line 2 and use rule.pp.gen { inputs = ["b.in"] } on line 3 of "gen/jolt.build"
    And line 7 of "gen/jolt.build" is "  use rule.pp.gen { inputs += [\"c.in\"] }", in the task "gen.more : gen.all"
    When the task "gen.more" is evaluated
    Then evaluation fails with an error naming "gen/jolt.build" lines 7, 2 and 3

  @DSL-019-S15
  Scenario: Two tasks share their settings through an abstract task
    Given "cli/jolt.build" contains instead:
      """
      abstract task jolt.cli.common {
        requires    = [jolt.lib]
        cxx.sources = glob("src/*.cpp")
        cxx.defines = ["JOLT_CLI"]
      }

      task jolt.cli : jolt.cli.common {
        use rule.cxx.executable
      }

      task jolt.cli.objs : jolt.cli.common {
        use rule.cxx.library
      }
      """
    When the user runs "jolt build jolt.cli.objs"
    Then each source "cli/src/*.cpp" is compiled with -DJOLT_CLI for "jolt.cli.objs"
    And an archive job runs for "jolt.cli.objs", and no link job

  @DSL-019-S16
  Scenario: An abstract task may leave params unbound and values unset
    Given "fw/jolt.build" contains:
      """
      abstract task fw.base {
        param board: string
        use rule.cxx.executable
        cxx.defines = ["BOARD=${board}"]
      }

      task fw : fw.base {
        cxx.sources = ["main.cpp"]
      }
      """
    When the user runs "jolt build fw:board=nrf52"
    Then the compile of "fw/main.cpp" runs g++ with -DBOARD=nrf52
    And the build reports no error for "fw.base", which binds no board and sets no sources

  @DSL-019-S17
  Scenario: Requesting an abstract task is an error
    Given the "fw/jolt.build" of DSL-019-S16
    When the user runs "jolt build fw.base:board=nrf52"
    Then the build fails before any job runs
    And the error names "fw.base" and says that it is abstract and that only tasks derived from it can be built

  @DSL-019-S18
  Scenario Outline: Requiring an abstract task or using it as a tool is an error
    Given the "fw/jolt.build" of DSL-019-S16
    And the task "app" uses rule.flash, defined in "rules/flash.rules"
    And line 3 of "<file>" is "<line>"
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names "fw.base", "<file>" line 3 and says that "fw.base" is abstract

    Examples:
      | file               | line                                          |
      | app/jolt.build     |   requires = [fw.base { board = "nrf52" }]    |
      | rules/flash.rules  |   tool image = task fw.base                   |

  @DSL-019-S19
  Scenario: Only a task at the top level of a jolt.build file can be abstract
    Given line 2 of "rules/lib.classes" is "  abstract task ${name}.base {", in the class "lib"
    And the component "net" in "net/jolt.build" applies class.lib
    When the user runs "jolt build net"
    Then the build fails before any job runs
    And the error names "rules/lib.classes" line 2 and says that only a task defined at the top level of a jolt.build file can be abstract

  @DSL-019-S20
  Scenario: The new task gets the base task's use config line
    Given the body of jolt.cli also has use config.linux-arm64-gcc
    When the user runs "jolt build jolt.cli.debug"
    Then "jolt.cli.debug" is built in the configuration "linux-arm64-gcc"

  @DSL-019-S21
  Scenario: A use config line of the new task replaces the inherited one
    Given the body of jolt.cli also has use config.linux-arm64-gcc
    And the body of jolt.cli.debug also has use config.linux-amd64-gcc
    When the user runs "jolt build jolt.cli.debug"
    Then the build succeeds
    And "jolt.cli.debug" is built in the configuration "linux-amd64-gcc"

  @DSL-019-S22
  Scenario: A use line without a block for an inherited rule is an error
    Given line 9 of "cli/jolt.build" is "  use rule.cxx.executable", in the task "jolt.cli.debug"
    When the task "jolt.cli.debug" is evaluated
    Then evaluation fails with an error naming "cli/jolt.build" line 9 and the inherited use line, "cli/jolt.build" line 2
    And the error says that the task already uses rule.cxx.executable

  @DSL-019-S23
  Scenario: A derived task gives an inherited param a default
    Given the "fw/jolt.build" of DSL-019-S16
    And "fw/jolt.build" also contains:
      """
      task fw.nrf : fw.base {
        param board: string = "nrf52"
        cxx.sources = ["main.cpp"]
      }
      """
    When the user runs "jolt build fw.nrf"
    Then the compile of "fw/main.cpp" for "fw.nrf" runs g++ with -DBOARD=nrf52

  @DSL-019-S24
  Scenario: Declaring an inherited param again with another type is an error
    Given the "fw/jolt.build" of DSL-019-S23, with the task "fw.nrf" starting on line 11
    And line 12 of "fw/jolt.build" is "  param board: int = 52"
    When the user runs "jolt build fw.nrf"
    Then the build fails before any job runs
    And the error names the param "board", "fw/jolt.build" line 12 and "fw/jolt.build" line 2
