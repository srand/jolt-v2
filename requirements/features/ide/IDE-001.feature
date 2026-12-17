@IDE-001
Feature: Help developers write recipes in VS Code with a language server
  As a recipe author
  I want mistakes shown as I type, names completed and definitions one click away
  So that I write recipes quickly and need fewer build round trips

  Background:
    Given VS Code with the Jolt extension and a workspace whose jolt.workspace sets rules = "rules"
    And "lib/jolt.build" contains a task "lib" that uses rule.cxx.library with "# The network library." on the line above it

  @IDE-001-S01
  Scenario: Recipes are highlighted
    When the user opens "lib/jolt.build" with the language server not running
    Then keywords, strings, comments and placeholders such as ${out} are highlighted

  @IDE-001-S02
  Scenario: A syntax error is shown as you type
    When the user types "  cxx.sources = [\"a.cpp\"" on line 3 of "lib/jolt.build" without closing the list
    Then within 1 second the editor shows an error at line 3 of "lib/jolt.build"

  @IDE-001-S03
  Scenario: An evaluation error is shown as you type
    When the user types "  sorces = [\"a.cpp\"]" on line 4 of "lib/jolt.build"
    Then within 1 second the editor shows an error naming "sorces" at line 4

  @IDE-001-S04
  Scenario: Non-canonical formatting is shown and fixed
    Given line 3 of "lib/jolt.build" is "  cxx.sources=[\"a.cpp\"]"
    When the user formats the document
    Then line 3 reads "  cxx.sources = [\"a.cpp\"]", as jolt fmt writes it

  @IDE-001-S05
  Scenario: Names are completed
    When the user types "  use rule." in a task block
    Then the completions include "cxx.library" and "cxx.executable"

  @IDE-001-S06
  Scenario: Hover shows documentation
    Given "app/jolt.build" has requires = [lib]
    When the user hovers over "lib" in that requires list
    Then the hover shows "The network library." and "lib/jolt.build" line 2

  @IDE-001-S07
  Scenario: Go to definition
    When the user goes to the definition of "lib" in requires = [lib] of "app/jolt.build"
    Then the editor opens "lib/jolt.build" at the line of task lib

  @IDE-001-S08
  Scenario: Diagnostics never build
    Given a task with a job whose command would write a file
    When the server computes the diagnostics of its recipe
    Then no job runs, and .jolt and the local cache are unchanged

  @IDE-001-S09
  Scenario: Without Jolt installed, the extension says so
    Given no jolt is on PATH and jolt.path isn't set
    When the user opens "lib/jolt.build"
    Then the editor shows one error saying that Jolt must be installed, naming the jolt.path setting
    And the file is still highlighted

  @IDE-001-S10
  Scenario: Configuration names are completed after use config.
    Given jolt.workspace defines the configurations "linux-amd64-gcc" and "cortex-m4-gcc"
    When the user types "  use config." in a task block
    Then the completions are "linux-amd64-gcc" and "cortex-m4-gcc", and none of them is a configuration attribute

  @IDE-001-S11
  Scenario: The fields of a result are completed
    Given rule gen.pp provides sources and headers, and the task "t" has pp = use rule.gen.pp
    When the user types "  use rule.cxx.library { sources = pp." on a later line of "t"
    Then the completions are "sources" and "headers"

  @IDE-001-S12
  Scenario: Short param names and inherit are completed in a use block
    Given rule tidy.run declares the params sources and defines
    When the user types "    " at the start of a line inside "use rule.tidy.run { ... }"
    Then the completions include "sources", "defines" and "inherit"

  @IDE-001-S13
  Scenario: Family addresses are completed on the right side of a use block
    Given the task "net" uses rule.cxx.library, which declares sources and defines
    When the user types "    defines = cxx." inside "use rule.tidy.run { ... }" in "net"
    Then the completions include the addresses "cxx.sources" and "cxx.defines"

  @IDE-001-S14
  Scenario: Hover on a result shows its rule and fields
    Given rule gen.pp provides sources and headers, and the task "t" has pp = use rule.gen.pp
    When the user hovers over "pp" in "pp.sources"
    Then the hover names rule.gen.pp and the fields "sources" and "headers"

  @IDE-001-S15
  Scenario: Locals are completed where an expression may stand
    Given the task "lib" has the lines "  let version = \"1.2.3\"" and "  let gen: path = \"gen\"" before line 6
    When the user types "  cxx.defines = [\"V=${v" on line 6 of "lib/jolt.build"
    Then the completions include "version"

  @IDE-001-S16
  Scenario: Hover on a local shows its type and its let
    Given line 4 of "lib/jolt.build" is "  let gen: path = \"gen\"", in the task "lib"
    When the user hovers over "gen" in "${gen.name}" on line 6
    Then the hover shows the type path and "lib/jolt.build" line 4

  @IDE-001-S17
  Scenario: Go to the definition of a local
    Given line 4 of "lib/jolt.build" is "  let gen: path = \"gen\"", in the task "lib"
    When the user goes to the definition of "gen" in "${gen.name}" on line 6
    Then the editor shows "lib/jolt.build" at line 4

  @IDE-001-S18
  Scenario: Abstract tasks are completed as bases, not in requires
    Given "fw/jolt.build" defines the abstract task "fw.base" and the task "fw : fw.base"
    When the user types "  requires = [f" in the task "app"
    Then the completions include "fw" and not "fw.base"

  @IDE-001-S19
  Scenario: Family addresses are completed in an export block
    Given the task "net" uses rule.cxx.library, which declares sources and defines
    When the user types "    defines += cxx." inside "export headers { ... }" in "net"
    Then the completions include the addresses "cxx.sources" and "cxx.defines"

  @IDE-001-S20
  Scenario: A recipe of an included workspace is checked as part of the workspace that includes it
    Given jolt.workspace at the root includes "third_party/protobuf" with namespace "pb", and the root defines the task "zlib"
    And "third_party/protobuf/jolt.build" defines the task "protobuf" with requires = [zlib], and "third_party/protobuf" defines no "zlib"
    When the editor opens "third_party/protobuf/jolt.build"
    Then the server reports no diagnostic for "zlib"
    And go to definition on "zlib" leads to the root's task "zlib"
