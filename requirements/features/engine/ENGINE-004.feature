@ENGINE-004
Feature: Look up each needed job's artifact and run only what is missing
  As a developer or CI pipeline
  I want cached results reused without running anything
  So that a fully cached build is fast and its output is easy to find

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc" and that has a shared cache
    And a task "lib" with a parameter "debug" defaulting to false, whose job "lib/compile" produces its artifact "archive"
    And a task "app" that requires "lib", whose job "app/link" reads the archive of "lib" and produces its artifact "bin"

  @ENGINE-004-S01
  Scenario: With an empty cache every needed job runs and the requested artifact is placed in .jolt/out
    Given the local cache and the shared cache are empty
    When the user runs "jolt build app" in "ws"
    Then "lib/compile" and "app/link" are executed
    And the bin artifact of "app" is at ".jolt/out/linux-amd64-gcc/app/bin/"
    And ".jolt/out" holds no artifact of "lib"

  @ENGINE-004-S02
  Scenario: A fully cached build executes no command
    Given the artifacts of "lib/compile" and "app/link" are in the shared cache
    When the user runs "jolt build app" in "ws"
    Then no command is executed
    And the build has only parse, instantiate, lookup and fetch jobs
    And the bin artifact of "app" is at ".jolt/out/linux-amd64-gcc/app/bin/"
    And the command exits with exit code 0

  @ENGINE-004-S03
  Scenario: A hit prunes the jobs that only feed it
    Given the artifact of "app/link" is in the shared cache
    And the artifact of "lib/compile" is in no cache
    When the user runs "jolt build app" in "ws"
    Then the build has no lookup job for "lib/compile"
    And "lib/compile" is not executed

  @ENGINE-004-S04
  Scenario: A dependency that hits isn't run and isn't fetched to the client
    Given the artifact of "lib/compile" is in the shared cache
    And the artifact of "app/link" is in no cache
    When the user runs "jolt build app" in "ws"
    Then "lib/compile" is not executed
    And the build has no fetch job for the archive of "lib"
    And "app/link" is executed after the lookup for "lib/compile" hits

  @ENGINE-004-S05
  Scenario: The local cache is checked before the shared cache
    Given the artifacts of "lib/compile" and "app/link" are in the local cache
    When the user runs "jolt build app" in "ws"
    Then the shared cache receives no lookup for "app/link"
    And no command is executed

  @ENGINE-004-S06
  Scenario: A requested artifact found in the shared cache is also stored in the local cache
    Given the artifact of "app/link" is in the shared cache and not in the local cache
    When the user runs "jolt build app" in "ws"
    Then the artifact of "app/link" is in the local cache
    And the bin artifact of "app" is at ".jolt/out/linux-amd64-gcc/app/bin/"

  @ENGINE-004-S07
  Scenario: An unreachable shared cache counts as a miss with one warning
    Given the shared cache is unreachable
    And the local cache is empty
    When the user runs "jolt build app" in "ws"
    Then the client prints exactly one warning naming the shared cache url
    And "lib/compile" and "app/link" are executed
    And the build ends as succeeded

  @ENGINE-004-S08
  Scenario Outline: The output path includes parameters bound to non-default values
    When the user runs "jolt build <request>" in "ws"
    Then the archive artifact of "lib" is at "<path>"

    Examples:
      | request                         | path                                            |
      | lib                             | .jolt/out/linux-amd64-gcc/lib/archive/          |
      | lib:debug=false                 | .jolt/out/linux-amd64-gcc/lib/archive/          |
      | lib:debug=true@linux-amd64-gcc  | .jolt/out/linux-amd64-gcc/lib+debug=true/archive/ |

  @ENGINE-004-S09
  Scenario: .jolt/out holds only the requested artifacts of the latest build
    Given "jolt build app" has succeeded in "ws"
    When the user runs "jolt build lib" in "ws"
    Then ".jolt/out" holds exactly ".jolt/out/linux-amd64-gcc/lib/archive/"

  @ENGINE-004-S10
  Scenario: A bare jolt build fetches the artifacts of the tasks default requires
    Given "ws/jolt.build" defines a task "default" with requires = [app]
    And the artifacts of "lib/compile" and "app/link" are in the shared cache
    When the user runs "jolt build" in "ws"
    Then the bin artifact of "app" is at ".jolt/out/linux-amd64-gcc/app/bin/"
    And ".jolt/out" holds no artifact of "lib"

  @ENGINE-004-S11
  Scenario: Characters that are ambiguous or invalid in file names are percent-encoded
    Given the task "lib" also has a parameter "name" of type string defaulting to ""
    When the user runs "jolt build lib:name=a+b/c_d" in "ws"
    Then the archive artifact of "lib" is at ".jolt/out/linux-amd64-gcc/lib+name=a%2Bb%2Fc_d/archive/"

  @ENGINE-004-S12
  Scenario: A task without rules passes the request on to the tasks it requires
    Given a task "all" whose body is requires = [app, tools], and a task "tools" that uses rule.cxx.executable
    And "jolt.build" defines task default { requires = [all] }
    When the user runs "jolt build" in "ws"
    Then the bin artifacts of "app" and "tools" are placed in .jolt/out
    And ".jolt/out" holds no artifact of "lib"

  @ENGINE-004-S13
  Scenario: A requested artifact built on a worker is fetched from the shared cache
    Given the local cache and the shared cache are empty, and "ws" configures a scheduler
    When the user runs "jolt build --remote app" in "ws"
    Then "app/link" runs on a worker, which uploads its artifact to the shared cache
    And the client fetches the bin artifact of "app" from the shared cache into the local cache
    And the bin artifact of "app" is at ".jolt/out/linux-amd64-gcc/app/bin/"

  @ENGINE-004-S14
  Scenario: A requested artifact's files are hard links to the local cache where the file system can't clone them
    Given "ws" and the local cache are on one ext4 file system, which has no reflinks, and "jolt build app" succeeded
    When the user runs "jolt build app" in "ws"
    Then ".jolt/out/linux-amd64-gcc/app/bin/app" has the inode number of the file of the bin artifact of "app" in the local cache
    And it has no write permission and is executable

  @ENGINE-004-S15
  Scenario: A requested artifact's files are clones where the file system supports reflinks
    Given "ws" and the local cache are on one Btrfs file system, and "jolt build app" succeeded
    When the user runs "jolt build app" in "ws"
    Then ".jolt/out/linux-amd64-gcc/app/bin/app" has another inode number than the file in the local cache and shares its blocks
    And it is executable

  @ENGINE-004-S16
  Scenario: A requested artifact's files are copies where the local cache is on another file system
    Given the local cache is on a tmpfs and "ws" on an ext4 file system, and "jolt build app" succeeded
    When the user runs "jolt build app" in "ws"
    Then ".jolt/out/linux-amd64-gcc/app/bin/app" has another inode number than the file in the local cache, the same content, and is executable

  @ENGINE-004-S17
  Scenario: Writing to a hard-linked file of .jolt/out makes the next build build it again
    Given the setup of ENGINE-004-S14, and the shared cache doesn't hold the bin artifact of "app"
    And the user gives ".jolt/out/linux-amd64-gcc/app/bin/app" write permission and appends a byte to it
    When the user runs "jolt build app" in "ws"
    Then the client prints a warning naming the fingerprint of "app/link" as corrupt
    And "app/link" runs again, and ".jolt/out/linux-amd64-gcc/app/bin/app" holds what it produced

  @ENGINE-004-S18
  Scenario: An artifact built but not yet placed when the build is interrupted stays only in the local cache
    Given a build of "app" in "ws" whose job "lib@linux-amd64-gcc cxx.archive liblib.a" has finished while "app"'s link is running
    When the user interrupts the build before lib's artifact is placed
    Then .jolt/out has no directory for "lib"
    And a later "jolt build lib" places it from the local cache without running its jobs
