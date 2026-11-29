@DOCKER-001
Feature: Build a container image from a Dockerfile with rule.docker.build
  As a developer who ships software as container images
  I want images built from a Dockerfile inside Jolt's sandbox
  So that an image is cached and rebuilt exactly when its inputs change

  Background:
    Given the task "busybox" pulls "busybox:1.36" with rule.docker.pull (DOCKER-002)
    And "app/Dockerfile" contains "FROM busybox:1.36" and "COPY hello.sh /hello.sh"
    And "app/jolt.build" contains:
      """
      task app.image {
        requires = [busybox]
        use rule.docker.build {
          tags = ["registry.example/app:1.0"]
        }
      }
      """

  @DOCKER-001-S01
  Scenario: The image is built in the sandbox and published as an OCI archive
    When the user runs "jolt build app.image"
    Then one docker.build job runs buildah in its sandbox, without network
    And the image artifact of "app.image" holds an OCI image archive tagged "registry.example/app:1.0", with its digest

  @DOCKER-001-S02
  Scenario: Building again with the same inputs finds the image in the cache
    Given "jolt build app.image" succeeded
    When the user runs "jolt build app.image" again
    Then the docker.build job is found in the cache

  @DOCKER-001-S03
  Scenario: Editing a file of the context builds the image again with another digest
    Given "jolt build app.image" succeeded
    When the user edits "app/hello.sh" and runs "jolt build app.image"
    Then the docker.build job runs and the image's digest changes

  @DOCKER-001-S04
  Scenario: The same inputs give the same digest
    Given "jolt build app.image" succeeded and its artifact was removed from every cache
    When the user runs "jolt build app.image" again
    Then the new image has the same digest as before

  @DOCKER-001-S05
  Scenario: A FROM image no dependency provides is an error
    Given "app/Dockerfile" line 1 is "FROM alpine:3.20" and no dependency of "app.image" provides "alpine:3.20"
    When the user runs "jolt build app.image"
    Then the build fails with an error naming "alpine:3.20", "app/Dockerfile" line 1 and saying no dependency provides it

  @DOCKER-001-S06
  Scenario: A RUN step has no network
    Given "app/Dockerfile" also has "RUN wget http://example.com/x"
    When the user runs "jolt build app.image"
    Then the docker.build job fails and its output shows that wget couldn't reach the network

  @DOCKER-001-S07
  Scenario: Build options reach the builder
    Given the use block of "app.image" also sets buildargs = { VERSION = "1.0" }, labels = { team = "infra" }, target = "runtime" and platform = "linux/arm64"
    When the user runs "jolt build app.image"
    Then buildah runs with --build-arg VERSION=1.0, --label team=infra, --target runtime and --platform linux/arm64

  @DOCKER-001-S08
  Scenario: A compressed archive
    Given the use block of "app.image" also sets compression = "gz"
    When the user runs "jolt build app.image"
    Then the image artifact's archive is "app.image.oci.tar.gz"

  @DOCKER-001-S09
  Scenario: An extracted root file system instead of an archive
    Given the use block of "app.image" also sets extract = true
    When the user runs "jolt build app.image"
    Then the image artifact holds the directory "rootfs/" with "/hello.sh" and the files of busybox, and no archive

  @DOCKER-001-S10
  Scenario: An image built by another task is a base image
    Given the task "app.base" builds an image tagged "app-base:1" with rule.docker.build
    And "app/Dockerfile" line 1 is "FROM app-base:1" and "app.image" requires "app.base"
    When the user runs "jolt build app.image"
    Then the image of "app.image" is built on the image of "app.base"

  @DOCKER-001-S11
  Scenario: A Dockerfile given as text
    Given the use block of "app.image" sets source to the two lines "FROM busybox:1.36" and "CMD [\"true\"]"
    When the user runs "jolt build app.image"
    Then the image is built from that text, and "app/Dockerfile" isn't read

  @DOCKER-001-S12
  Scenario: A RUN step reaches the network when the use block grants caps.network
    Given "app/Dockerfile" also has "RUN wget http://example.com/x"
    And the use block of "app.image" also has use caps.network
    When the user runs "jolt build app.image"
    Then the docker.build job reaches example.com and the image is built
