@FILES-001
Feature: Assemble a directory tree with rule.tree
  As a recipe author
  I want to lay out a directory from workspace files, other tasks' artifacts and earlier results
  So that later rules, such as rule.archive and rule.oci.build, take it as one cached input

  Background:
    Given the task "app" uses rule.cxx.executable and its bin artifact has the program "app"
    And the workspace has "release/app.conf", "release/docs/README.md" and "release/docs/LICENSE"
    And "release/jolt.build" contains:
      """
      task app.release {
        requires = [app]
        use rule.tree {
          files = {
            "bin/app"      = app.bin.program
            "etc/app.conf" = "app.conf"
            "share/doc"    = "docs"
          }
        }
      }
      """

  @FILES-001-S01
  Scenario: A tree is assembled from a dependency's program, a workspace file and a workspace directory
    When the user runs "jolt build app.release"
    Then one tree job runs, after the job that links "app"
    And the tree artifact of "app.release" has dir "tree/" holding exactly "bin/app", "etc/app.conf", "share/doc/README.md" and "share/doc/LICENSE"
    And "tree/bin/app" is executable and has the content of the program of "app"

  @FILES-001-S02
  Scenario: An assigned tree is read as a result and publishes no tree artifact
    Given line 3 of "release/jolt.build" is "  t = use rule.tree {"
    And the task "app.release" also has the line "  use rule.archive { dir = t.dir }" after its use of rule.tree
    When the user runs "jolt build app.release"
    Then the archive job waits for the tree job and packs the tree of "t.dir"
    And "app.release" publishes the dist artifact and no tree artifact

  @FILES-001-S03
  Scenario: Only a change to a source builds the tree again
    Given "jolt build app.release" succeeded
    When the user edits "release/docs/README.md" and runs "jolt build app.release"
    Then the tree job runs again
    And after the user edits "release/notes.txt", which no entry names, and runs "jolt build app.release" again, the tree job is found in the cache

  @FILES-001-S04
  Scenario: Two workspace sources placed at the same path are an evaluation error
    Given line 6 of "release/jolt.build" is "            \"share/doc/README.md\" = \"app.conf\""
    When the user runs "jolt build app.release"
    Then the build fails before any job runs, with an evaluation error naming "app.release", the path "share/doc/README.md" and the keys "share/doc" and "share/doc/README.md"

  @FILES-001-S05
  Scenario: A conflict with a dependency's directory fails the tree job
    Given the task "sdk" exports the artifact download with dir holding "include/app.h"
    And "app.release" requires "sdk" and its files also map "include" = sdk.download.dir / "include" and "include/app.h" = "app.conf"
    When the user runs "jolt build app.release"
    Then the tree job fails with an error naming the path "include/app.h" and the keys "include" and "include/app.h"
    And "app.release" publishes no tree artifact

  @FILES-001-S06
  Scenario: A source outside the workspace is an evaluation error
    Given line 6 of "release/jolt.build" is "            \"etc/passwd\" = \"/etc/passwd\""
    When the user runs "jolt build app.release"
    Then the build fails with an evaluation error naming "app.release", the key "etc/passwd", the source "/etc/passwd" and "release/jolt.build" line 6

  @FILES-001-S07
  Scenario Outline: A destination that isn't a relative path in the tree is an evaluation error
    Given line 6 of "release/jolt.build" is "            \"<key>\" = \"app.conf\""
    When the user runs "jolt build app.release"
    Then the build fails with an evaluation error naming "app.release", the key "<key>" and "release/jolt.build" line 6

    Examples:
      | key          |
      | /etc/app     |
      | ../app.conf  |
      | etc//app     |
      |              |

  @FILES-001-S08
  Scenario: Symbolic links are kept as links, and a link leading outside the tree fails
    Given "release/docs/COPYING" is a symbolic link to "LICENSE"
    When the user runs "jolt build app.release"
    Then "tree/share/doc/COPYING" in the tree artifact is a symbolic link with target "LICENSE"
    And after "release/docs/COPYING" is changed to a link to "../app.conf", the tree job fails with an error naming "share/doc/COPYING" and the target "../app.conf"

  @FILES-001-S09
  Scenario: A tree of workspace files has the same fingerprint in every configuration
    Given the task "docs.tree" uses rule.tree with files = { "doc" = "docs" } only
    When the user runs "jolt build docs.tree@linux-amd64-gcc docs.tree@linux-arm64-gcc"
    Then both instances' tree jobs have the same fingerprint and the tree is built once

  @FILES-001-S10
  Scenario: A workspace source that doesn't exist is an evaluation error
    Given line 6 of "release/jolt.build" is "            \"etc/extra.conf\" = \"extra.conf\"" and "release/extra.conf" doesn't exist
    When the user runs "jolt build app.release"
    Then the build fails with an evaluation error naming "app.release", the key "etc/extra.conf", the source "extra.conf" and "release/jolt.build" line 6

  @FILES-001-S11
  Scenario: Two unassigned uses of rule.tree are an evaluation error
    Given "app.release" also has a second unassigned use line, "  use rule.tree { files = { \"doc\" = \"docs\" } }", after its first one
    When the user runs "jolt build app.release"
    Then the build fails with an evaluation error naming "app.release" and the locations of both use lines of rule.tree in "release/jolt.build"

  @FILES-001-S12
  Scenario: Empty directories of a workspace directory aren't placed
    Given "release/docs/drafts" is an empty directory
    When the user runs "jolt build app.release"
    Then the tree artifact of "app.release" has no "share/doc/drafts"
