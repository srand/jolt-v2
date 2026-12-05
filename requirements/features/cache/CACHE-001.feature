@CACHE-001
Feature: Store artifacts in a local cache shared by every build of the user
  As a developer
  I want one local cache for all my builds and checkouts
  So that I get hits everywhere without filling my disk or trusting a corrupt artifact

  Background:
    Given a Linux machine whose user "alice" has no XDG_CACHE_HOME set
    And a task "lib" with a compile job "lib/compile"

  @CACHE-001-S01
  Scenario: The local cache is per user and private
    When alice runs "jolt build lib"
    Then the artifact of "lib/compile" is stored under "~/.cache/jolt"
    And "~/.cache/jolt" has mode 0700

  @CACHE-001-S02
  Scenario: Two checkouts share hits
    Given alice has built "lib" in the checkout "/home/alice/ws1"
    When alice runs "jolt build lib" in a second checkout "/home/alice/ws2" of the same commit
    Then "lib/compile" isn't executed

  @CACHE-001-S03
  Scenario: A crash while storing leaves no partial artifact
    Given the client is killed while storing the artifact of "lib/compile"
    When alice runs "jolt build lib" again
    Then the lookup for "lib/compile" misses
    And "lib/compile" is executed and its artifact is stored completely

  @CACHE-001-S04
  Scenario: Two builds storing the same artifact keep one copy
    When two builds store the artifact of "lib/compile" at the same time
    Then the local cache holds exactly one copy of it
    And both builds succeed

  @CACHE-001-S05
  Scenario Outline: The default size limit is 10% of the disk, at most 100 GiB
    Given the file system holding "~/.cache/jolt" is <size>
    When the local cache is opened with no configured size limit
    Then the local cache's size limit is <limit>

    Examples:
      | size    | limit   |
      | 500 GiB | 50 GiB  |
      | 2 TiB   | 100 GiB |

  @CACHE-001-S06
  Scenario: The least recently used artifacts are evicted first
    Given the local cache's size limit is 10 GiB and it holds 10 GiB
    And the artifact "old" was last used a week ago and "recent" an hour ago
    When a new 1 GiB artifact is stored
    Then "old" is evicted before "recent"
    And the local cache holds at most 10 GiB

  @CACHE-001-S07
  Scenario: A held artifact is never evicted
    Given a running build holds the artifact "needed"
    And "needed" is the least recently used artifact in a full local cache
    When a new artifact is stored
    Then "needed" is still in the local cache

  @CACHE-001-S08
  Scenario: A corrupt artifact is removed and rebuilt
    Given the artifact of "lib/compile" is in the local cache and not in the shared cache
    And one of its files has been changed on disk
    When a job that reads it is staged
    Then the client prints a warning naming the fingerprint of "lib/compile"
    And the artifact is no longer in the local cache
    And after its requeue limit the job fails with an error naming the corrupt artifact
    And the next "jolt build lib" executes "lib/compile"

  @CACHE-001-S09
  Scenario: A corrupt artifact is replaced from the shared cache
    Given the artifact of "lib/compile" is corrupt in the local cache and intact in the shared cache
    When a job that reads it is staged
    Then the job returns to ready and is staged with the copy from the shared cache
    And the job succeeds

  @CACHE-001-S10
  Scenario: Running out of disk space fails the job
    Given the disk holding the local cache has 100 MiB free and no artifact can be evicted
    When "lib/compile" succeeds with a 1 GiB artifact
    Then "lib/compile" fails with an error naming "~/.cache/jolt" and the space needed
    And no partial file of the artifact remains
    And the command exits with exit code 1

  @CACHE-001-S11
  Scenario: Staging an unchanged artifact again reads none of its files
    Given the artifact of "lib/compile" holds 10,000 files in the local cache
    And a job that reads it has been staged once
    When a second job that reads it is staged
    Then the local cache reads no content of the artifact's files
    And the second job succeeds

  @CACHE-001-S12
  Scenario: A staged file changed in place is found the next time it is staged
    Given the artifact of "lib/compile" is in the local cache and not in the shared cache
    And a job that reads it has been staged once
    And one of its files has then been overwritten in place with other bytes of the same size
    When a job that reads it is staged again
    Then the client prints a warning naming the fingerprint of "lib/compile"
    And the artifact is no longer in the local cache

  @CACHE-001-S13
  Scenario: An unused image root is evicted like an artifact
    Given the local cache holds the root of an image that no job has used for a week, and artifacts used since
    And it is over its size limit
    When a build stores a new artifact
    Then the image root is evicted before the artifacts used after it, and a root that a running job uses is kept

  @CACHE-001-S14
  Scenario: A staging directory left by a killed build is removed when the cache is opened
    Given a build was killed with SIGKILL while "lib/compile" was staged, so its staging directory is left in "~/.cache/jolt/jobs"
    When alice runs "jolt build lib" again
    Then that staging directory no longer exists

  @CACHE-001-S15
  Scenario: The staging directory of a job that another build runs is kept
    Given another build is running "lib/compile", whose staging directory is in "~/.cache/jolt/jobs"
    When alice runs "jolt build app" at the same time
    Then the staging directory of "lib/compile" still exists
    And "lib/compile" succeeds in the other build

  @CACHE-001-S16
  Scenario: A worker's staging directory left by a killed worker is removed when the cache is opened
    Given a worker whose cache directory is "/var/cache/jolt" was killed while it staged a job, leaving its staging directory in "/var/cache/jolt/worker/jobs"
    When the worker starts again
    Then that staging directory no longer exists

  @CACHE-001-S17
  Scenario: An artifact's files in the local cache have no write permission, and placing them by hard link doesn't hash them again
    Given alice's workspace and "~/.cache/jolt" are on one ext4 file system, and "jolt build lib" succeeded
    When alice runs "jolt build lib" again
    Then every file of the artifact of "lib/compile" in "~/.cache/jolt" has no write permission for anyone
    And Jolt reads none of those files' content to place them in .jolt/out
