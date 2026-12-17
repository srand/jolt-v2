@CACHE-002
Feature: Share artifacts between builds through the shared cache
  As a developer or CI pipeline
  I want artifacts built anywhere to be cache hits everywhere
  So that nobody rebuilds what someone else already built, without a cache problem ever failing a build

  Background:
    Given a workspace whose jolt.workspace configures the shared cache "https://cache.example:9090"
    And a task "lib" with a compile job "lib/compile"

  @CACHE-002-S01
  Scenario: An artifact uploaded by CI is a hit for a developer
    Given a CI client with a read+write token has built "lib"
    When a developer with a read-only token runs "jolt build lib" with an empty local cache
    Then "lib/compile" isn't executed
    And its artifact is downloaded from the shared cache

  @CACHE-002-S02
  Scenario: A developer's build is never uploaded
    Given a developer client with a read-only token
    When the developer runs "jolt build lib" and "lib/compile" is executed
    Then its artifact is stored in the developer's local cache
    And the shared cache receives no upload from that client

  @CACHE-002-S03
  Scenario: A request without a valid token is refused
    When a request reaches the shared cache with a revoked token
    Then the shared cache refuses it

  @CACHE-002-S04
  Scenario: The build waits for its uploads before the client exits
    Given a CI client with a read+write token
    And uploading the artifact of "lib/compile" takes 20 seconds
    When the CI client runs "jolt build lib"
    Then the client exits only after the upload has finished
    And the artifact is a hit for the next build on another machine

  @CACHE-002-S05
  Scenario: A failed upload warns without failing the build
    Given a CI client with a read+write token
    And the shared cache refuses the upload of "lib/compile" because it is out of space
    When the CI client runs "jolt build lib"
    Then the client prints a warning naming "lib/compile" and the reason
    And the command exits with exit code 0

  @CACHE-002-S06
  Scenario: The server refuses an upload whose files don't match their hashes
    Given a worker uploads the artifact of "lib/compile" and one file is damaged in transit
    When the server checks the upload
    Then it refuses the whole upload
    And a lookup of that fingerprint misses

  @CACHE-002-S07
  Scenario: A second upload of the same fingerprint changes nothing
    Given the shared cache holds the artifact of "lib/compile"
    When another worker uploads an artifact under the same fingerprint
    Then the upload counts as succeeded
    And the stored artifact is unchanged

  @CACHE-002-S08
  Scenario: The shared cache evicts the least recently used unheld artifacts
    Given the shared cache's storage is on a 10 TiB file system with no configured size limit
    And it holds 8 TiB, the size limit
    When a new artifact is uploaded
    Then it evicts the least recently used artifacts that no build holds until it holds at most 8 TiB

  @CACHE-002-S09
  Scenario: A held artifact isn't evicted
    Given a build's lookup has hit the artifact of "lib/compile" and holds it
    And the artifact is the least recently used one in a full shared cache
    When a new artifact is uploaded
    Then the artifact of "lib/compile" is still in the shared cache

  @CACHE-002-S10
  Scenario: An unreachable shared cache costs speed, not the build
    Given the shared cache doesn't answer
    When the user runs "jolt build lib"
    Then the client prints exactly one warning naming "https://cache.example:9090"
    And "lib/compile" is executed
    And the build ends as succeeded

  @CACHE-002-S11
  Scenario: The client tries the shared cache again after 30 seconds
    Given the shared cache stopped answering during a build and the client printed its warning
    And the shared cache answers again 10 seconds later
    When 30 seconds have passed since the client marked it unreachable
    Then the client's next lookup goes to the shared cache
    And the client prints one line saying the shared cache is reachable again

  @CACHE-002-S12
  Scenario: A refused token makes the shared cache unreachable
    Given the client's token was revoked on the shared cache
    When the user runs "jolt build app"
    Then the build looks up artifacts only in the local cache and succeeds
    And the client prints exactly one warning naming "https://cache.example:9090" and saying the token was refused
    And the warning doesn't contain the token

  @CACHE-002-S13
  Scenario: A file corrupted in the shared cache's storage is never served
    Given the shared cache holds the artifact of "lib" and one of its files was changed on the server's disk
    When a client looks up and downloads that artifact
    Then the server answers as if it didn't hold it
    And the client builds "lib" again

  @CACHE-002-S14
  Scenario: The shared cache evicts when its file system runs low on free space
    Given the shared cache's storage is on a 100 GiB file system with no configured size limit or minimum free space
    And the cache holds 20 GiB and other files on that file system use 75 GiB, leaving 5 GiB free
    When a 1 GiB artifact is uploaded
    Then the cache evicts the least recently used artifacts that no build holds until at least 10 GiB is free
    And the upload succeeds

  @CACHE-002-S15
  Scenario: An upload that doesn't fit in the minimum free space is refused
    Given the shared cache's storage is on a 100 GiB file system with min_free = 10 GiB
    And other files on that file system leave 9 GiB free and every artifact in the cache is held by a build
    When a worker uploads the artifact of "lib/compile"
    Then the upload is refused with an error saying the shared cache is out of space
    And a lookup of that artifact misses
    And the worker prints a warning naming "lib/compile" and the job still succeeds
