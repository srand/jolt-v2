@DOCKER-006
Feature: Build one image for several platforms as an image index with oci.platforms
  As a developer who ships images for several architectures
  I want one task to build them into one image index
  So that a registry serves each platform its own image

  Background:
    Given the task "busybox" pulls the index of "busybox:1.36" with rule.oci.pull and platforms ["linux/amd64", "linux/arm64"] (DOCKER-002)
    And "app/Dockerfile" contains:
      """
      FROM busybox:1.36
      ARG TARGETARCH
      COPY hello-${TARGETARCH} /hello
      """
    And "app/hello-amd64" and "app/hello-arm64" exist
    And "app/jolt.build" contains:
      """
      task app.image {
        requires = [busybox]
        use rule.oci.build {
          tags      = ["registry.example/app:1.0"]
          platforms = ["linux/amd64", "linux/arm64"]
        }
      }
      """

  @DOCKER-006-S01
  Scenario: One task builds an image index with one image per platform
    When the user runs "jolt build app.image"
    Then the jobs "oci.build app.image 0 linux/amd64" and "oci.build app.image 0 linux/arm64" run
    And the image artifact of "app.image" holds an image index with an image for "linux/amd64" holding "/hello" from "hello-amd64" and one for "linux/arm64" holding "/hello" from "hello-arm64"

  @DOCKER-006-S02
  Scenario: Changing a file of one platform builds that platform's image only
    Given "jolt build app.image" succeeded
    When the user edits "app/hello-arm64" and runs "jolt build app.image"
    Then "oci.build app.image 0 linux/amd64" is found in the cache
    And "oci.build app.image 0 linux/arm64" runs again and the index's digest changes

  @DOCKER-006-S03
  Scenario: A base image that has no image for a platform is an error
    Given "busybox" pulls only "linux/amd64"
    When the user runs "jolt build app.image"
    Then the build fails with an evaluation error naming "busybox:1.36", "linux/arm64", "app/Dockerfile" line 1 and the platform "linux/amd64" that "busybox" provides

  @DOCKER-006-S04
  Scenario: Setting both platform and platforms is an error
    Given the use block of rule.oci.build in "app.image" also sets "platform = \"linux/amd64\""
    When the user runs "jolt build app.image"
    Then the build fails with an evaluation error naming "app.image", "platform" and "platforms"

  @DOCKER-006-S05
  Scenario: BUILDPLATFORM is the configuration's platform, not the machine's
    Given "app/Dockerfile" contains "FROM --platform=$BUILDPLATFORM busybox:1.36 AS tools" and "ARG BUILDPLATFORM" and "RUN echo $BUILDPLATFORM > /build.txt"
    And the task is built in the configuration linux-amd64-gcc
    When the user runs "jolt build app.image"
    Then "/build.txt" of the stage "tools" holds "linux/amd64" for both platforms' images

  @DOCKER-006-S06
  Scenario: Pushing an index pushes every platform's image and the index
    Given the task "app.push" requires "app.image" and uses rule.oci.push with refs ["registry.example/app:1.0"]
    When the user runs "jolt build app.push"
    Then the registry serves "registry.example/app:1.0" as an index with the images for "linux/amd64" and "linux/arm64"

  @DOCKER-006-S07
  Scenario: One machine with an emulator builds RUN steps for every platform of the index
    Given the machine is linux/amd64 and has qemu-aarch64 registered with binfmt_misc with the F flag
    And "app/Dockerfile" also holds "RUN uname -m > /arch"
    When the user runs "jolt build app.image" with no workers
    Then the build succeeds
    And "/arch" holds "x86_64" in the image for "linux/amd64" and "aarch64" in the image for "linux/arm64"
