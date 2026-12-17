@FILES-002
Feature: Pack a directory into a deterministic archive with rule.archive
  As a recipe author
  I want to pack a tree into a tar, tar.gz, tar.zst or zip archive
  So that a release has the same bytes and digest on every machine that builds it

  Background:
    Given the task "app" uses rule.cxx.executable and its bin artifact has the program "app"
    And the workspace has "release/app.conf"
    And "release/jolt.build" contains:
      """
      task app.release {
        requires = [app]
        t = use rule.tree {
          files = {
            "bin/app" = app.bin.program,
            "etc/app.conf" = "app.conf",
          }
        }
        use rule.archive { dir = t.dir }
      }
      """

  @FILES-002-S01
  Scenario: A tree result is packed as a tar.gz with fixed metadata in path order
    When the user runs "jolt build app.release"
    Then one archive job runs after the tree job and the dist artifact of "app.release" has the file "app.release.tar.gz"
    And listing the archive shows, in this order, "bin/", "bin/app", "etc/" and "etc/app.conf"
    And every entry has modification time 1970-01-01T00:00:00Z, owner and group 0 and empty owner and group names
    And "bin/" and "bin/app" have mode 0755 and "etc/app.conf" has mode 0644

  @FILES-002-S02
  Scenario: The same tree gives a byte-identical archive on another machine
    Given a second workspace at another path with the same files, whose files have other modification times and were created with umask 0077
    When the user runs "jolt build app.release" in both workspaces with empty caches
    Then both "app.release.tar.gz" files have the same SHA-256

  @FILES-002-S03
  Scenario: A zip archive keeps symbolic links and empty directories
    Given the tree artifact of the task "rootfs" (FILES-001) holds "bin/busybox", the symbolic link "bin/sh" with target "busybox" and the empty directory "tmp/"
    And the task "rootfs.zip" requires "rootfs" and uses rule.archive with dir = rootfs.tree.dir and format = "zip"
    When the user runs "jolt build rootfs.zip"
    Then "rootfs.zip.zip" holds the entries "bin/", "bin/busybox", "bin/sh" and "tmp/" in this order
    And "bin/sh" is stored with Unix mode 0777 as a symbolic link with the target "busybox"
    And every entry's modification time is 1980-01-01 00:00:00

  @FILES-002-S04
  Scenario: A tar.zst archive is compressed with zstd
    Given the use block of rule.archive in "app.release" also sets format = "tar.zst"
    When the user runs "jolt build app.release"
    Then the dist artifact holds "app.release.tar.zst", a zstd-compressed tar archive with the entries of FILES-002-S01

  @FILES-002-S05
  Scenario: Unpacking the archive gives back the tree
    When the user runs "jolt build app.release" and unpacks "app.release.tar.gz" with tar
    Then the unpacked files are exactly those of the tree artifact of "app.release", with the same contents and executable flags

  @FILES-002-S06
  Scenario: Only a change to the tree packs the archive again
    Given "jolt build app.release" succeeded
    When the user changes only the modification time of "release/app.conf" and runs "jolt build app.release"
    Then the tree job and the archive job are found in the cache

  @FILES-002-S07
  Scenario: A format that isn't one of the four is an evaluation error
    Given line 9 of "release/jolt.build" is replaced by the lines "  use rule.archive {", "    dir = t.dir", "    format = \"rar\"" and "  }"
    When the user runs "jolt build app.release"
    Then the build fails with an evaluation error naming "app.release", the param format, the value "rar" and "release/jolt.build" line 11

  @FILES-002-S08
  Scenario Outline: An invalid archive name is an evaluation error
    Given line 9 of "release/jolt.build" is replaced by the lines "  use rule.archive {", "    dir = t.dir", "    name = \"<name>\"" and "  }"
    When the user runs "jolt build app.release"
    Then the build fails with an evaluation error naming "app.release", the param name and "release/jolt.build" line 11

    Examples:
      | name     |
      |          |
      | ..       |
      | out/app  |

  @FILES-002-S09
  Scenario: A workspace directory that doesn't exist is an evaluation error
    Given the task "docs.zip" uses rule.archive with dir = "missing" and "docs/missing" doesn't exist
    When the user runs "jolt build docs.zip"
    Then the build fails with an evaluation error naming "docs.zip", the param dir and the location of the assignment
