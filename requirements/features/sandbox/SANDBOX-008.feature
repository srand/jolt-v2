@SANDBOX-008
Feature: Run a configuration's jobs inside an OCI image with root
  As a developer who needs a fixed build or test environment, such as Python with pytest
  I want a configuration whose jobs run with an image's root filesystem as /
  So that its tools come from the image on every machine, with nothing installed

  Background:
    Given the task "py.env" pulls an image with Python 3.12 and pytest with rule.oci.pull (DOCKER-002)
    And "jolt.workspace" has:
      """
      config py-env {
        os        = "linux"
        arch      = "amd64"
        toolchain = "gcc"
        root      = task py.env
      }
      """
    And "rules/py.rules" has rule py.test, whose job runs ${host.python3} -m pytest against the program of its dependency
    And the task "app" builds a program with rule.cxx.executable in the configuration "linux-amd64-gcc"
    And "tests/jolt.build" has:
      """
      task test {
        use config.py-env
        requires = [app@linux-amd64-gcc]
        use rule.py.test
      }
      """

  @SANDBOX-008-S01
  Scenario: A job of the configuration runs inside the image
    When the user runs "jolt build test"
    Then the job of "test" runs with the root filesystem of the image of "py.env" as /, read-only
    And it runs the image's python3 and pytest, found on the image's PATH, against the program of "app" staged at its usual path

  @SANDBOX-008-S02
  Scenario: A program built in another configuration is used from the image
    When the user runs "jolt build test"
    Then "app" is built in "linux-amd64-gcc", outside the image, and its program is read by the job of "test"

  @SANDBOX-008-S03
  Scenario: The image's digest identifies the environment
    Given "jolt build test" succeeded
    When "py.env" is changed to pull an image of another digest and the user runs "jolt build test"
    Then the job of "test" runs again, and the jobs of "app" are found in the cache

  @SANDBOX-008-S04
  Scenario: The configuration's toolchain is found inside the image
    Given the image of "py.env" has gcc 13 at /usr/bin/gcc and the task "ext" compiles C in the configuration "py-env"
    When the user runs "jolt build ext@py-env"
    Then the compiles of "ext" run the image's /usr/bin/gcc, and its identity is the image's digest with the driver's path and version

  @SANDBOX-008-S05
  Scenario: A root task without an image is an error
    Given the configuration "py-env" sets root = task app
    When the user runs "jolt build test"
    Then the build fails with an evaluation error naming the configuration "py-env", the task "app" and saying it publishes no image

  @SANDBOX-008-S06
  Scenario: An image for another platform is an error
    Given the image of "py.env" is for linux/arm64 and the configuration "py-env" is for linux/amd64
    When the user runs "jolt build test"
    Then the build fails with an error naming the configuration, the image's platform and the configuration's

  @SANDBOX-008-S07
  Scenario: An extracted image can't be a root
    Given the task "py.env" builds its image with rule.oci.build and extract = true
    When the user runs "jolt build test"
    Then the build fails with an error naming the configuration "py-env" and the task "py.env", saying its image has no archive and is published as rootfs/ (rule.oci.build with extract = true)

  @SANDBOX-008-S08
  Scenario: A job Jolt performs itself runs as Jolt, not in the image
    Given the task "data" in the configuration "py-env" downloads a file with rule.http.get (DOWNLOAD-001)
    When the user runs "jolt build data@py-env"
    Then the http job is performed by Jolt on the client's machine, outside the image of "py.env", as in any configuration

  @SANDBOX-008-S09
  Scenario: LANG and TZ come from the image
    Given the image of "py.env" sets LANG=en_US.UTF-8 in its ENV and doesn't set TZ
    When the user runs "jolt build test"
    Then the job of "test" runs with LANG=en_US.UTF-8 and TZ=UTC

  @SANDBOX-008-S10
  Scenario: A job in an image sees the image's users and groups
    Given the image of "py.env" has an /etc/passwd that lists the users root and app
    And the job of "test" reads /etc/passwd
    When the user runs "jolt build test"
    Then it reads the image's /etc/passwd with root and app, not one that lists only jolt

  @SANDBOX-008-S11
  Scenario: A worker uses the drivers the client found inside the image
    Given the image of "py.env" has gcc 13 at /opt/gcc/bin/gcc and the task "ext" compiles C in the configuration "py-env"
    When the user runs "jolt build --remote ext@py-env"
    Then each compile's description names the C/C++ toolchain gcc with the drivers "/opt/gcc/bin/gcc", "/opt/gcc/bin/g++" and its archiver, as the client found them
    And the worker runs those drivers inside the image, without looking them up itself

  @SANDBOX-008-S12
  Scenario: A job in an image without its C/C++ toolchain fails on a worker
    Given a worker is given a compile of "ext" in the image of "py.env" whose description names no C/C++ toolchain, as a client of another Jolt version sends it
    When the worker stages the job
    Then the job fails with an error naming the job and the image's digest
