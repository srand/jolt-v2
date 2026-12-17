@DSL-029
Feature: Name a value inside a block with let
  As a recipe or rule author
  I want to name a value I use several times in a block
  So that I write it once, without making it a value that rules see or that derived tasks inherit

  Background:
    Given the workspace rule pp.gen, which declares the param level: string = "1" and the param inputs: list<path>

  @DSL-029-S01
  Scenario: A local names a value used in several places
    Given "app/jolt.build" contains:
      """
      task app {
        use rule.cxx.executable
        let version = "1.2.3"
        cxx.sources = ["main.cpp"]
        cxx.defines = ["VERSION=${version}", "SOVERSION=${version}"]
      }
      """
    When the user runs "jolt build app"
    Then the compile of "app/main.cpp" runs g++ with -DVERSION=1.2.3 and -DSOVERSION=1.2.3

  @DSL-029-S02
  Scenario: A declared type converts the value
    Given "app/jolt.build" contains:
      """
      task app {
        use rule.cxx.executable
        let gen: path = "build/gen"
        cxx.sources = ["main.cpp"]
        cxx.defines = ["GEN_DIR=${gen.name}"]
      }
      """
    When the user runs "jolt build app"
    Then the compile of "app/main.cpp" runs g++ with -DGEN_DIR=gen

  @DSL-029-S03
  Scenario: A value that doesn't convert to the declared type is an error
    Given line 3 of "app/jolt.build" is "  let level: int = \"3\"", in the task "app"
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names "app/jolt.build" line 3, the expected type int and the actual type string

  @DSL-029-S04
  Scenario: A local can't be changed
    Given line 3 of "app/jolt.build" is "  let defs = [\"A\"]" and line 5 is "  defs += [\"B\"]", in the task "app"
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names "defs", "app/jolt.build" lines 5 and 3, and says that a local can't be changed

  @DSL-029-S05
  Scenario: A second let of the same name in one block is an error
    Given lines 3 and 4 of "app/jolt.build" are "  let v = \"1\"" and "  let v = \"2\"", in the task "app"
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names "v" and "app/jolt.build" lines 3 and 4

  @DSL-029-S06
  Scenario: Reading a local before its let is an error
    Given line 3 of "app/jolt.build" is "  cxx.defines = [\"V=${v}\"]" and line 4 is "  let v = \"1\"", in the task "app"
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names "v", "app/jolt.build" line 3 and line 4

  @DSL-029-S07
  Scenario: A local isn't visible outside its block
    Given "app/jolt.build" contains:
      """
      task app {
        use rule.cxx.executable
        switch config.os {
          case "linux" { let v = "1" }
          default {
          }
        }
        cxx.sources = ["main.cpp"]
        cxx.defines = ["V=${v}"]
      }
      """
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the build fails before any job runs
    And the error names "v" and "app/jolt.build" line 9

  @DSL-029-S08
  Scenario: A use block reads a local of the task body, and its left side is the rule's param
    Given "gen/jolt.build" contains:
      """
      task gen {
        let level = "3"
        use rule.pp.gen { level = level }
        pp.inputs = ["a.in"]
      }
      """
    When the task "gen" is evaluated
    Then the job of rule.pp.gen gets the level "3"

  @DSL-029-S09
  Scenario: Rules don't see a task's locals
    Given "gen/jolt.build" contains:
      """
      task gen {
        let level = "3"
        use rule.pp.gen
        pp.inputs = ["a.in"]
      }
      """
    When the task "gen" is evaluated
    Then the job of rule.pp.gen gets the level "1", the param's default

  @DSL-029-S10
  Scenario Outline: A local named like a name the task can read is an error
    Given "app/jolt.build" contains:
      """
      task app {
        param debug: bool = false
        requires = [zlib]
        pp = use rule.pp.gen { inputs = ["a.in"] }
        use rule.cxx.executable { sources = ["main.cpp"] }
        let <name> = "x"
      }
      """
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names the local "<name>", <other> and "app/jolt.build" line 6

    Examples:
      | name   | other                   |
      | debug  | the param "debug"       |
      | pp     | the result "pp"         |
      | zlib   | the dependency "zlib"   |
      | cxx    | the family "cxx"        |
      | config | "config"                |

  @DSL-029-S11
  Scenario: Inherited statements read the base task's locals
    Given "cli/jolt.build" contains:
      """
      task jolt.cli {
        use rule.cxx.executable
        let v = "2"
        cxx.sources = ["main.cpp"]
        cxx.defines = ["V=${v}"]
      }

      task jolt.cli.debug : jolt.cli {
        cxx.optimize = "none"
      }
      """
    When the user runs "jolt build jolt.cli.debug"
    Then the compile of "cli/main.cpp" for "jolt.cli.debug" runs g++ with -DV=2

  @DSL-029-S12
  Scenario: A derived task's own body doesn't see the base task's locals
    Given the "cli/jolt.build" of DSL-029-S11
    And line 9 of "cli/jolt.build" is "  cxx.defines += [\"W=${v}\"]", in the task "jolt.cli.debug"
    When the user runs "jolt build jolt.cli.debug"
    Then the build fails before any job runs
    And the error names "v" and "cli/jolt.build" line 9

  @DSL-029-S13
  Scenario: A rule names a value with a local in a for each body
    Given the rule pp.gen has, in its for each i in inputs body, the line let out = "${i.stem}.cpp" and a job with outputs = [out]
    And the task "gen" uses rule.pp.gen with pp.inputs = ["a.in", "b.in"]
    When the task "gen" is evaluated
    Then the jobs of rule.pp.gen have the outputs "a.cpp" and "b.cpp"

  @DSL-029-S14
  Scenario: A value written through a local keeps its fingerprint
    Given the task "app" with cxx.defines = ["V=1"] has been built
    And its body now has let v = "1" and cxx.defines = ["V=${v}"] instead
    When the user runs "jolt build app"
    Then the compile of "app/main.cpp" is taken from the local cache

  @DSL-029-S15
  Scenario: jolt fmt writes let lines with single spaces
    Given "app/jolt.build" contains:
      """
      task app {
        let   level:int="3"
        let v =   "1"
        cxx.defines=["V=${v}"]
      }
      """
    When the user runs "jolt fmt app/jolt.build"
    Then "app/jolt.build" contains:
      """
      task app {
        let level: int = "3"
        let v = "1"
        cxx.defines = ["V=${v}"]
      }
      """

  @DSL-029-S16
  Scenario: A let in a block of jolt.workspace is an error
    Given line 6 of "jolt.workspace" is "  let os_name = \"linux\"", in the config block "linux-amd64-gcc"
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names "jolt.workspace" line 6

  @DSL-029-S17
  Scenario: A let in a nested block can't hide a local of its enclosing block
    Given "app/jolt.build" contains:
      """
      task app {
        use rule.cxx.executable
        let v = "1"
        cxx.sources = ["main.cpp"]
        file "main.cpp" {
          let v = "2"
          cxx.defines += ["V=${v}"]
        }
      }
      """
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names "v" and "app/jolt.build" lines 3 and 6

  @DSL-029-S18
  Scenario: A comprehension's variable can't hide a local
    Given "app/jolt.build" contains:
      """
      task app {
        use rule.cxx.executable
        let d = "X"
        cxx.sources = ["main.cpp"]
        cxx.defines = [for d in ["A", "B"]: "${d}=1"]
      }
      """
    When the user runs "jolt build app"
    Then the build fails before any job runs
    And the error names "d" and "app/jolt.build" lines 3 and 5
