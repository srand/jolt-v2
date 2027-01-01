@DOCS-004
Feature: The documentation shows how to use packages from joltpkgs
  As a recipe author whose program needs third-party libraries
  I want Jolt's documentation to show me how to take them from joltpkgs
  So that I don't have to write and maintain recipes for them

  Background:
    Given a Linux amd64 machine with gcc, cmake, ninja, network access and the Jolt release the page names
    And the page's example is a C++ program "app" that requires "fmt"

  @DOCS-004-S01
  Scenario: The example works as it is written
    Given an empty directory and an empty cache
    When the reader creates the files the page shows, without changing them, and runs the page's commands
    Then "jolt build app" succeeds
    And the program prints what the page shows

  @DOCS-004-S02
  Scenario: A reader looking for a library finds the page
    Given a reader is on the page "System libraries"
    When the reader looks for a way to use zlib without installing it on the machine
    Then the page links to the page about joltpkgs
    And that page says when to use a package and when to use a system library

  @DOCS-004-S03
  Scenario: Moving to another revision
    Given the example's workspace and the commit of another joltpkgs revision
    When the reader follows the page's steps for another revision
    Then "jolt.workspace" has the URL and the SHA-256 of that revision's archive
    And "jolt build app" builds the program with the packages of that revision

  @DOCS-004-S04
  Scenario: A missing host program
    Given the example's workspace, an empty cache, and no cmake on PATH
    When the reader runs "jolt build app"
    Then the build fails with the error the page shows for a missing host program, naming "cmake"
    And the page says how to provide the program

  @DOCS-004-S05
  Scenario: A task with the name of a package
    Given the example's workspace also has a task "fmt" of the reader's own
    When the reader gives joltpkgs the namespace "pkgs" and requires "pkgs.fmt", as the page shows
    Then "jolt build app" builds the program with the fmt of joltpkgs
    And "fmt" is still the reader's task

  @DOCS-004-S06
  Scenario: The shared form of a library
    Given the example's workspace
    When the reader changes the requirement to the shared form of fmt, as the page shows
    Then "jolt build app" succeeds and the program runs with fmt's shared library

  @DOCS-004-S07
  Scenario: Looking up what a package needs
    When a reader of the page wants to know whether joltpkgs has "libpng" and which programs its build runs
    Then the page links to the lists in joltpkgs' README.md
    And the page has no such lists of its own
