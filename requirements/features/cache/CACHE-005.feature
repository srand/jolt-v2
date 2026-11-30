@CACHE-005
Feature: Keep empty directories in artifacts
  As a recipe author
  I want the empty directories of build outputs, archives and images kept
  So that root file systems keep the directories programs expect

  Background:
    Given a Linux machine
    And a task "rootfs" whose job writes the file "bin/busybox" and the empty directories "tmp" and "usr/lib" to its output directory

  @CACHE-005-S01
  Scenario: A job's empty output directories are kept
    When the user runs "jolt build rootfs"
    Then in .jolt/out the artifact of "rootfs" has "tmp" and "usr/lib" as empty directories

  @CACHE-005-S02
  Scenario: Empty directories survive the shared cache
    Given a CI machine has built "rootfs" and uploaded its artifact to the shared cache
    When a developer with an empty local cache runs "jolt build rootfs"
    Then the artifact is downloaded and "tmp" and "usr/lib" are empty directories

  @CACHE-005-S03
  Scenario: A link may name an empty directory
    Given the job of "rootfs" also writes the link "lib" with target "usr/lib"
    When the user runs "jolt build rootfs"
    Then the build succeeds and "lib" is a symbolic link with target "usr/lib"

  @CACHE-005-S04
  Scenario: A dependent job sees the empty directories, and they count in its fingerprint
    Given a task "image" that requires "rootfs" and whose job lists its input directories
    And "image" has been built
    When the job of "rootfs" is changed so that it no longer writes "tmp"
    And the user runs "jolt build image"
    Then the job of "image" runs again and doesn't see "tmp"

  @CACHE-005-S05
  Scenario: Unpacking an archive keeps its empty directories
    Given a task "bb" that uses rule.http.get with extract = true on a tar archive holding "bin/busybox" and the empty directory "proc"
    When the user runs "jolt build bb"
    Then tree/ holds "proc" as an empty directory

  @CACHE-005-S06
  Scenario: The server refuses an upload with an invalid empty-directory entry
    Given an upload to the shared cache that lists "tmp" as an empty directory and also the file "tmp/x"
    When the client uploads it
    Then the server refuses the whole upload, naming "tmp"
