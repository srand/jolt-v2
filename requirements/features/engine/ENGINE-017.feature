@ENGINE-017
Feature: Build the requested tasks again each time one of their inputs changes, until the user stops jolt monitor
  As a developer editing sources
  I want the requested tasks rebuilt moments after each save
  So that I see the result of an edit without typing jolt build again

  Background:
    Given "app/jolt.build" contains:
      """
      task lib {
        use rule.cxx.library
        cxx.sources = ["lib.cpp"]
      }
      task app {
        requires = [lib]
        use rule.cxx.executable
        cxx.sources = glob("src/*.cpp")
      }
      """
    And "app/src/main.cpp" and "app/lib.cpp" exist and compile

  @ENGINE-017-S01
  Scenario: jolt monitor builds the request, then waits
    When the user runs "jolt monitor app"
    Then app is built as "jolt build app" would build it
    And the last line printed is "watching N files; Ctrl-C to stop", with N counting app's inputs
    And jolt monitor keeps running

  @ENGINE-017-S02
  Scenario: Saving a source rebuilds only what depends on it
    Given "jolt monitor app" is watching after a successful build
    When the user saves a change to "app/src/main.cpp"
    Then within a second a line names "app/src/main.cpp" and a build starts
    And the compile of main.cpp and the link of app run, and the compile of lib.cpp is a cache hit

  @ENGINE-017-S03
  Scenario: A burst of saves starts one build
    Given "jolt monitor app" is watching
    When the user's editor saves "app/src/main.cpp" and "app/lib.cpp" within 50 ms
    Then one build starts, and its line names both files

  @ENGINE-017-S04
  Scenario: A file created in a globbed directory starts a build that includes it
    Given "jolt monitor app" is watching
    When the user creates "app/src/util.cpp"
    Then a build starts that compiles util.cpp and links it into app

  @ENGINE-017-S05
  Scenario: A change while a build runs cancels it and starts a new one
    Given "jolt monitor app" is building and the compile of main.cpp is running
    When the user saves "app/src/main.cpp" again
    Then the running compile is cancelled and publishes nothing
    And a line says the build was cancelled because files changed
    And a new build starts that compiles the latest main.cpp

  @ENGINE-017-S06
  Scenario: A failing build keeps jolt monitor watching
    Given "jolt monitor app" is watching
    When the user saves "app/src/main.cpp" with a syntax error
    Then the compiler's error is printed and the build fails
    And the last line printed is "watching N files; Ctrl-C to stop"
    And saving the fixed file starts a build that succeeds

  @ENGINE-017-S07
  Scenario: A recipe error keeps jolt monitor watching the recipe
    Given "jolt monitor app" is watching
    When the user saves "app/jolt.build" with a syntax error on line 3
    Then the error naming "app/jolt.build" line 3 is printed
    And saving the fixed recipe evaluates the recipes again and builds app

  @ENGINE-017-S08
  Scenario: A file that isn't an input starts nothing
    Given "jolt monitor app" is watching
    When the user saves "README.md" in the workspace root, and a file under ".jolt"
    Then no build starts

  @ENGINE-017-S09
  Scenario: Ctrl-C ends jolt monitor
    Given "jolt monitor app" is watching
    When the user presses Ctrl-C
    Then jolt monitor exits with code 130

  @ENGINE-017-S10
  Scenario: jolt monitor sends no email
    When the user runs "jolt monitor --email-when=always app"
    Then it exits with code 2 and an error naming --email-when and saying jolt monitor sends no email report

  @ENGINE-017-S11
  Scenario: Running out of inotify watches is an error
    Given Linux's fs.inotify.max_user_watches is lower than the number of inputs of app
    When the user runs "jolt monitor app"
    Then it exits with code 1 and an error naming the input it couldn't watch, the limit's value and the sysctl fs.inotify.max_user_watches

  @ENGINE-017-S12
  Scenario: An input outside the workspace isn't watched
    Given "jolt monitor app" is watching
    When the gcc toolchain's compiler is replaced outside the workspace
    Then no build starts
