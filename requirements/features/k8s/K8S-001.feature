@K8S-001
Feature: Publish Kubernetes manifests as a manifests artifact, from YAML files of the workspace with rule.k8s.manifests
  As a developer who deploys to Kubernetes
  I want the manifests of a release published as a cached artifact
  So that later rules pin and validate them and a deploy reads one file

  Background:
    Given "deploy/jolt.build" contains:
      """
      task app.manifests {
        use rule.k8s.manifests {
          files = ["deployment.yaml", "service.yaml"]
        }
      }
      """
    And "deploy/deployment.yaml" holds one Deployment named "app"
    And "deploy/service.yaml" holds a comment-only document followed by one Service named "app"

  @K8S-001-S01
  Scenario: The files' documents are published in order as one YAML stream
    When the user runs "jolt build app.manifests"
    Then the manifests artifact of "app.manifests" holds "app.manifests.yaml" with two documents, the Deployment and then the Service, each after a line "---"
    And the comment-only document is left out

  @K8S-001-S02
  Scenario: Only editing a listed file publishes the artifact again
    Given "jolt build app.manifests" succeeded
    When the user changes the replicas of "deploy/deployment.yaml" from 2 to 3 and runs "jolt build app.manifests"
    Then the k8s.manifests job runs again and the published Deployment has replicas 3
    And running "jolt build app.manifests" once more finds the job in the cache

  @K8S-001-S03
  Scenario: A document without a kind fails the job
    Given the second document of "deploy/service.yaml" has no kind
    When the user runs "jolt build app.manifests"
    Then the build fails with an error naming "deploy/service.yaml", document 2, its first line and the missing field "kind"
    And no manifests artifact is published

  @K8S-001-S04
  Scenario: Invalid YAML names the file, line and column
    Given line 7 of "deploy/deployment.yaml" has a tab in its indentation
    When the user runs "jolt build app.manifests"
    Then the build fails with an error naming "deploy/deployment.yaml", line 7 and its column

  @K8S-001-S05
  Scenario: A rule that reads manifests with none provided is an evaluation error
    Given "deploy/jolt.build" also contains "task app.check { use rule.k8s.validate { schemas = \"schemas\" } }"
    When the user runs "jolt build app.check"
    Then evaluation fails with an error naming "app.check" and saying that no use line and no dependency provides manifests
