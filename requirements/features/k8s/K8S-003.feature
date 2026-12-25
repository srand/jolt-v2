@K8S-003
Feature: Build a Kustomize overlay into a manifests artifact with rule.kustomize.build, offline in a sandboxed job
  As a developer who keeps a base and per-environment overlays with Kustomize
  I want each overlay built into a cached manifests artifact from workspace files only
  So that the manifests of every environment are reproducible build outputs

  Background:
    Given "deploy/base/kustomization.yaml" lists "deployment.yaml" as a resource
    And "deploy/overlays/prod/kustomization.yaml" names "../../base" as a resource and sets replicas of "app" to 3
    And "deploy/overlays/prod/jolt.build" contains:
      """
      task app.prod {
        use rule.kustomize.build {
          inputs = glob("../../base/**") + glob("**")
        }
      }
      """

  @K8S-003-S01
  Scenario: The overlay is built with its base
    When the user runs "jolt build app.prod"
    Then one kustomize.build job runs "kustomize build deploy/overlays/prod"
    And the manifests artifact of "app.prod" holds the Deployment "app" with replicas 3

  @K8S-003-S02
  Scenario: A file left out of inputs isn't readable
    Given the use block sets inputs = glob("**")
    When the user runs "jolt build --audit app.prod"
    Then the build fails with the sandbox's error naming "deploy/base/kustomization.yaml"

  @K8S-003-S03
  Scenario: A remote resource fails the job, since it has no network
    Given "deploy/overlays/prod/kustomization.yaml" also names "https://github.com/example/config//base?ref=v1" as a resource
    When the user runs "jolt build app.prod"
    Then the build fails and the job's line is followed by kustomize's error naming the URL

  @K8S-003-S04
  Scenario: Editing the base builds the overlay again
    Given "jolt build app.prod" succeeded
    When the user edits "deploy/base/deployment.yaml" and runs "jolt build app.prod"
    Then the kustomize.build job runs again

  @K8S-003-S05
  Scenario: A directory without a kustomization is an evaluation error
    Given the use block sets dir = "../../base/templates", which holds no kustomization file
    When the user runs "jolt build app.prod"
    Then evaluation fails with an error naming "app.prod", the param "dir" and its location
