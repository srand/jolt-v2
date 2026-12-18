@DSL-037
Feature: Lay out a named artifact's files with place statements in its export block
  As a rule or task author
  I want to decide where each file of an artifact appears
  So that artifacts land where users expect them without rule-specific placement in Jolt

  @DSL-037-S01
  Scenario: A directory's contents at the artifact's root
    Given task "site" uses rule.mkdocs, whose job writes html/index.html, and its export block holds place outputs("html/")[0] at "." from outputs("html/")[0]
    When the user runs "jolt build site@linux-amd64-gcc"
    Then ".jolt/out/linux-amd64-gcc/site/html/index.html" exists and ".jolt/out/linux-amd64-gcc/site/html/html" doesn't

  @DSL-037-S02
  Scenario: Files placed into a subdirectory keep their relative paths
    Given task "gen" has a job that writes include/a/b.h and include/c.h, and its export headers block holds place outputs("include/")[0] at "inc/"
    When the user runs "jolt build gen"
    Then the headers artifact holds inc/include/a/b.h and inc/include/c.h

  @DSL-037-S03
  Scenario: flatten drops the directories
    Given the task of S02 with place outputs("include/")[0] at "inc/" flatten
    When the user runs "jolt build gen"
    Then the headers artifact holds inc/c.h and no inc/a/b.h, because flatten takes only the files directly in include/

  @DSL-037-S04
  Scenario: A single file is renamed
    Given task "app" whose link writes "app" and whose export bin block holds place exports.bin.program at "bin/tool"
    When the user runs "jolt build app"
    Then the bin artifact holds bin/tool and a dependent task's deps.bin.program is that bin/tool

  @DSL-037-S05
  Scenario: A dependency sees the layout in its sandbox
    Given task "user" requires "site" and runs a job that lists ${deps}/site/html
    When the user runs "jolt build user"
    Then the job lists index.html at /jolt/deps/linux-amd64-gcc/site/html/index.html

  @DSL-037-S06
  Scenario: Changing a place statement places the cached files anew
    Given "jolt build site" succeeded
    And the place statement's dest was changed to "www/"
    When the user runs "jolt build site"
    Then the mkdocs job doesn't run and ".jolt/out/linux-amd64-gcc/site/html/www/index.html" exists

  @DSL-037-S07
  Scenario: Two files at one place are an evaluation error
    Given an export block holding place outputs("a/x.h")[0] at "inc/" flatten and place outputs("b/x.h")[0] at "inc/" flatten
    When the user runs "jolt build gen"
    Then evaluation fails with an error naming inc/x.h, both sources and the export block's location
