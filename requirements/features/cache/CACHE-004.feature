@CACHE-004
Feature: Keep symbolic links in artifacts as links
  As a recipe author
  I want the symbolic links of build outputs, archives and images kept as links
  So that trees with many links stay small and programs that rely on their links work

  Background:
    Given a Linux machine
    And a task "rootfs" whose job writes the file "bin/busybox" and the symbolic link "bin/sh" with target "busybox" to its output directory

  @CACHE-004-S01
  Scenario: A job's output link is kept as a link
    When the user runs "jolt build rootfs"
    Then in .jolt/out the artifact of "rootfs" has "bin/sh" as a symbolic link with target "busybox"
    And the artifact holds one copy of busybox's content

  @CACHE-004-S02
  Scenario: A link survives the shared cache
    Given a CI machine has built "rootfs" and uploaded its artifact to the shared cache
    When a developer with an empty local cache runs "jolt build rootfs"
    Then the artifact is downloaded and "bin/sh" is a symbolic link with target "busybox"

  @CACHE-004-S03
  Scenario: A dependent job sees the link, and its target counts in its fingerprint
    Given a task "image" that requires "rootfs" and whose job reads "bin/sh"
    And "image" has been built
    When the job of "rootfs" is changed so that "bin/sh" has target "busybox.static", which it also writes
    And the user runs "jolt build image"
    Then in the job of "image" "bin/sh" is a symbolic link with target "busybox.static"
    And the job of "image" runs again

  @CACHE-004-S04
  Scenario: A link with an absolute target fails the job
    Given the job of "rootfs" writes "bin/sh" with target "/bin/busybox" instead
    When the user runs "jolt build rootfs"
    Then the build fails with an error naming the job of "rootfs", the link "bin/sh" and its target "/bin/busybox"

  @CACHE-004-S05
  Scenario: A link that leads outside the artifact fails the job
    Given the job of "rootfs" writes "bin/sh" with target "../../busybox" instead
    When the user runs "jolt build rootfs"
    Then the build fails with an error naming the job of "rootfs", the link "bin/sh" and its target "../../busybox"

  @CACHE-004-S06
  Scenario: A dangling link fails the job
    Given the job of "rootfs" writes "bin/sh" with target "ash", which it doesn't write
    When the user runs "jolt build rootfs"
    Then the build fails with an error naming the job of "rootfs", the link "bin/sh" and its target "ash"

  @CACHE-004-S07
  Scenario: A link to a directory is allowed
    Given the job of "rootfs" also writes the directory "usr/lib" with a file in it and the link "lib" with target "usr/lib"
    When the user runs "jolt build rootfs"
    Then the build succeeds and "lib" is a symbolic link with target "usr/lib"

  @CACHE-004-S08
  Scenario: Unpacking an archive keeps its links
    Given a task "bb" that uses rule.http.get with extract = true on a tar archive holding "bin/busybox" and 300 symbolic links to it
    When the user runs "jolt build bb"
    Then tree/ holds one file "bin/busybox" and 300 symbolic links with their targets from the archive

  @CACHE-004-S09
  Scenario: An extracted image root file system keeps its links
    Given a task "base" that requires a pulled image whose layer holds "bin/busybox" and the link "bin/sh" with target "busybox"
    And "base" uses rule.oci.build with extract = true on a Dockerfile "FROM" that image
    When the user runs "jolt build base"
    Then rootfs/ holds "bin/sh" as a symbolic link with target "busybox"

  @CACHE-004-S10
  Scenario: On Windows without permission to create links, a link is placed as a copy
    Given a Windows worker that isn't allowed to create symbolic links
    When the artifact of "rootfs" is staged into a job's sandbox on that worker
    Then "bin/sh" is a copy of "bin/busybox"
    And the job's fingerprint is the same as on Linux

  @CACHE-004-S11
  Scenario: Unpacking rewrites an absolute link as relative
    Given a task "bb" that uses rule.http.get with extract = true on a tar archive holding "bin/busybox" and the symbolic link "bin/sh" with target "/bin/busybox"
    When the user runs "jolt build bb"
    Then tree/ holds "bin/sh" as a symbolic link with target "busybox"

  @CACHE-004-S12
  Scenario: An extracted image's absolute links are rewritten as relative
    Given a task "base" that requires a pulled image whose layer holds "bin/busybox", the link "bin/sh" with target "/bin/busybox" and the link "lib" with target "/usr/lib" next to the directory "usr/lib"
    And "base" uses rule.oci.build with extract = true on a Dockerfile "FROM" that image
    When the user runs "jolt build base"
    Then rootfs/ holds "bin/sh" as a symbolic link with target "busybox" and "lib" as a symbolic link with target "usr/lib"

  @CACHE-004-S13
  Scenario: A tool whose program is a link gets what the link names
    Given a task "protoc" whose job writes the file "install/bin/protoc-3.21.12.0" and the symbolic link "install/bin/protoc" with target "protoc-3.21.12.0", and whose bin artifact names only "install/bin/protoc", as its program
    And a task "gen" whose rule has the tool line tool protoc = task protoc and whose job runs "${protoc}"
    When the user runs "jolt build gen"
    Then in the job of "gen" "${protoc}" is a symbolic link with target "protoc-3.21.12.0", beside the file "protoc-3.21.12.0" that it names, and the job succeeds

  @CACHE-004-S14
  Scenario: A dependency's link and the links it leads through are placed with what they name
    Given a task "lib" whose job writes the file "lib/libfoo.so.1.2.3", the symbolic link "lib/libfoo.so.1" with target "libfoo.so.1.2.3" and the symbolic link "lib/libfoo.so" with target "libfoo.so.1", and whose artifact "shared" names only "lib/libfoo.so"
    And a task "app" that requires "lib" and whose job reads deps.shared.files
    When the user runs "jolt build app lib"
    Then in the job of "app" "lib/libfoo.so" of the staged artifact is a symbolic link with target "libfoo.so.1", beside "libfoo.so.1", a symbolic link with target "libfoo.so.1.2.3", and the file "libfoo.so.1.2.3"
    And in .jolt/out the artifact "shared" of "lib" holds the same two links and the file "lib/libfoo.so.1.2.3"
