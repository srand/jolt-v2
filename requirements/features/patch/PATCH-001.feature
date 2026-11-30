@PATCH-001
Feature: Apply a list of patches to a copy of a directory with rule.patch
  As a recipe author
  I want to patch third-party sources with patch files from my workspace
  So that fixes apply the same way on every machine, without a patch program

  Background:
    Given a task "zlib_src" that uses rule.http.get with extract = true and strip = 1, whose download.dir holds "zutil.c" and "zlib.h"
    And "patches/0001-fix.patch" is a git diff changing "a/zutil.c", and "patches/0002-add.patch" a git diff creating "b/extra.c"
    And the task "zlib.patched" requires zlib_src and has use rule.patch { dir = zlib_src.download.dir  patches = ["patches/0001-fix.patch", "patches/0002-add.patch"] }

  @PATCH-001-S01
  Scenario: Patches are applied in order to a copy of the directory
    When the user runs "jolt build zlib.patched"
    Then patched.dir of "zlib.patched" holds the changed "zutil.c", "zlib.h" and the new "extra.c"
    And download.dir of "zlib_src" is unchanged

  @PATCH-001-S02
  Scenario: A hunk applies at an offset, with a note
    Given "zutil.c" has 3 more lines above the hunk of "0001-fix.patch" than the patch says
    When the user runs "jolt build zlib.patched"
    Then the build succeeds and prints a note naming "patches/0001-fix.patch", "zutil.c", the hunk and the offset 3

  @PATCH-001-S03
  Scenario: A hunk that matches nowhere fails the job
    Given a context line of the hunk at line 12 of "patches/0001-fix.patch" matches no line of "zutil.c"
    When the user runs "jolt build zlib.patched"
    Then the job fails with an error naming the job, "patches/0001-fix.patch", "zutil.c" and line 12
    And "zlib.patched" publishes no artifact patched

  @PATCH-001-S04
  Scenario: A git rename and a mode change are applied
    Given "patches/0003-move.patch" renames "a/zlib.h" to "b/include/zlib.h" and makes "b/configure" executable
    And patches lists it third
    When the user runs "jolt build zlib.patched"
    Then patched.dir holds "include/zlib.h" and no "zlib.h", and "configure" is executable

  @PATCH-001-S05
  Scenario: A file name leading outside the tree fails the job
    Given "patches/0002-add.patch" creates "b/../../etc/evil"
    When the user runs "jolt build zlib.patched"
    Then the job fails with an error naming the job, "patches/0002-add.patch" and "../../etc/evil"
    And nothing is written outside the job's output directory

  @PATCH-001-S06
  Scenario: A binary patch fails the job
    Given "patches/0002-add.patch" holds a git binary patch at line 7
    When the user runs "jolt build zlib.patched"
    Then the job fails with an error naming the job, "patches/0002-add.patch" and line 7

  @PATCH-001-S07
  Scenario: Changing a patch patches again; nothing else does
    Given "zlib.patched" has been built
    When "patches/0001-fix.patch" is changed and the user runs "jolt build zlib.patched"
    Then the patch job runs again
    And a second "jolt build zlib.patched" with nothing changed runs no job

  @PATCH-001-S08
  Scenario: A missing patch file is an evaluation error
    Given patches also lists "patches/0009-missing.patch", which doesn't exist, on line 4 of "zlib/jolt.build"
    When the user runs "jolt build zlib.patched"
    Then evaluation fails with an error naming the task "zlib.patched", "patches/0009-missing.patch" and "zlib/jolt.build" line 4

  @PATCH-001-S09
  Scenario: One task downloads, patches and builds
    Given the task "zlib" has src = use rule.http.get with extract = true and strip = 1
    And then p = use rule.patch { dir = src.dir  patches = ["patches/0001-fix.patch"] }
    And then use rule.cmake { srcdir = p.dir }
    When the user runs "jolt build zlib"
    Then the http, patch and cmake jobs run in that order, and the cmake job builds the patched tree
