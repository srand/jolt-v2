@IDE-003
Feature: Build a task or a typed build request from VS Code's Run Build Task
  As a developer editing sources in a Jolt workspace
  I want Ctrl+Shift+B to offer the workspace's tasks and take a build request
  So that I build without a tasks.json and without leaving the editor

  Background:
    Given VS Code with the Jolt extension and a workspace folder whose recipes define the tasks "app" and "lib"
    And "lib" has the parameter "debug: bool = false"
    And jolt.workspace defines the configuration "linux-amd64-gcc"

  @IDE-003-S01
  Scenario: Run Build Task offers the workspace's tasks
    When the user runs Run Build Task
    Then it offers the tasks "app", "lib" and "Build request…" of type jolt

  @IDE-003-S02
  Scenario: A new task is offered without reloading
    Given the user adds a task "tool" to a recipe and saves it
    When the user runs Run Build Task
    Then it offers the task "tool"

  @IDE-003-S03
  Scenario: Picking a task builds it
    When the user picks the task "lib"
    Then "jolt build lib" runs in a terminal with the workspace folder as its working directory

  @IDE-003-S04
  Scenario: Build request completes parameters and configurations
    When the user picks "Build request…" and types "lib:"
    Then the input offers "lib:debug=" with the description "bool = false"
    And after choosing it and typing "true@", the input offers "lib:debug=true@linux-amd64-gcc"

  @IDE-003-S05
  Scenario: A typed request is built and offered again
    Given the user picked "Build request…" and typed "lib:debug=true@linux-amd64-gcc"
    When the user chooses the typed request
    Then "jolt build lib:debug=true@linux-amd64-gcc" runs in a terminal
    And the next Run Build Task offers the task "lib:debug=true@linux-amd64-gcc"

  @IDE-003-S06
  Scenario: A request from tasks.json is built
    Given .vscode/tasks.json has a task {"type": "jolt", "request": "lib@linux-amd64-gcc"} as the default build task
    When the user presses Ctrl+Shift+B
    Then "jolt build lib@linux-amd64-gcc" runs without the picker

  @IDE-003-S07
  Scenario: A compiler error appears in the Problems panel
    Given "lib/a.cpp" has an error on line 3, column 5
    When the user builds "lib"
    Then the Problems panel shows the error at "lib/a.cpp", line 3, column 5

  @IDE-003-S08
  Scenario: A recipe error offers no task names and no message
    Given "lib/jolt.build" has a syntax error
    When the user runs Run Build Task
    Then it offers "Build request…" and no task named "app" or "lib", and no message is shown
