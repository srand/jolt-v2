@DOCS-002
Feature: Generate API documentation with doxygen using rule.doxygen
  As a C/C++ team
  I want doxygen run on my Doxyfile and headers as a cached job
  So that API pages are reproducible and warnings can fail the build

  Background:
    Given "lib/Doxyfile" sets PROJECT_NAME = "Acme" and INPUT = include
    And "lib/include/acme/parse.hpp" documents the function parse
    And "lib/jolt.build" contains:
      """
      task lib.docs {
        use rule.doxygen {
          inputs = glob("include/**/*.hpp")
        }
      }
      """

  @DOCS-002-S01
  Scenario: The API pages are generated into the html artifact
    When the user runs "jolt build lib.docs"
    Then one doxygen job runs doxygen with INPUT = include/acme/parse.hpp, RECURSIVE = NO and HTML_OUTPUT = html
    And ".jolt/out/linux-amd64-gcc/lib.docs/html/index.html" exists, and there is no xml artifact

  @DOCS-002-S02
  Scenario: Warnings are shown and don't fail the build by default
    Given parse documents a parameter "len" that it doesn't have
    When the user runs "jolt build lib.docs"
    Then the doxygen job succeeds, and its line is followed by doxygen's warning naming "include/acme/parse.hpp" and "len"

  @DOCS-002-S03
  Scenario: warnings_as_errors fails the build on a warning
    Given parse documents a parameter "len" that it doesn't have
    And the use block of "lib.docs" sets warnings_as_errors = true
    When the user runs "jolt build lib.docs"
    Then the doxygen job runs with WARN_AS_ERROR = FAIL_ON_WARNINGS and fails, and the build's error names "lib.docs" and 1 warning

  @DOCS-002-S04
  Scenario: XML output is published on request
    Given the use block of "lib.docs" sets xml = true
    When the user runs "jolt build lib.docs"
    Then ".jolt/out/linux-amd64-gcc/lib.docs/xml/index.xml" exists beside the html artifact

  @DOCS-002-S05
  Scenario: The pages are the same on every run
    Given "jolt build lib.docs" succeeded and its html artifact was saved
    When the user runs "jolt build --force lib.docs"
    Then the html artifact is byte-identical to the saved one, and no page holds a date or the workspace's absolute path

  @DOCS-002-S06
  Scenario: An override sets a Doxyfile tag
    Given the use block of "lib.docs" sets overrides = { PROJECT_NUMBER = "1.2" }
    When the user runs "jolt build lib.docs"
    Then the doxygen job runs again, and "index.html" shows "Acme 1.2"

  @DOCS-002-S07
  Scenario: Overriding a tag that Jolt sets is an evaluation error
    Given the use block of "lib.docs" sets overrides = { OUTPUT_DIRECTORY = "out" }
    When the user runs "jolt build lib.docs"
    Then the build fails with an evaluation error naming "lib.docs", "OUTPUT_DIRECTORY", its location and saying that rule.doxygen sets it

  @DOCS-002-S08
  Scenario: A file the Doxyfile names but the task doesn't declare fails the build
    Given "lib/Doxyfile" sets LAYOUT_FILE = "layout.xml", which the task doesn't declare in data
    When the user runs "jolt build --audit lib.docs"
    Then the doxygen job fails with the sandbox's error naming "lib/layout.xml"
