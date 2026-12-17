@DSL-009
Feature: Export named artifacts and read dependencies' artifacts
  As a developer
  I want my compiles to wait only for the headers they need
  So that dependent tasks build in parallel

  Background:
    Given the task "lib" uses rule.cxx.library and has export headers { incpaths = ["include"] }
    And the task "app" uses rule.cxx.executable and has requires = [lib]

  @DSL-009-S01
  Scenario: A consumer sees a dependency's exported fields
    When the task "app" is evaluated
    Then deps.headers.incpaths for "app" contains "lib/include"

  @DSL-009-S02
  Scenario: Compiles wait for headers, not for the archive
    Given no artifact of "lib" is cached
    When the user runs "jolt build app"
    Then a compile job of "app" starts before the archive job of "lib" has finished

  @DSL-009-S03
  Scenario: Headers are transitive
    Given the task "lib" has requires = [base]
    And the task "base" exports headers with incpaths ["include"]
    When the task "app" is evaluated
    Then deps.headers.incpaths for "app" contains "base/include"

  @DSL-009-S04
  Scenario: A private dependency is not passed up
    Given the task "lib" has requires = [private zlib]
    When the task "app" is evaluated
    Then deps.headers.incpaths for "app" doesn't contain any path of "zlib"

  @DSL-009-S05
  Scenario: A task's export values take the type the rule declares
    Given a rule with export headers { incpaths: list<path> = [] }
    And the task "lib" uses it and has export headers { incpaths = ["include"] }
    When the task "lib" is evaluated
    Then the incpaths of its headers artifact are the path "lib/include"

  @DSL-009-S06
  Scenario: A rule reads its own task's artifact
    Given the task "lib" has export headers { incpaths = ["include"] }
    When rule.cxx.library compiles "lib/src/a.cpp"
    Then the compile gets the include path "lib/include"

  @DSL-009-S07
  Scenario: A task reads one dependency's artifact by the dependency's name
    Given the tasks "protobuf_src" and "abseil_src" use rule.http.get, whose download artifacts have dir "tree/"
    And the task "protobuf" has requires = [protobuf_src, abseil_src] and srcdir = protobuf_src.download.dir
    When the task "protobuf" is evaluated
    Then srcdir for "protobuf" is the path "tree/" of the download artifact of "protobuf_src", not a list
    And it isn't the path of "abseil_src"

  @DSL-009-S08
  Scenario: A dotted dependency name is resolved by the longest match
    Given the tasks "jolt" and "jolt.lib" both export headers
    And the task "app" has requires = [jolt, jolt.lib] and reads jolt.lib.headers.incpaths
    When the task "app" is evaluated
    Then the value is the incpaths of the headers of "jolt.lib"

  @DSL-009-S09
  Scenario: Reading a task that isn't a direct dependency is an error
    Given the task "app" has requires = [lib] and reads base.headers.incpaths, and the task "base" exists
    When the task "app" is evaluated
    Then evaluation fails with an error naming "base", saying it isn't in requires, and naming the location of the read

  @DSL-009-S10
  Scenario: A dependency without the artifact read is an error
    Given the task "app" has requires = [lib] and reads lib.download.dir
    When the task "app" is evaluated
    Then evaluation fails with an error naming "lib", the artifact "download", the artifacts "headers" and "archive" that "lib" has, and the location of the read

  @DSL-009-S11
  Scenario: A dependency named like a param of the task's rules is an error
    Given a task "cmake.srcdir" exists
    And the task "zlib" uses rule.cmake and has requires = [cmake.srcdir]
    When the task "zlib" is evaluated
    Then evaluation fails with an error naming the dependency "cmake.srcdir", the param srcdir of rule.cmake, whose task-scope address is "cmake.srcdir", and the location of the requires entry

  @DSL-009-S12
  Scenario: An export block reads a result
    Given rule.gen.proto has the line provide incpaths += outputs("gen/")
    And the task "proto" has p = use rule.gen.proto { protos = ["a.proto"] } and then use rule.cxx.library
    And has export headers { incpaths += p.incpaths }
    And the task "app" uses rule.cxx.executable and has requires = [proto]
    When the task "app" is evaluated
    Then deps.headers.incpaths for "app" contains the "gen/" directory of the rule.gen.proto job of "proto"

  @DSL-009-S13
  Scenario: An export block reading a result of a later use line is an error
    Given line 2 of "proto/jolt.build" is "  use rule.cxx.library"
    And line 3 is "  p = use rule.gen.proto { protos = [\"a.proto\"] }"
    And line 4 is "  export headers { incpaths += p.incpaths }"
    When the task "proto" is evaluated
    Then evaluation fails with an error naming the result "p", the export block on "proto/jolt.build" line 4 and the use line on line 3

  @DSL-009-S14
  Scenario: An export block reads a task-scope value
    Given the task "lib" also has cxx.defines = ["LIB_STATIC"] and export headers { defines += cxx.defines }
    When the task "app" is evaluated
    Then deps.headers.defines for "app" contains "LIB_STATIC"

  @DSL-009-S15
  Scenario: An export block reads the task's whole value, wherever its assignments are
    Given "net/jolt.build" contains:
      """
      task net {
        export headers { defines += cxx.defines }
        use rule.cxx.library
        cxx.defines  = ["A"]
        cxx.defines += ["B"]
      }
      """
    When the task "net" is evaluated
    Then the headers artifact of "net" has the defines ["A", "B"]

  @DSL-009-S16
  Scenario: An export block reads the task's own value, not what a rule provided
    Given "build/rules/gen.rules" has rule gen.defs, which declares param defines: list<string> = [] and has the line provide defines += ["GEN"]
    And "net/jolt.build" contains:
      """
      task net {
        use rule.gen.defs
        use rule.cxx.library
        gen.defines = ["OWN"]
        export headers { defines += gen.defines }
      }
      """
    When the task "net" is evaluated
    Then the headers artifact of "net" has the defines ["OWN"]

  @DSL-009-S17
  Scenario: An export block reading a task-scope address nothing declares is an error
    Given line 3 of "lib/jolt.build" is "  export headers { defines += cxx.defins }"
    And the task "lib" doesn't set cxx.defins
    When the task "lib" is evaluated
    Then evaluation fails with an error naming "cxx.defins" and "lib/jolt.build" line 3

  @DSL-009-S18
  Scenario: A bare read of an address the task doesn't set adds nothing
    Given the task "lib" sets no cxx.defines and has export headers { defines += cxx.defines }
    When the task "app" is evaluated
    Then deps.headers.defines for "app" is []

  @DSL-009-S19
  Scenario: An address the task doesn't set reads as its param's default inside an expression
    Given the task "lib" sets no cxx.defines, and rule.cxx.library's param defines defaults to []
    And the task "lib" has export headers { defines = cxx.defines + ["LIB"] }
    When the task "app" is evaluated
    Then deps.headers.defines for "app" is ["LIB"]

  @DSL-009-S20
  Scenario: An export block reading an address that only file blocks assign is an error
    Given line 3 of "lib/jolt.build" is "  export headers { flags += tidy.checks }"
    And the task "lib" assigns tidy.checks only in a file block "src/a.cpp", and no rule it uses declares tidy.checks
    When the task "lib" is evaluated
    Then evaluation fails with an error naming "tidy.checks" and "lib/jolt.build" line 3
