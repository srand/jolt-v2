@DOCKER-005
Feature: Build Dockerfiles that use the whole stable Dockerfile syntax, .dockerignore and squash
  As a developer with existing Dockerfiles
  I want rule.oci.build to accept the stable Dockerfile syntax
  So that I don't rewrite Dockerfiles for Jolt, and remote sources stay pinned

  Background:
    Given the task "busybox" pulls "busybox:1.36" with rule.oci.pull (DOCKER-002)
    And "app/jolt.build" contains:
      """
      task app.image {
        requires = [busybox]
        use rule.oci.build {
          tags = ["registry.example/app:1.0"]
        }
      }
      """

  @DOCKER-005-S01
  Scenario: SHELL, HEALTHCHECK and a here-document build
    Given "app/Dockerfile" contains:
      """
      FROM busybox:1.36
      SHELL ["/bin/sh", "-ec"]
      COPY <<EOF /etc/motd
      hello
      EOF
      HEALTHCHECK --interval=30s CMD wget -q -O- http://localhost/ || exit 1
      CMD echo ready
      """
    When the user runs "jolt build app.image"
    Then the image holds "/etc/motd" with the text "hello"
    And its configuration has the health check with an interval of 30 s and the command ["/bin/sh", "-ec", "echo ready"]

  @DOCKER-005-S02
  Scenario: ONBUILD triggers of a base image run in the stage that uses it
    Given the task "base.image" builds an image from "FROM busybox:1.36" and "ONBUILD COPY app.conf /etc/app.conf"
    And "app.image" requires "base.image" and "app/Dockerfile" is "FROM base.image"
    And "app/app.conf" exists
    When the user runs "jolt build app.image"
    Then the image of "app.image" holds "/etc/app.conf"

  @DOCKER-005-S03
  Scenario: ADD of a URL with a checksum is fetched by Jolt and cached by the checksum
    Given line 2 of "app/Dockerfile" is "ADD --checksum=sha256:9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08 https://files.example/test.txt /test.txt"
    And "app.image" grants no caps.network
    When the user runs "jolt build app.image"
    Then the image holds "/test.txt" with the content the URL serves

  @DOCKER-005-S04
  Scenario: ADD of a URL without a checksum is an error
    Given line 2 of "app/Dockerfile" is "ADD https://files.example/test.txt /test.txt"
    When the user runs "jolt build app.image"
    Then the build fails with an evaluation error naming "app/Dockerfile", line 2 and saying that --checksum is required

  @DOCKER-005-S05
  Scenario: ADD of a git repository not pinned to a commit is an error
    Given line 2 of "app/Dockerfile" is "ADD https://git.example/lib.git#main /src/lib"
    When the user runs "jolt build app.image"
    Then the build fails with an evaluation error naming "app/Dockerfile", line 2 and saying that the ref must be a full commit id

  @DOCKER-005-S06
  Scenario: A file .dockerignore excludes is neither an input nor in the image
    Given "app/.dockerignore" contains "*.log"
    And "app/Dockerfile" contains "FROM busybox:1.36" and "COPY . /app"
    And "jolt build app.image" succeeded
    When the user edits "app/debug.log" and runs "jolt build app.image"
    Then the oci.build job is found in the cache
    And the image holds no "/app/debug.log"

  @DOCKER-005-S07
  Scenario: COPY --exclude and --parents copy what they say
    Given "app/Dockerfile" contains "FROM busybox:1.36" and "COPY --parents --exclude=*.md docs/a/x.txt docs/a/README.md /out/"
    When the user runs "jolt build app.image"
    Then the image holds "/out/docs/a/x.txt" and no "/out/docs/a/README.md"

  @DOCKER-005-S08
  Scenario: squash merges the stage's own layers into one
    Given "app/Dockerfile" contains "FROM busybox:1.36", "COPY a.txt /a.txt" and "COPY b.txt /b.txt"
    And the use block of rule.oci.build in "app.image" sets "squash = true"
    When the user runs "jolt build app.image"
    Then the image holds the layers of "busybox:1.36" and one more layer holding "/a.txt" and "/b.txt"

  @DOCKER-005-S09
  Scenario: An ONBUILD of FROM is an error
    Given line 2 of "app/Dockerfile" is "ONBUILD FROM busybox:1.36"
    When the user runs "jolt build app.image"
    Then the build fails with an evaluation error naming "app/Dockerfile" and line 2
