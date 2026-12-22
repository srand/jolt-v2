@DOCS-003
Feature: The tutorial builds one example workspace page by page
  As a recipe author who is new to Jolt
  I want every tutorial page to add its features to the workspace I built on the pages before
  So that I can follow along and see each feature at work in a build I know

  Background:
    Given the tutorial is the page "Getting started" followed by the pages of the section "Language tutorial"
    And "Getting started" creates a workspace with the tasks "greet", a library, and "hello", a program that requires it

  @DOCS-003-S01
  Scenario: A page continues the workspace of the page before it
    Given a reader has the workspace as the page "Files and syntax" leaves it
    When the reader makes every change the page "Types and values" shows
    Then the workspace has the same files with the same contents as "examples/tutorial/types/"
    And "jolt build" succeeds in it

  @DOCS-003-S02
  Scenario: A feature is introduced by using it in the example
    When a reader reads the page "Presets"
    Then the page starts by saying what it adds to the example
    And a preset is defined and used by the tasks "greet" and "hello" in recipes the page shows with their paths
    And the page gives a command to run on the example and what it prints

  @DOCS-003-S03
  Scenario: The commands of a page print what the page shows
    Given the workspace "examples/tutorial/tasks/"
    When each command the page "Tasks, parameters and dependencies" tells the reader to run is run in it
    Then each prints the output the page shows, apart from durations, fingerprints, absolute paths and the order of concurrent jobs' lines

  @DOCS-003-S04
  Scenario: A reader starts in the middle of the tutorial
    When a reader opens the page "Task inheritance" without having followed the earlier pages
    Then the page links to the directory of the workspace it starts from and to "examples/tutorial/inheritance/"
    And the page uses no file, task or setting that isn't in the directory it starts from or shown on the page

  @DOCS-003-S05
  Scenario: Recipe text outside the example is marked
    Given a page shows a recipe with a mistake and the error Jolt reports for it
    When a reader reads the page
    Then the page says that the recipe isn't part of the workspace, or to undo the change
    And the example's own recipes on that page use the feature the page is about

  @DOCS-003-S06
  Scenario: A block that differs from the example fails the check
    Given the page "Presets" shows "greet/jolt.build" with a line that "examples/tutorial/presets/greet/jolt.build" doesn't have
    When the BUILD gate runs
    Then it fails with an error naming "docs/language/presets.md", the line of the block and "greet/jolt.build"

  @DOCS-003-S07
  Scenario: A page's workspace that doesn't build fails the check
    Given "examples/tutorial/switch/hello/jolt.build" requires a task that doesn't exist
    When the BUILD gate runs
    Then it fails with an error naming "examples/tutorial/switch/" and Jolt's error for the missing task
