@DSL-039
Feature: Lay out files through a rule param of type layout
  As a recipe author
  I want to place files with / and as in rule.tree's files and in my own rules' layout params
  So that a tree takes a dependency's files without one entry per file

  Background:
    Given a task "tool" that uses rule.cxx.executable and requires a task "core" that uses rule.cxx.library with cxx.shared = true

  @DSL-039-S01
  Scenario: A tree places a dependency's shared libraries under lib
    Given a task "pkg" that requires "tool" and uses rule.tree with files = "lib" / tool.lib.files + tool.bin.program as "bin/tool"
    When the user runs "jolt build pkg@linux-amd64-gcc"
    Then the tree of "pkg" holds "bin/tool" and "lib/libcore.so"

  @DSL-039-S02
  Scenario: A plain path in a layout is placed at its name at the root
    Given the workspace has a file "README.md" and a task "pkg" that uses rule.tree with files = ["README.md"] + "docs" / glob("docs/*.md")
    When the user runs "jolt build pkg"
    Then the tree of "pkg" holds "README.md" and each docs/*.md file under "docs/"

  @DSL-039-S03
  Scenario: A placement in a param that doesn't place files is an error
    Given a task "app" that uses rule.cxx.executable with cxx.sources = "gen" / glob("src/*.c")
    When the user runs "jolt build app"
    Then the build fails before any job runs with an error naming "cxx.sources", its location and that it doesn't place files

  @DSL-039-S04
  Scenario: A workspace rule reads each element's place
    Given a rule "pack" with param files: layout = [] whose job writes one line "<place> <path>" per element of files
    And a task "p" that uses pack with files = "share" / glob("data/*.txt")
    When the user runs "jolt build p" with data/a.txt in the workspace
    Then the job's line for data/a.txt starts with "share/a.txt"

  @DSL-039-S05
  Scenario: A dependency's directory is placed with its files below the dir
    Given a task "site" whose job writes "html/index.html" and exports html = outputs("html/")
    And a task "pkg" that requires "site" and uses rule.tree with files = "www" / site.html.files
    When the user runs "jolt build pkg"
    Then the tree of "pkg" holds "www/html/index.html"

  @DSL-039-S06
  Scenario: as with more than one file in a layout is an error
    Given a task "pkg" that uses rule.tree with files = glob("docs/*.md") as "doc.md" and two files match
    When the user runs "jolt build pkg"
    Then the build fails before any job runs with an error naming the location and that as takes one file or directory, not 2

  @DSL-039-S07
  Scenario: Two elements at the same place are an error
    Given a task "pkg" that uses rule.tree with files = "x" as "a" + "y" as "a"
    When the user runs "jolt build pkg"
    Then the build fails before any job runs with an error naming the place "a" and both sources
