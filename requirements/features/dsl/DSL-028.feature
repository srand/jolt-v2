@DSL-028
Feature: Amend a task of an included workspace with override task <task> { ... }
  As a developer whose project includes a package collection
  I want to change one package's task without forking the collection
  So that the whole build uses the version I choose

  Background:
    Given "jolt.workspace" of "app" contains:
      """
      workspace {
        default_config = linux-amd64-gcc
        include        = ["third_party/joltpkgs"]
      }
      """
    And "third_party/joltpkgs/pkgs/zlib/jolt.build" contains:
      """
      task zlib.src {
        use rule.http.get
        http.url    = "https://example.org/zlib-1.3.2.tar.gz"
        http.sha256 = "b99a0b86c0ba9360ec7e78c4f1e43b1cbdf1e6936c8fa0f6835c0cd694a495a1"
        http.strip  = 1
      }

      task zlib {
        requires = [zlib.src]
        use rule.cmake
        cmake.srcdir = zlib.src.download.dir
        cmake.libs   = ["z"]
      }
      """
    And "third_party/joltpkgs/pkgs/libpng/jolt.build" defines the task "libpng", which requires "zlib"
    And the task "app" requires "zlib" and "libpng"

  @DSL-028-S01
  Scenario: An override changes an included task's values for the whole build
    Given "app/jolt.build" contains:
      """
      override task zlib.src {
        http.url    = "https://example.org/zlib-1.3.1.tar.gz"
        http.sha256 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
      }
      """
    When the user runs "jolt build app"
    Then the build downloads "https://example.org/zlib-1.3.1.tar.gz" and not "https://example.org/zlib-1.3.2.tar.gz"
    And "app" and "libpng" both link the zlib built from zlib-1.3.1

  @DSL-028-S02
  Scenario: += in an override appends to the task's value
    Given "app/jolt.build" contains "override task zlib { cmake.options += [\"ZLIB_COMPAT=ON\"] }"
    When the user runs "jolt build zlib"
    Then the configure job of "zlib" runs cmake with -DZLIB_COMPAT=ON

  @DSL-028-S03
  Scenario: The root workspace's override applies after an intermediate workspace's
    Given the workspace block of "app/jolt.workspace" sets include = ["lib"] instead
    And "lib/jolt.workspace" sets include = ["third_party/joltpkgs"]
    And "lib/jolt.build" overrides the task zlib.src with the url of zlib-1.3.0
    And "app/jolt.build" overrides the task zlib.src with the url of zlib-1.3.1
    When the user runs "jolt build app"
    Then the build downloads zlib-1.3.1 and neither zlib-1.3.0 nor zlib-1.3.2

  @DSL-028-S04
  Scenario: A task of the override's own workspace can't be overridden
    Given line 4 of "app/jolt.build" is "override task app {"
    When the user runs "jolt build app"
    Then the build fails
    And the error names the task "app", "app/jolt.build" line 4 and says to change the task itself

  @DSL-028-S05
  Scenario: Overriding a task that doesn't exist is an error
    Given line 1 of "app/jolt.build" is "override task zlib.sources {"
    When the user runs "jolt build app"
    Then the build fails
    And the error names "zlib.sources" and "app/jolt.build" line 1

  @DSL-028-S06
  Scenario: Two overrides of one task in one workspace are an error
    Given line 1 of "app/jolt.build" is "override task zlib.src {"
    And line 3 of "app/deps/jolt.build" is "override task zlib.src {"
    When the user runs "jolt build app"
    Then the build fails
    And the error names "zlib.src", "app/jolt.build" line 1 and "app/deps/jolt.build" line 3

  @DSL-028-S07
  Scenario: An override can't add a rule to a task
    Given line 2 of "app/jolt.build" is "  use rule.cxx.library" in "override task zlib { ... }"
    When the user runs "jolt build app"
    Then the build fails
    And the error names the statement "use rule.cxx.library" and "app/jolt.build" line 2

  @DSL-028-S08
  Scenario: An override's assignment at an address the task's rules don't declare is an error
    Given line 2 of "app/jolt.build" is "  http.sha265 = \"9a93b2b7...\"" in "override task zlib.src { ... }"
    When the user runs "jolt build app"
    Then the build fails
    And the error names "http.sha265" and "app/jolt.build" line 2

  @DSL-028-S09
  Scenario: A task of a workspace the override's workspace doesn't include can't be overridden
    Given the workspace block of "app/jolt.workspace" sets include = ["lib", "third_party/joltpkgs"]
    And "lib/jolt.workspace" has no include setting
    And line 1 of "lib/jolt.build" is "override task zlib.src {"
    When the user runs "jolt build app"
    Then the build fails
    And the error names the task "zlib.src" and "lib/jolt.build" line 1

  @DSL-028-S10
  Scenario: override must name the kind of definition it amends
    Given line 1 of "app/jolt.build" is "override zlib.src {"
    When the user runs "jolt build app"
    Then the build fails
    And the error names "zlib.src", "app/jolt.build" line 1 and says that override task is what there is

  @DSL-028-S11
  Scenario: A switch in an override sets a value per configuration
    Given "app/jolt.build" contains:
      """
      override task zlib {
        switch config.os {
          case "linux" { cmake.options += ["ZLIB_LINUX=ON"] }
          default { }
        }
      }
      """
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then the configure job of "zlib" runs cmake with -DZLIB_LINUX=ON

  @DSL-028-S12
  Scenario: jolt inspect names an override as the origin of a value
    Given line 2 of "app/jolt.build" is "  http.url = \"https://example.org/zlib-1.3.1.tar.gz\"" in "override task zlib.src { ... }"
    When the user runs "jolt inspect zlib.src"
    Then it shows http.url with the value "https://example.org/zlib-1.3.1.tar.gz" and the origin override at "app/jolt.build" line 2

  @DSL-028-S13
  Scenario: A use line without a block in an override is an error
    Given line 2 of "app/jolt.build" is "  use rule.http.get" in "override task zlib.src { ... }"
    When the user runs "jolt build app"
    Then the build fails
    And the error names the statement "use rule.http.get" and "app/jolt.build" line 2

  @DSL-028-S14
  Scenario: An override may name a value with let
    Given "app/jolt.build" contains:
      """
      override task zlib {
        let opts = ["ZLIB_COMPAT=ON"]
        cmake.options += opts
      }
      """
    When the user runs "jolt build zlib"
    Then the configure job of "zlib" runs cmake with -DZLIB_COMPAT=ON

  @DSL-028-S15
  Scenario: An override of an abstract task reaches every task derived from it
    Given "third_party/joltpkgs/pkgs/zlib/jolt.build" also contains:
      """
      abstract task zlib.common {
        use rule.cmake
        cmake.options = ["ZLIB_BUILD_EXAMPLES=OFF"]
      }

      task zlib.static : zlib.common {
        cmake.srcdir = zlib.src.download.dir
        requires     = [zlib.src]
      }
      """
    And "app/jolt.build" contains "override task zlib.common { cmake.options += [\"ZLIB_COMPAT=ON\"] }"
    When the user runs "jolt build zlib.static"
    Then the configure job of "zlib.static" runs cmake with -DZLIB_BUILD_EXAMPLES=OFF and -DZLIB_COMPAT=ON
