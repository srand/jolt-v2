@DSL-012
Feature: Set values for specific source files
  As a recipe author
  I want to add macros or flags to one source file
  So that a special file builds differently without affecting the rest of the task

  Background:
    Given "net/src" contains "a.cpp", "fast_path.cpp", "legacy/old.cpp" and "legacy/older.cpp"
    And "net/jolt.build" contains:
      """
      task net {
        use rule.cxx.library
        cxx.sources = glob("src/**/*.cpp")
        cxx.defines = ["NET_STATIC"]

        file "src/fast_path.cpp" {
          cxx.defines += ["NET_FAST"]
          cxx.flags   += ["-O3"]
        }
        file "src/legacy/*.cpp" { cxx.defines += ["LEGACY_API"] }
      }
      """

  @DSL-012-S01
  Scenario: Only the named file gets the extra values
    When the task "net" is evaluated
    Then the compile job for "net/src/fast_path.cpp" has defines ["NET_STATIC", "NET_FAST"] and flags containing "-O3"
    And the compile job for "net/src/a.cpp" has defines ["NET_STATIC"]

  @DSL-012-S02
  Scenario: A glob pattern applies to every matching file
    When the task "net" is evaluated
    Then the compile jobs for "net/src/legacy/old.cpp" and "net/src/legacy/older.cpp" have defines ["NET_STATIC", "LEGACY_API"]

  @DSL-012-S03
  Scenario: A per-file change only changes that file's fingerprint
    Given the build of "net" has succeeded
    When "NET_FAST" is changed to "NET_FASTER" in the file block for "src/fast_path.cpp"
    Then the fingerprint of the compile job for "net/src/fast_path.cpp" changes
    And the fingerprint of the compile job for "net/src/a.cpp" is unchanged

  @DSL-012-S04
  Scenario: Several matching blocks apply in written order
    Given "net/jolt.build" also contains file "src/legacy/old.cpp" { cxx.defines = ["ONLY_OLD"] } after the legacy block
    When the task "net" is evaluated
    Then the compile job for "net/src/legacy/old.cpp" has defines ["ONLY_OLD"]

  @DSL-012-S05
  Scenario: A pattern that matches no source is an error
    Given line 8 of "net/jolt.build" is "  file \"src/fastpath.cpp\" { cxx.defines += [\"X\"] }"
    When the user runs "jolt build net"
    Then the build fails
    And the error names the pattern "src/fastpath.cpp" and "net/jolt.build" line 8

  @DSL-012-S06
  Scenario: Only per_file params can be set per file
    Given rule.cxx.library declares the param ldflags without per_file
    And "net/jolt.build" contains file "src/a.cpp" { cxx.ldflags += ["-s"] } on line 9
    When the user runs "jolt build net"
    Then the build fails
    And the error names "cxx.ldflags", says it can't vary per file, and names "net/jolt.build" line 9

  @DSL-012-S07
  Scenario: Generated files received through a result can be matched
    Given the task "api" has msgs = use rule.pb { protos = ["proto/a.proto"] }, where rule.pb has the line provide sources += outputs(".pb.cc")
    And then has use rule.cxx.library { sources = msgs.sources }
    And "api/jolt.build" contains file "*.pb.cc" { cxx.flags += ["-Wno-unused"] }
    When the task "api" is evaluated
    Then the compile job for the generated "a.pb.cc" has flags containing "-Wno-unused"

  @DSL-012-S08
  Scenario: A component's file block reaches its generated tasks
    Given a component "net" using class.cxx_component and class.clang_tidy, with sources glob("src/*.cpp")
    And the task "net.tidy" that class.clang_tidy generates has use rule.tidy.run with the lines sources = cxx.sources and defines = cxx.defines in its block, and rule.tidy.run declares defines per_file
    And the component contains file "src/fast_path.cpp" { cxx.defines += ["NET_FAST"] }
    When the workspace is evaluated
    Then the jobs for "net/src/fast_path.cpp" in both "net" and "net.tidy" have "NET_FAST" in their defines

  @DSL-012-S09
  Scenario: A component's file block that matches nothing is an error
    Given the component "net" contains file "src/fastpath.cpp" { cxx.defines += ["X"] } on line 4 of "net/jolt.build"
    And no task the component generates has a source matching "src/fastpath.cpp"
    When the workspace is evaluated
    Then evaluation fails with an error naming the pattern "src/fastpath.cpp" and "net/jolt.build" line 4

  @DSL-012-S10
  Scenario: A short name in a file block is an error
    Given line 9 of "net/jolt.build" is "  file \"src/a.cpp\" { defines += [\"X\"] }"
    When the user runs "jolt build net"
    Then the build fails
    And the error names "defines" and "net/jolt.build" line 9

  @DSL-012-S11
  Scenario: A per-file value reaches a rule of another family that reads it in its use block
    Given rule.tidy.run declares param sources: list<path> and param defines: list<string> = [] per_file
    And the task "net" also has a use rule.tidy.run block with the lines sources = cxx.sources and defines = cxx.defines
    When the task "net" is evaluated
    Then the rule.tidy.run job for "net/src/fast_path.cpp" receives defines ["NET_STATIC", "NET_FAST"]
    And the rule.tidy.run job for "net/src/a.cpp" receives defines ["NET_STATIC"]

  @DSL-012-S12
  Scenario: A use block's inherit none keeps file-block values out
    Given the task "net" has the sources "a.cpp" and "b.cpp", use rule.cxx.library { inherit none } and a file block "a.cpp" with cxx.defines += ["X"]
    When the task "net" is evaluated
    Then the compile of "a.cpp" receives defines []

  @DSL-012-S13
  Scenario: A use block's = replaces file-block values
    Given the task "net" has the sources "a.cpp" and "b.cpp", use rule.cxx.library { defines = ["Z"] } and a file block "a.cpp" with cxx.defines += ["X"]
    When the task "net" is evaluated
    Then the compiles of "a.cpp" and "b.cpp" each receive defines ["Z"]

  @DSL-012-S14
  Scenario: A use block's += builds on file-block values
    Given the task "net" has the sources "a.cpp" and "b.cpp", use rule.cxx.library { defines += ["Z"] } and a file block "a.cpp" with cxx.defines += ["X"]
    When the task "net" is evaluated
    Then the compile of "a.cpp" receives defines ["X", "Z"] and the compile of "b.cpp" receives defines ["Z"]

  @DSL-012-S15
  Scenario: An inherited file block's pattern matches the derived task's sources
    Given "a/jolt.build" holds an abstract task "base" with use rule.cxx.executable and a file block "src/x.cpp" with cxx.incpaths += ["include"]
    And "b/jolt.build" holds a task "d" : base with cxx.sources = ["src/x.cpp"]
    When the task "d" is evaluated
    Then the compile of "b/src/x.cpp" receives the include path "a/include"
