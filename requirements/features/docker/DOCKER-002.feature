@DOCKER-002
Feature: Pull a container image pinned by its digest with rule.oci.pull
  As a developer who builds container images
  I want base images fetched by Jolt and pinned by their digest
  So that an image build never depends on what a registry serves today

  Background:
    Given "base/jolt.build" contains:
      """
      task busybox {
        use rule.oci.pull {
          image  = "docker.io/library/busybox"
          digest = "sha256:7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c"
          name   = "busybox:1.36"
        }
      }
      """

  @DOCKER-002-S01
  Scenario: The image is fetched and published as an OCI archive
    When the user runs "jolt build busybox"
    Then one oci.pull job fetches the manifest and layers of "docker.io/library/busybox" for linux/amd64
    And the image artifact of "busybox" holds an OCI image archive, with the name "busybox:1.36" and the digest of its manifest

  @DOCKER-002-S02
  Scenario: A pulled image is found in the cache and not fetched again
    Given "jolt build busybox" succeeded
    When the user runs "jolt build busybox" again
    Then the oci.pull job is found in the cache and no request is sent to the registry

  @DOCKER-002-S03
  Scenario: A registry that serves another digest fails the job
    Given the registry serves a manifest whose digest differs from the task's digest
    When the user runs "jolt build busybox"
    Then the oci.pull job fails with an error naming the image, the expected digest and the digest received
    And nothing is published

  @DOCKER-002-S04
  Scenario: An index without the requested platform fails the job
    Given the digest names an image index with linux/arm64 only
    When the user runs "jolt build busybox"
    Then the oci.pull job fails with an error naming the image, the platform linux/amd64 and the platforms the index has

  @DOCKER-002-S05
  Scenario: A malformed digest is an evaluation error
    Given the use block of "busybox" sets digest = "latest"
    When the user runs "jolt build busybox"
    Then the build fails with an evaluation error naming oci.digest, the value "latest" and its location

  @DOCKER-002-S06
  Scenario: The same task pulls an image and builds on it
    Given the task "app.image" has base = use rule.oci.pull { image = "docker.io/library/busybox"  digest = "sha256:0d0f1a6e5c8d2b7f9e4a3c6b1d8e7f2a5c9b4d3e6f1a0b7c8d9e2f3a4b5c6d7e"  name = "busybox:1.36" }
    And then use rule.oci.build on a Dockerfile "FROM busybox:1.36"
    When the user runs "jolt build app.image"
    Then the pull job runs first, and the build uses the pulled image without pulling anything

  @DOCKER-002-S07
  Scenario: A second unassigned pull replaces the first as the task's image
    Given the configuration of the task "bases" is for linux/amd64
    And "bases" has an unassigned use rule.oci.pull that sets image, digest and platform = "linux/arm64"
    And then a second unassigned use rule.oci.pull that sets image and digest of another image and no platform
    When the user runs "jolt build bases"
    Then the image artifact of "bases" is the second pull's image, which its job fetches under its own digest for linux/amd64
    And the second pull doesn't take the digest, name or platform that the first provided as oci.digest, oci.name and oci.platform
    And the first pull's job produces no part of a requested artifact, so it isn't needed and doesn't run

  @DOCKER-002-S08
  Scenario: A later image build gets the platform a pull provided
    Given the configuration of the task "app.image" is for linux/amd64
    And "app.image" has an unassigned use rule.oci.pull with platform = "linux/arm64" and name = "busybox:1.36"
    And then use rule.oci.build on a Dockerfile "FROM busybox:1.36", without platform
    When the user runs "jolt build app.image"
    Then the image of "app.image" is built for linux/arm64

  @DOCKER-002-S09
  Scenario: Pulling an index for several platforms keeps one image per platform
    Given "busybox/jolt.build" holds a task "busybox" whose use block of rule.oci.pull sets the digest of the image index of "busybox:1.36" and "platforms = [\"linux/amd64\", \"linux/arm64\"]"
    When the user runs "jolt build busybox"
    Then the image artifact of "busybox" holds an image index with the images for "linux/amd64" and "linux/arm64", and its digest is the digest of the index Jolt writes of those images, in the order platforms lists them, not the pinned digest of the registry's index
