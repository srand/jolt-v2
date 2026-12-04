@DOCKER-003
Feature: Push a container image to a registry with rule.oci.push
  As a release engineer or CI pipeline
  I want a built image pushed to a registry as part of the build
  So that publishing an image is part of the same recipe as building it

  Background:
    Given the task "app.image" builds an image tagged "registry.example/app:1.0" with rule.oci.build (DOCKER-001)
    And "app/jolt.build" also contains:
      """
      task app.push {
        requires = [app.image]
        use rule.oci.push
      }
      """
    And the Docker config file of the client has credentials for "registry.example"

  @DOCKER-003-S01
  Scenario: The image is pushed under its tags
    When the user runs "jolt build app.push"
    Then one oci.push job uploads the image of "app.image" to "registry.example/app:1.0"
    And its line names the reference and the image's digest

  @DOCKER-003-S02
  Scenario: A push job runs in every build, never from the cache
    Given "jolt build app.push" succeeded
    When the user runs "jolt build app.push" again
    Then the oci.build job of "app.image" is found in the cache
    And the oci.push job runs again and uploads only what the registry doesn't have

  @DOCKER-003-S03
  Scenario: The push goes to other references than the image's tags
    Given the use block of "app.push" sets refs = ["registry.example/app:latest"]
    When the user runs "jolt build app.push"
    Then the image is pushed to "registry.example/app:latest" only

  @DOCKER-003-S04
  Scenario: Credentials are never shown
    When the user runs "jolt build -vv app.push"
    Then neither the output, the logs nor any artifact contain the password or token of "registry.example"

  @DOCKER-003-S05
  Scenario: A registry that refuses the credentials fails the build
    Given "registry.example" refuses the credentials
    When the user runs "jolt build app.push"
    Then the oci.push job fails with an error naming "registry.example/app:1.0" and saying the registry refused the credentials

  @DOCKER-003-S06
  Scenario: A push task without an image dependency is an evaluation error
    Given "app.push" requires no task with an image artifact
    When the user runs "jolt build app.push"
    Then the build fails with an evaluation error naming "app.push" and saying it requires no task with an image to push

  @DOCKER-003-S07
  Scenario: A task pushes an image it builds itself
    Given "app/jolt.build" contains:
      """
      task app.release {
        requires = [busybox]
        img = use rule.oci.build { tags = ["registry.example/app:2.0"] }
        use rule.oci.push { archive = [img.archive] }
      }
      """
    When the user runs "jolt build app.release"
    Then the oci.push job runs after the oci.build job of "app.release" and uploads its image to "registry.example/app:2.0"

  @DOCKER-003-S08
  Scenario: A task builds an image and pushes it without a result
    Given "app/jolt.build" contains:
      """
      task app.release {
        requires = [busybox]
        use rule.oci.build { tags = ["registry.example/app:2.0"] }
        use rule.oci.push
      }
      """
    When the user runs "jolt build app.release"
    Then the oci.push job runs after the oci.build job of "app.release" and uploads its image to "registry.example/app:2.0"
    And the image of "busybox" isn't pushed

  @DOCKER-003-S09
  Scenario: A task pulls an image and pushes it to another registry
    Given "mirror/jolt.build" contains:
      """
      task mirror {
        use rule.oci.pull {
          image  = "docker.io/library/busybox"
          digest = "sha256:7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c"
          name   = "busybox:1.36"
        }
        use rule.oci.push { refs = ["registry.example/busybox:1.36"] }
      }
      """
    When the user runs "jolt build mirror"
    Then the oci.push job runs after the oci.pull job of "mirror" and uploads the pulled image to "registry.example/busybox:1.36"
