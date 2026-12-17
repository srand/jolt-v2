@K8S-002
Feature: Render a Helm chart into a manifests artifact with rule.helm.template, offline in a sandboxed job
  As a developer who deploys a Helm chart
  I want the chart rendered into a cached manifests artifact from the chart and its values
  So that the same inputs render the same manifests on any machine

  Background:
    Given "deploy/chart/Chart.yaml" names the chart "app" version 0.1.0 with no dependencies
    And "deploy/chart/templates/deployment.yaml" renders a Deployment whose replicas is ".Values.replicas"
    And "deploy/chart/values.yaml" sets replicas to 1
    And "deploy/jolt.build" contains:
      """
      task app.rendered {
        use rule.helm.template {
          chart        = "chart"
          release      = "app"
          namespace    = "prod"
          values       = ["prod-values.yaml"]
          kube_version = "1.31"
        }
      }
      """
    And "deploy/prod-values.yaml" sets replicas to 3

  @K8S-002-S01
  Scenario: The chart is rendered with the values files applied in order
    When the user runs "jolt build app.rendered"
    Then one helm.template job runs "helm template app chart --namespace prod --kube-version 1.31 --include-crds -f prod-values.yaml"
    And the manifests artifact of "app.rendered" holds the Deployment with replicas 3

  @K8S-002-S02
  Scenario: A value from set overrides the values files
    Given the use block also sets set = {"replicas": "5"}
    When the user runs "jolt build app.rendered"
    Then the command line has "--set-string replicas=5" after "-f prod-values.yaml"
    And the rendered Deployment has replicas "5"

  @K8S-002-S03
  Scenario: The job runs without network and without the machine's Helm configuration
    Given the machine's "~/.config/helm/repositories.yaml" names a repository "stable"
    When the user runs "jolt build app.rendered"
    Then the helm.template job's HOME, HELM_CACHE_HOME, HELM_CONFIG_HOME and HELM_DATA_HOME are empty directories of the job
    And the job has no network access

  @K8S-002-S04
  Scenario: Editing a template renders again; an unchanged chart is found in the cache
    Given "jolt build app.rendered" succeeded
    When the user edits "deploy/chart/templates/deployment.yaml" and runs "jolt build app.rendered"
    Then the helm.template job runs again
    And running "jolt build app.rendered" once more finds it in the cache

  @K8S-002-S05
  Scenario: A template error fails the job with helm's message
    Given "deploy/chart/templates/deployment.yaml" uses "required \"image is required\" .Values.image" and no values set image
    When the user runs "jolt build app.rendered"
    Then the build fails, the job's line is followed by helm's output naming "templates/deployment.yaml" and "image is required"
    And no manifests artifact is published

  @K8S-002-S06
  Scenario: A missing kube_version is an evaluation error
    Given the use block doesn't set kube_version
    When the user runs "jolt build app.rendered"
    Then evaluation fails with an error naming "app.rendered", the param "kube_version" and the location of the use block

  @K8S-002-S07
  Scenario: A flag that a param replaces is refused in args
    Given the use block sets args = ["--dependency-update"]
    When the user runs "jolt build app.rendered"
    Then evaluation fails with an error naming "--dependency-update", the param "args" and its location
