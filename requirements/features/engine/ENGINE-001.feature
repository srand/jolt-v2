@ENGINE-001
Feature: Find the workspace and discover its recipes
  As a developer or CI pipeline
  I want jolt to find my workspace and every recipe in it
  So that I never have to list recipe files by hand

  Background:
    Given a directory "ws" containing a file "jolt.workspace"
    And a recipe "ws/app/jolt.build"
    And a recipe "ws/lib/jolt.build"

  @ENGINE-001-S01
  Scenario: Running from the workspace root finds every recipe
    When the user runs "jolt build" in "ws"
    Then the build has a parse job for exactly these recipes:
      | recipe            |
      | ws/app/jolt.build |
      | ws/lib/jolt.build |

  @ENGINE-001-S02
  Scenario: Running from a subdirectory finds the enclosing workspace
    Given a directory "ws/lib/src/detail" with no jolt.workspace
    When the user runs "jolt build" in "ws/lib/src/detail"
    Then the workspace root is "ws"
    And the build has a parse job for exactly these recipes:
      | recipe            |
      | ws/app/jolt.build |
      | ws/lib/jolt.build |

  @ENGINE-001-S03
  Scenario: Running outside any workspace fails
    Given a directory "elsewhere" with no jolt.workspace in it or any parent
    When the user runs "jolt build" in "elsewhere"
    Then the command exits with a non-zero exit code
    And the error is "no jolt.workspace found in elsewhere or any parent directory"

  @ENGINE-001-S04
  Scenario Outline: Excluded directories are not walked
    Given a recipe "ws/<dir>/jolt.build"
    And "ws/<dir>" is <why>
    When the user runs "jolt build" in "ws"
    Then the build has no parse job for "ws/<dir>/jolt.build"

    Examples:
      | dir         | why                                     |
      | third_party | listed as excluded in jolt.workspace    |
      | .jolt       | the output directory                    |

  @ENGINE-001-S05
  Scenario: A nested workspace is not part of the build
    Given a file "ws/vendor/jolt.workspace"
    And a recipe "ws/vendor/zlib/jolt.build"
    When the user runs "jolt build" in "ws"
    Then the build has no parse job for "ws/vendor/zlib/jolt.build"

  @ENGINE-001-S06
  Scenario Outline: Symbolic links are not followed
    Given <link> is a symbolic link to <target>
    When the user runs "jolt build" in "ws"
    Then the build has no parse job for a recipe under <link>
    And the build has a parse job for exactly these recipes:
      | recipe            |
      | ws/app/jolt.build |
      | ws/lib/jolt.build |

    Examples:
      | link                 | target              |
      | "ws/linked"          | "ws/app"            |
      | "ws/tool/jolt.build" | "ws/app/jolt.build" |

  @ENGINE-001-S07
  Scenario: Hidden directories are not walked
    Given a recipe "ws/.cache/jolt.build"
    When the user runs "jolt build" in "ws"
    Then the build has no parse job for "ws/.cache/jolt.build"

  @ENGINE-001-S08
  Scenario: An unreadable directory fails the build
    Given the directory "ws/secret" can't be read by the user
    When the user runs "jolt build" in "ws"
    Then the build fails
    And the error names the directory "ws/secret"

  @ENGINE-001-S09
  Scenario: A recipe added since the last build is found
    Given a build in "ws" has already succeeded
    And a recipe "ws/tools/jolt.build" is added afterwards
    When the user runs "jolt build" in "ws"
    Then the build has a parse job for "ws/tools/jolt.build"

  @ENGINE-001-S10
  Scenario: Parsing starts before the walk finishes
    Given listing the directory "ws/huge" takes 10 seconds
    When the user runs "jolt build" in "ws"
    Then the parse job for "ws/app/jolt.build" starts before the listing of "ws/huge" finishes
