@MESON-002
Feature: Build a Meson project as one job per edge of its Ninja graph, rule.meson's default mode
  As a recipe author
  I want each compile, link and custom target of a Meson project to be its own job
  So that a change rebuilds only what it affects and the project spreads over the cluster

  Background:
    Given "third_party/pix/src" holds a Meson project that builds the static library "pix" from "a.c" and "b.c", a custom target that generates "version.h" with "gen.py", and installs the library and "pix.h"
    And "third_party/pix/jolt.build" contains:
      """
      task pix {
        use rule.meson {
          srcdir = "src"
          libs   = ["pix"]
          use host.python3
        }
      }
      """

  @MESON-002-S01
  Scenario: The project builds as configure, import, one job per edge, and install
    When the user runs "jolt build pix"
    Then a configure job, an import job and an install job of "pix" run
    And there is one meson.edge job each for "a.c.o", "b.c.o", "libpix.a" and "version.h"
    And the build succeeds with the artifacts MESON-001 describes

  @MESON-002-S02
  Scenario: Changing one source rebuilds only what it affects
    Given "jolt build pix" succeeded
    When the user changes "src/b.c" and runs "jolt build pix" again
    Then the meson.edge jobs for "b.c.o" and "libpix.a" and the install job run
    And the meson.edge jobs for "a.c.o" and "version.h" are found in the cache

  @MESON-002-S03
  Scenario: Changing a header rebuilds only the compiles that read it
    Given "a.c" includes "pa.h" and "b.c" doesn't, and "jolt build pix" succeeded
    When the user changes "src/pa.h" and runs "jolt build pix" again
    Then the meson.edge job for "a.c.o" runs and the one for "b.c.o" is found in the cache

  @MESON-002-S04
  Scenario: An edge that runs meson --internal uses the machine's meson
    Given the project builds the shared library "pix" with shared = true, whose link edge runs meson --internal symbolextractor
    When the user runs "jolt build pix"
    Then that edge's job runs the meson host program of the machine that runs it
    And the build succeeds

  @MESON-002-S05
  Scenario: A custom target that runs a host program the task doesn't grant fails its job
    Given the use block of "pix" has no use host.python3 and the custom target runs python3
    When the user runs "jolt build --audit pix"
    Then the meson.edge job for "version.h" fails with the sandbox's error naming the job and the path of python3

  @MESON-002-S06
  Scenario: A failing compile is named by its edge
    Given "src/a.c" has a syntax error
    When the user runs "jolt build pix"
    Then the meson.edge job for "a.c.o" fails with an error naming the job and the edge's description as Ninja shows it
    And the compiler's output is shown

  @MESON-002-S07
  Scenario: An edge with dyndep fails the import job
    Given build.ninja has an edge for "mod.o" with dyndep
    When the user runs "jolt build pix"
    Then the import job fails with an error naming "mod.o" and saying dyndep isn't supported yet

  @MESON-002-S08
  Scenario: An edge naming a path outside the allowed directories fails the import job
    Given an edge for "x.o" names "/opt/vendor/include/x.h"
    When the user runs "jolt build pix"
    Then the import job fails with an error naming "x.o" and "/opt/vendor/include/x.h"

  @MESON-002-S09
  Scenario: The regenerate edge isn't imported
    When the user runs "jolt build pix"
    Then no job is created for Meson's REGENERATE_BUILD edge

  @MESON-002-S10
  Scenario: The same project in two workspaces has the same fingerprints
    Given the workspaces "/home/a/ws" and "/srv/b/ws" hold the same files
    When the user runs "jolt build pix" in each
    Then every meson.edge job has the same fingerprint in both, and their outputs are byte-identical

  @MESON-002-S11
  Scenario: An edge that reads a dependency's installed headers reads them from its artifact
    Given the task "zlib" uses rule.cmake and installs zlib's CMake package and "zlib.h"
    And "pix" requires "zlib", its meson.build has dependency('ZLIB', method : 'cmake'), and "a.c" includes "zlib.h"
    When the user runs "jolt build pix" in the workspaces "/home/a/ws" and "/srv/b/ws", which hold the same files
    Then the import job succeeds, and the meson.edge job for "a.c.o" waits for the job of "zlib" that installs "zlib.h"
    And that job has the same fingerprint in both workspaces

  @MESON-002-S12
  Scenario: A shared library's versioned links are made in the job that links the library
    Given "third_party/foo/src" holds a Meson project with shared_library('foo', 'foo.c', version : '1.2.3', soversion : '1', install : true) and an executable "app" that links it, and "third_party/foo/jolt.build" uses rule.meson with srcdir = "src"
    When the user runs "jolt build foo"
    Then the build succeeds
    And the configure job's artifact holds neither "libfoo.so" nor "libfoo.so.1"
    And the meson.edge job of "libfoo.so.1.2.3" also outputs the link "libfoo.so.1" with target "libfoo.so.1.2.3" and the link "libfoo.so" with target "libfoo.so.1"
    And the install tree holds "lib/libfoo.so" and "lib/libfoo.so.1" as links that lead to "lib/libfoo.so.1.2.3"

  @MESON-002-S13
  Scenario: A job that reads a thin archive reads its members
    Given "third_party/foo/src" holds a Meson project with static_library('common', 'common.c'), which isn't installed, and an executable "app" that links it, and "third_party/foo/jolt.build" uses rule.meson with srcdir = "src"
    When the user runs "jolt build foo"
    Then the build succeeds
    And the meson.edge job of "app" reads "libcommon.a" and "libcommon.a.p/common.c.o"
    When the user changes the value a function in "common.c" returns and runs "jolt build foo"
    Then "app" is linked again
