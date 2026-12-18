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
    Given there is no ".jolt/compdb/compile_commands.json" in the workspace folder, nor a ".jolt" directory
    When the user opens the folder
    Then the extension creates ".jolt/compdb" and "jolt generate compdb -o .jolt/compdb/compile_commands.json" runs in the workspace folder
    And the database is written at ".jolt/compdb/compile_commands.json", and no file is written at the workspace root

  @IDE-004-S02
  Scenario: The database reflects the last built task
    Given the user built "app@linux-amd64-gcc" with the build task of IDE-003
    When the user runs the command Jolt: Generate Compilation Database
    Then "jolt generate compdb app@linux-amd64-gcc" runs in the workspace folder

  @IDE-004-S10
  Scenario: Before any build, the database is the default task's
    Given no build task of IDE-003 has run in the workspace
    When the user runs the command Jolt: Generate Compilation Database
    Then "jolt generate compdb" runs with no request in the workspace folder

  @IDE-004-S03
  Scenario: Saving a recipe regenerates the database
    When the user saves "app/jolt.build" twice within 1 second
    Then 2 seconds after the second save "jolt generate compdb" runs once

  @IDE-004-S04
  Scenario: Building another task regenerates the database after the build
    Given the database was last generated for "app"
    When the build task "default" of IDE-003 ends with exit code 1
    Then "jolt generate compdb default" runs in the workspace folder
    And it didn't run while the build ran

  @IDE-004-S11
  Scenario: Building the same task again doesn't regenerate
    Given the database was last generated for "app"
    When the build task "app" of IDE-003 ends
    Then "jolt generate compdb" doesn't run

  @IDE-004-S05
  Scenario: Triggers during a generation start one more afterwards
    Given "jolt generate compdb" is running
    When the user saves "app/jolt.build" 3 times
    Then the running "jolt generate compdb" is not stopped
    And exactly one more "jolt generate compdb" runs after it ends

  @IDE-004-S06
  Scenario: A failed generation is shown in the status bar only
    Given "app/main.cpp" includes a header that a failing job generates
    When the generation runs and jolt generate compdb exits with code 1
    Then the status bar item says the compilation database failed and no other message is shown
    And clicking it shows jolt generate compdb's output
    And the earlier ".jolt/compdb/compile_commands.json" is unchanged

  @IDE-004-S07
  Scenario: Automatic generation can be turned off
    Given jolt.compdb.auto is false
    When the user saves "app/jolt.build"
    Then "jolt generate compdb" doesn't run

  @IDE-004-S08
  Scenario: C/C++ is offered the database once
    Given Microsoft's C/C++ extension is enabled and C_Cpp.default.compileCommands is not set
    When the first generation succeeds
    Then the extension asks whether C/C++ should use the compilation database
    And after the user answers Yes, the folder's workspace settings set C_Cpp.default.compileCommands to "${workspaceFolder}/.jolt/compdb/compile_commands.json"
    And after a later successful generation the question is not asked again

  @IDE-004-S09
  Scenario: clangd is offered the database once
    Given the clangd extension is enabled, Microsoft's C/C++ extension is not installed, and clangd.arguments is ["--background-index"]
    When the first generation succeeds
    Then the extension asks whether clangd should use the compilation database
    And after the user answers Yes, the folder's workspace settings set clangd.arguments to ["--background-index", "--compile-commands-dir=${workspaceFolder}/.jolt/compdb"]
    And after a later successful generation the question is not asked again

  @IDE-004-S12
  Scenario: A new, renamed or deleted file regenerates the database
    When the user creates "app/util.cpp", renames "app/old.cpp" to "app/new.cpp" and deletes "app/gone.cpp" within 1 second
    Then 2 seconds after the last of them "jolt generate compdb" runs once

  @IDE-004-S13
  Scenario: Files under .jolt and the database itself don't regenerate it
    When a build writes files under ".jolt/out" and jolt generate compdb replaces ".jolt/compdb/compile_commands.json"
    Then no further "jolt generate compdb" runs

  @IDE-004-S14
  Scenario: The database can be kept at the workspace root
    Given jolt.compdb.path is "compile_commands.json" and the clangd extension is enabled
    When the user runs the command Jolt: Generate Compilation Database
    Then "jolt generate compdb -o compile_commands.json" runs in the workspace folder
    And no clangd setting is changed and no question is asked

  @IDE-004-S15
  Scenario: A path outside the workspace folder isn't used
    Given jolt.compdb.path is "../compile_commands.json"
    When the user runs the command Jolt: Generate Compilation Database
    Then "jolt generate compdb" doesn't run
    And the status bar item says the compilation database failed, and its output names jolt.compdb.path and "../compile_commands.json"

  @IDE-004-S16
  Scenario: jolt generate compdb keeps the database it writes in .jolt/compdb
    Given ".jolt/compdb/compile_commands.json" and the files it names exist
    When "jolt generate compdb -o .jolt/compdb/compile_commands.json" succeeds
    Then the files under ".jolt/compdb/<config>/<task>/" are replaced, and ".jolt/compdb/compile_commands.json" is replaced all at once and is never missing

  @IDE-004-S17
  Scenario: A workspace set up for the root database is asked to move
    Given a compile_commands.json at the workspace root and C_Cpp.default.compileCommands set to "${workspaceFolder}/compile_commands.json" in the folder's workspace settings
    When the first generation at ".jolt/compdb/compile_commands.json" succeeds
    Then the extension asks whether C/C++ should use the database at its new path
    And after the user answers Yes, C_Cpp.default.compileCommands is "${workspaceFolder}/.jolt/compdb/compile_commands.json"
    And the compile_commands.json at the workspace root still exists

  @IDE-004-S18
  Scenario: After jolt clean, the database is generated again
    Given ".jolt/compdb/compile_commands.json" exists and the user runs "jolt clean"
    When the user saves "app/jolt.build"
    Then 2 seconds later "jolt generate compdb -o .jolt/compdb/compile_commands.json" runs, after the extension creates ".jolt/compdb"
