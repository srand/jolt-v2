@DOCKER-004
Feature: Run a Dockerfile's RUN steps in Jolt's sandbox, each step its own cached job
  As a developer whose Dockerfiles install packages or build software with RUN
  I want rule.oci.build to run them without a container runtime, each step cached
  So that changing a late step doesn't run the earlier ones again

  Background:
    Given the task "debian" pulls "debian:12" with rule.oci.pull (DOCKER-002)
    And the machine has newuidmap, newgidmap and 65536 subordinate ids for the user
    And "app/Dockerfile" contains:
      """
      FROM debian:12
      RUN useradd -m builder
      COPY hello.sh /usr/local/bin/hello
      RUN chown builder:builder /usr/local/bin/hello && chmod 755 /usr/local/bin/hello
      """
    And "app/jolt.build" contains:
      """
      task app.image {
        requires = [debian]
        use rule.oci.build {
          tags = ["registry.example/app:1.0"]
        }
      }
      """

  @DOCKER-004-S01
  Scenario: Each RUN step runs as its own job and becomes a layer
    When the user runs "jolt build app.image"
    Then the jobs "oci.run app.image 0 line 2" and "oci.run app.image 0 line 4" run, in that order
    And the image holds the layers of "debian:12", then one layer per instruction from line 2 to line 4
    And in the image "/usr/local/bin/hello" is owned by the uid and gid of "builder" with mode 0755

  @DOCKER-004-S02
  Scenario: Changing a COPY rebuilds the steps after it only
    Given "jolt build app.image" succeeded
    When the user edits "app/hello.sh" and runs "jolt build app.image"
    Then "oci.run app.image 0 line 2" is found in the cache
    And "oci.run app.image 0 line 4" runs again

  @DOCKER-004-S03
  Scenario: A step without network can't reach the network
    Given line 2 of "app/Dockerfile" is "RUN apt-get update"
    When the user runs "jolt build app.image"
    Then "oci.run app.image 0 line 2" fails naming "app/Dockerfile" line 2 and the command's exit status
    And apt-get's output says it couldn't resolve the archive's host

  @DOCKER-004-S04
  Scenario: A task that grants caps.network gives its RUN steps network
    Given line 2 of "app/Dockerfile" is "RUN apt-get update && apt-get install -y curl"
    And the use block of rule.oci.build in "app.image" holds "use caps.network"
    When the user runs "jolt build app.image"
    Then the build succeeds and the image holds "/usr/bin/curl"
    And neither "/etc/resolv.conf" nor "/etc/hosts" of the machine is in the step's layer

  @DOCKER-004-S05
  Scenario: A cache mount is kept between builds and is not in the image
    Given the use block of rule.oci.build in "app.image" holds "use caps.network"
    And line 2 of "app/Dockerfile" is "RUN --mount=type=cache,target=/var/cache/apt apt-get update && apt-get install -y curl"
    And "jolt build app.image" succeeded
    When the user edits line 2 to install "curl wget" and runs "jolt build app.image"
    Then the step finds the packages the first build downloaded in "/var/cache/apt"
    And no file below "/var/cache/apt" is in the step's layer

  @DOCKER-004-S06
  Scenario: A secret mount reads a granted secret that never reaches the image or the fingerprint
    Given the use block of rule.oci.build in "app.image" holds "use caps.secret.npmrc"
    And line 2 of "app/Dockerfile" is "RUN --mount=type=secret,id=npmrc test -s /run/secrets/npmrc"
    When the user runs "jolt build app.image"
    Then the step succeeds
    And neither the step's layer nor its fingerprint holds the secret's value

  @DOCKER-004-S07
  Scenario: A secret mount of a secret the task doesn't grant is an error
    Given line 2 of "app/Dockerfile" is "RUN --mount=type=secret,id=npmrc cat /run/secrets/npmrc"
    And "app.image" grants no caps.secret.npmrc
    When the user runs "jolt build app.image"
    Then the build fails with an evaluation error naming the secret "npmrc", "app/Dockerfile" and line 2

  @DOCKER-004-S08
  Scenario: An ssh mount is an error
    Given line 2 of "app/Dockerfile" is "RUN --mount=type=ssh git clone git@example.org:x.git"
    When the user runs "jolt build app.image"
    Then the build fails with an evaluation error naming "app/Dockerfile", line 2 and the mount type "ssh"

  @DOCKER-004-S09
  Scenario: A machine without a subordinate uid range fails the RUN job and says why
    Given the machine has no entry for the user in "/etc/subuid"
    When the user runs "jolt build app.image"
    Then "oci.run app.image 0 line 2" fails naming "/etc/subuid", the user, and saying that RUN needs a subordinate uid range

  @DOCKER-004-S10
  Scenario: A failing RUN step fails its job with the Dockerfile's line
    Given line 4 of "app/Dockerfile" is "RUN false"
    When the user runs "jolt build app.image"
    Then "oci.run app.image 0 line 4" fails naming "app/Dockerfile", line 4 and the exit status 1
    And "oci.run app.image 0 line 2" succeeded and is cached

  @DOCKER-004-S11
  Scenario: A step for a foreign platform runs under a registered emulator
    Given the machine is linux/amd64 and has qemu-aarch64 registered with binfmt_misc with the F flag
    And the use block of rule.oci.build in "app.image" sets "platform = \"linux/arm64\"" and "debian" pulls linux/arm64
    When the user runs "jolt build app.image"
    Then the RUN steps run and the image's platform is "linux/arm64"

  @DOCKER-004-S12
  Scenario: A step for a foreign platform without an emulator fails naming the platform
    Given the machine is linux/amd64 and has no emulator registered for linux/arm64
    And the use block of rule.oci.build in "app.image" sets "platform = \"linux/arm64\"" and "debian" pulls linux/arm64
    When the user runs "jolt build app.image"
    Then "oci.run app.image 0 line 2" fails naming the platform "linux/arm64" and saying that no emulator is registered for it
