@K8S-004
Feature: Pin the images that manifests name to the digests of the images the build pulls or builds, with rule.k8s.images
  As a developer who builds container images and deploys them with Kubernetes
  I want manifests that name each image by the digest this build produced
  So that the cluster runs exactly what was built and tested

  Background:
    Given task "app.image" builds an image with rule.oci.build and tags ["registry.example/app:1.0"], whose digest is "sha256:aaaa…" (64 hex characters)
    And task "redis" pulls "docker.io/library/redis" with rule.oci.pull, name "redis:7.4" and digest "sha256:bbbb…"
    And "deploy/deployment.yaml" holds a Deployment with containers whose images are "registry.example/app:1.0" and "redis:7.4", and an init container whose image is "busybox:1.36"
    And "deploy/jolt.build" contains:
      """
      task app.release {
        requires = [app.image, redis]
        use rule.k8s.manifests { files = ["deployment.yaml"] }
        use rule.k8s.images
      }
      """

  @K8S-004-S01
  Scenario: Built and pulled images are replaced by their digests
    When the user runs "jolt build app.release"
    Then the manifests artifact of "app.release" names the images "registry.example/app:1.0@sha256:aaaa…" and "docker.io/library/redis:7.4@sha256:bbbb…"
    And every other line of the Deployment, comments included, is as it was in "deploy/deployment.yaml"

  @K8S-004-S02
  Scenario: An unmatched image is a warning, or an error with strict
    When the user runs "jolt build app.release"
    Then the job's line is followed by a warning naming "busybox:1.36", the Deployment and the field "spec.template.spec.initContainers[0].image"
    And with k8s.strict = true the same build fails with an error naming them

  @K8S-004-S03
  Scenario: A repository override writes the repository the image was pushed to
    Given the use block sets repositories = {"registry.example/app:1.0": "prod.example/team/app"}
    When the user runs "jolt build app.release"
    Then the container's image is "prod.example/team/app:1.0@sha256:aaaa…"

  @K8S-004-S04
  Scenario: A rebuilt image with a new digest changes the manifests; one with the same digest doesn't
    Given "jolt build app.release" succeeded
    When the user changes a file that app.image copies and runs "jolt build app.release"
    Then the k8s.images job runs again and the manifests name the new digest
    And when a rebuild of app.image gives the same digest, the k8s.images job is found in the cache

  @K8S-004-S05
  Scenario: An image already pinned by digest is left as it is
    Given the redis container's image in "deploy/deployment.yaml" is "redis@sha256:cccc…"
    When the user runs "jolt build app.release"
    Then the redis container's image is still "redis@sha256:cccc…"

  @K8S-004-S06
  Scenario: No dependency with an image is an evaluation error
    Given "app.release" sets requires = []
    When the user runs "jolt build app.release"
    Then evaluation fails with an error naming "app.release" and saying no direct dependency has an image artifact
