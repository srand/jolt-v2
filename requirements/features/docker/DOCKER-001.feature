@DOCKER-001
Feature: Build a container image from a Dockerfile with rule.oci.build
  As a developer who ships software as container images
  I want images assembled by Jolt from a Dockerfile, without a container runtime
  So that an image is cached and rebuilt exactly when its inputs change

  Background:
    Given the task "busybox" pulls "busybox:1.36" with rule.oci.pull (DOCKER-002)
    And "app/Dockerfile" contains "FROM busybox:1.36" and "COPY hello.sh /hello.sh"
    And "app/jolt.build" contains:
      """
      task app.image {
        requires = [busybox]
        use rule.oci.build {
          tags = ["registry.example/app:1.0"]
        }
      }
      """

  @DOCKER-001-S01
  Scenario: Jolt assembles the image and publishes it as an OCI archive
    When the user runs "jolt build app.image"
    Then one oci.build job assembles the image from the layers of "busybox:1.36" and one layer holding "/hello.sh", and runs no command
    And the image artifact of "app.image" holds an OCI image archive tagged "registry.example/app:1.0", with its digest

  @DOCKER-001-S02
  Scenario: Building again with the same inputs finds the image in the cache
    Given "jolt build app.image" succeeded
    When the user runs "jolt build app.image" again
    Then the oci.build job is found in the cache

  @DOCKER-001-S03
  Scenario: Editing a file of the context builds the image again with another digest
    Given "jolt build app.image" succeeded
    When the user edits "app/hello.sh" and runs "jolt build app.image"
    Then the oci.build job runs and the image's digest changes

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

  @DOCKER-001-S07
  Scenario: Build options reach the builder
    Given the use block of "app.image" also sets buildargs = { VERSION = "1.0" }, labels = { team = "infra" }, target = "runtime" and platform = "linux/arm64"
    When the user runs "jolt build app.image"
    Then the image is the stage "runtime", for linux/arm64, with the label team=infra, and ARG VERSION is 1.0 in the Dockerfile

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
    Given the task "app.base" builds an image tagged "app-base:1" with rule.oci.build
    And "app/Dockerfile" line 1 is "FROM app-base:1" and "app.image" requires "app.base"
    When the user runs "jolt build app.image"
    Then the image of "app.image" is built on the image of "app.base"

  @DOCKER-001-S11
  Scenario: A Dockerfile given as text
    Given the use block of "app.image" sets source to the two lines "FROM busybox:1.36" and "CMD [\"true\"]"
    When the user runs "jolt build app.image"
    Then the image is built from that text, and "app/Dockerfile" isn't read

  @DOCKER-001-S13
  Scenario: An instruction outside the stable Dockerfile syntax is an evaluation error
    Given line 3 of "app/Dockerfile" is "RUN --network=host wget -O /x https://files.example/x"
    When the user runs "jolt build app.image"
    Then the build fails with an evaluation error naming "app/Dockerfile", line 3 and "--network=host"

  @DOCKER-001-S14
  Scenario: Independent stages are built in parallel
    Given "app/Dockerfile" has the stages "docs" and "assets", each FROM busybox:1.36, and a final stage FROM scratch that copies from both with COPY --from
    When the user runs "jolt build app.image"
    Then the oci.build jobs of "docs" and "assets" can run at the same time
    And the final stage's job runs after both and publishes the image

  @DOCKER-001-S15
  Scenario: Only the stages whose inputs changed are built again
    Given "jolt build app.image" succeeded with the stages of S14
    When the user edits a file that only the stage "docs" copies and runs "jolt build app.image"
    Then the jobs of "docs" and of the final stage run, and the job of "assets" is found in the cache

  @DOCKER-001-S16
  Scenario: A layer entry below a link inside rootfs goes through the link
    Given a pulled image whose first layer holds the directory "usr/lib" and the link "lib" with target "usr/lib", and whose second layer holds "lib/libx.so"
    And the task "base" uses rule.oci.build with extract = true on a Dockerfile "FROM" that image
    When the user runs "jolt build base"
    Then rootfs/ holds "usr/lib/libx.so", and "lib" is still a symbolic link with target "usr/lib"

  @DOCKER-001-S17
  Scenario: A layer entry below a link that leads outside rootfs fails the job
    Given a pulled image whose first layer holds the link "a" with target "../../outside", and whose second layer holds "a/evil"
    And the task "base" uses rule.oci.build with extract = true on a Dockerfile "FROM" that image
    When the user runs "jolt build base"
    Then the build fails with an error naming the job of "base", the second layer's digest, the entry "a/evil" and the link "a"
    And nothing is written outside rootfs/

  @DOCKER-001-S18
  Scenario Outline: The image archive is compressed as compression says
    Given the task "app" uses rule.oci.build with compression = "<compression>"
    When the user runs "jolt build app"
    Then the field archive of its image artifact is "app.oci.tar.<compression>", which decompresses with <tool> to the image's OCI archive

    Examples:
      | compression | tool  |
      | bz2         | bzip2 |
      | xz          | xz    |
      | zst         | zstd  |
      | lz4         | lz4   |

  @DOCKER-001-S19
  Scenario: A task that pulls and builds publishes the built image
    Given the task "app.image" has base = use rule.oci.pull for "busybox:1.36" and then use rule.oci.build on a Dockerfile "FROM busybox:1.36"
    When the user runs "jolt build app.image"
    Then the image artifact of "app.image" holds the archive and digest of the built image, not of the pulled one

  @DOCKER-001-S20
  Scenario: Two dependencies with images of the same name are an error
    Given the task "busybox.old" also pulls an image with name "busybox:1.36", and "app.image" requires both "busybox" and "busybox.old"
    When the user runs "jolt build app.image"
    Then the build fails with an evaluation error naming "busybox:1.36" and the tasks "busybox" and "busybox.old"

  @DOCKER-001-S21
  Scenario: The build context is a tree that a rule of the same task assembles
    Given the task "app" uses rule.cxx.executable and its bin artifact has the program "app"
    And "app/jolt.build" contains:
      """
      task app.image {
        requires = [busybox, app]
        t = use rule.tree {
          files = {
            "Dockerfile" = "Dockerfile",
            "bin/app" = app.bin.program,
          }
        }
        use rule.oci.build {
          context = t.dir
          source = "Dockerfile"
        }
      }
      """
    And "app/Dockerfile" contains "FROM busybox:1.36" and "COPY bin/app /usr/bin/app"
    When the user runs "jolt build app.image"
    Then the oci.build job waits for the tree job and copies "bin/app" from the tree into a layer at "/usr/bin/app"
    And after the program of "app" changes, the tree job and the oci.build job run again
