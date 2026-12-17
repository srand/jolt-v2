@IDE-004
Feature: Keep the compilation database current from VS Code and let the C/C++ extension use it
  As a developer editing C++ sources in a Jolt workspace
  I want the compilation database generated and used without my doing it
  So that headers of dependencies, such as an included workspace's, resolve in the editor

  Background:
    Given VS Code with the Jolt extension and a workspace folder at the root of a Jolt workspace
    And the workspace's recipes define the tasks "default" and "app"
    And "app" requires "gopp", a task of the included workspace "third_party/go++"

  @IDE-004-S01
  Scenario: Opening a folder without a database generates one
    Given the workspace root has no compile_commands.json
    When the user opens the folder
    Then "jolt compdb" runs in the workspace folder
    And compile_commands.json is written at the workspace root

  @IDE-004-S02
  Scenario: The database reflects the last built task
    Given the user built "app@linux-amd64-gcc" with the build task of IDE-003
    When the user runs the command Jolt: Generate Compilation Database
    Then "jolt compdb app@linux-amd64-gcc" runs in the workspace folder

  @IDE-004-S10
  Scenario: Before any build, the database is the default task's
    Given no build task of IDE-003 has run in the workspace
    When the user runs the command Jolt: Generate Compilation Database
    Then "jolt compdb" runs with no request in the workspace folder

  @IDE-004-S03
  Scenario: Saving a recipe regenerates the database
    When the user saves "app/jolt.build" twice within 1 second
    Then 2 seconds after the second save "jolt compdb" runs once

  @IDE-004-S04
  Scenario: Building another task regenerates the database after the build
    Given the database was last generated for "app"
    When the build task "default" of IDE-003 ends with exit code 1
    Then "jolt compdb default" runs in the workspace folder
    And it didn't run while the build ran

  @IDE-004-S11
  Scenario: Building the same task again doesn't regenerate
    Given the database was last generated for "app"
    When the build task "app" of IDE-003 ends
    Then "jolt compdb" doesn't run

  @IDE-004-S05
  Scenario: Triggers during a generation start one more afterwards
    Given "jolt compdb" is running
    When the user saves "app/jolt.build" 3 times
    Then the running "jolt compdb" is not stopped
    And exactly one more "jolt compdb" runs after it ends

  @IDE-004-S06
  Scenario: A failed generation is shown in the status bar only
    Given "app/main.cpp" includes a header that a failing job generates
    When the generation runs and jolt compdb exits with code 1
    Then the status bar item says the compilation database failed and no other message is shown
    And clicking it shows jolt compdb's output
    And the earlier compile_commands.json is unchanged

  @IDE-004-S07
  Scenario: Automatic generation can be turned off
    Given jolt.compdb.auto is false
    When the user saves "app/jolt.build"
    Then "jolt compdb" doesn't run

  @IDE-004-S08
  Scenario: C/C++ is offered the database once
    Given Microsoft's C/C++ extension is enabled and C_Cpp.default.compileCommands is not set
    When the first generation succeeds
    Then the extension asks whether C/C++ should use the compilation database
    And after the user answers Yes, the folder's workspace settings set C_Cpp.default.compileCommands to "${workspaceFolder}/compile_commands.json"
    And after a later successful generation the question is not asked again

  @IDE-004-S09
  Scenario: With clangd nothing is configured
    Given the clangd extension is enabled and Microsoft's C/C++ extension is not installed
    When a generation succeeds
    Then no setting is changed and no question is asked

  @IDE-004-S12
  Scenario: A new, renamed or deleted file regenerates the database
    When the user creates "app/util.cpp", renames "app/old.cpp" to "app/new.cpp" and deletes "app/gone.cpp" within 1 second
    Then 2 seconds after the last of them "jolt compdb" runs once

  @IDE-004-S13
  Scenario: Files under .jolt and the database itself don't regenerate it
    When a build writes files under ".jolt/out" and jolt compdb replaces compile_commands.json
    Then no further "jolt compdb" runs
