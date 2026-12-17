@DSL-024
Feature: Include a downloaded workspace of recipes, pinned by URL and hash
  As a recipe author
  I want to load a pinned archive of package recipes
  So that my tasks can require packages such as zlib without copying their recipes

  Background:
    Given "https://example.com/pkgs/rev1.tar.gz" serves an archive whose one top-level directory "pkgs-rev1" holds a jolt.workspace and a jolt.build with task zlib
    And line 3 of "jolt.workspace" is "  include = [{ url = \"https://example.com/pkgs/rev1.tar.gz\", sha256 = \"9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08\" }]", the archive's SHA-256
    And the task "app" has requires = [zlib]

  @DSL-024-S01
  Scenario: A task requires a task of a remote include
    When the user runs "jolt build app"
    Then the archive is fetched once, zlib is built from its recipe, and then app

  @DSL-024-S02
  Scenario: A cached archive is used without network access
    Given "jolt build app" has run once
    And the machine has no network access
    When the user runs "jolt build app"
    Then the build succeeds and nothing is fetched

  @DSL-024-S03
  Scenario: An archive whose hash differs is an error
    Given the server now serves different bytes for "https://example.com/pkgs/rev1.tar.gz"
    And the local cache doesn't hold the archive
    When the user runs "jolt build app"
    Then the build fails before any job runs, with an error naming the url, the expected sha256 and the actual one

  @DSL-024-S04
  Scenario: A url that isn't https is an error
    Given line 3 of "jolt.workspace" names the url "http://example.com/pkgs/rev1.tar.gz"
    When the user runs "jolt build app"
    Then the build fails before any job runs, with an error naming "jolt.workspace" line 3

  @DSL-024-S05
  Scenario: A workspace task replaces a remote include's task of the same name
    Given the workspace root's "zlib/jolt.build" also defines task zlib
    And the archive's task curl has requires = [zlib]
    When the user runs "jolt build curl"
    Then curl is built against the workspace root's zlib
    And a note names both definitions of zlib

  @DSL-024-S06
  Scenario: An archive entry that leaves the tree is an error
    Given the archive holds the entry "../../etc/evil"
    And the local cache doesn't hold the archive
    When the user runs "jolt build app"
    Then the build fails before any job runs, with an error naming the url and the entry "../../etc/evil"

  @DSL-024-S07
  Scenario: A new archive rebuilds only what changed
    Given "jolt build app" has run with archive rev1
    And archive rev2 differs from rev1 only in the recipe of a task "curl" that app doesn't require
    When the include entry is changed to rev2's url and sha256 and the user runs "jolt build app"
    Then zlib and app are found in the cache and not built again

  @DSL-024-S08
  Scenario: A remote include may be an xz-compressed tar archive
    Given "https://example.com/pkgs/rev1.tar.xz" serves the same recipes as an xz-compressed tar archive
    And the include entry names that url and its sha256
    When the user runs "jolt build app"
    Then zlib is built from the archive's recipe, and then app

  @DSL-024-S09
  Scenario: A remote include that can't be loaded exits with code 2
    Given jolt.workspace has a remote include whose sha256 differs from the archive's
    When the user runs "jolt build"
    Then the command exits with exit code 2 and no job runs
