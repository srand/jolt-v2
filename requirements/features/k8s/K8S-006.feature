@K8S-006
Feature: Validate manifests offline against the Kubernetes API schemas of a version and the schemas of CRDs, with rule.k8s.validate
  As a developer who deploys to Kubernetes
  I want a misspelled field, a wrong type or a missing required field found when building
  So that a broken manifest fails the build instead of the deploy

  Background:
    Given task "kube.schemas" publishes the Kubernetes v1.31 OpenAPI v3 documents in its download artifact's dir
    And "deploy/jolt.build" contains:
      """
      task app.checked {
        requires = [kube.schemas]
        use rule.k8s.manifests { files = ["deployment.yaml"] }
        use rule.k8s.validate  { schemas = kube.schemas.download.dir }
      }
      """

  @K8S-006-S01
  Scenario: Valid manifests pass and the result is cached
    Given "deploy/deployment.yaml" holds a valid apps/v1 Deployment
    When the user runs "jolt build app.checked"
    Then the k8s.validate job succeeds and the validate artifact of "app.checked" holds "app.checked.validated"
    And a second build finds the job in the cache

  @K8S-006-S02
  Scenario: A wrong type names the document and the field's path
    Given the Deployment's first container sets ports[0].containerPort to "http"
    When the user runs "jolt build app.checked"
    Then the build fails with an error naming "deploy/deployment.yaml", document 1, "Deployment", "app", the path "spec.template.spec.containers[0].ports[0].containerPort" and that an integer is expected

  @K8S-006-S03
  Scenario: An unknown field is an error with strict, the default
    Given the Deployment's spec sets "replica: 3" in place of "replicas: 3"
    When the user runs "jolt build app.checked"
    Then the build fails with an error naming the path "spec.replica" as a field the schema doesn't define
    And with k8s.strict = false the same build succeeds

  @K8S-006-S04
  Scenario: Every error is reported, not only the first
    Given the Deployment has a wrong type and a missing required field "spec.selector"
    When the user runs "jolt build app.checked"
    Then the build's error names both fields

  @K8S-006-S05
  Scenario: A custom resource is validated against its CRD
    Given "deploy/deployment.yaml" also holds a monitoring.coreos.com/v1 ServiceMonitor whose spec.endpoints is a string
    And the use block sets crds = ["crds/servicemonitor.yaml"]
    When the user runs "jolt build app.checked"
    Then the build fails with an error naming "ServiceMonitor", the path "spec.endpoints" and that an array is expected

  @K8S-006-S06
  Scenario: A kind with no schema is an error unless allowed
    Given "deploy/deployment.yaml" also holds a monitoring.coreos.com/v1 ServiceMonitor and crds is empty
    When the user runs "jolt build app.checked"
    Then the build fails with an error naming "monitoring.coreos.com/v1", "ServiceMonitor" and that no schema or CRD defines it
    And with k8s.allow_unknown = ["monitoring.coreos.com/v1/*"] the same build succeeds

  @K8S-006-S07
  Scenario: Two objects with the same identity are an error
    Given "deploy/deployment.yaml" holds two Services named "app" in the namespace "prod"
    When the user runs "jolt build app.checked"
    Then the build fails with an error naming "Service", "prod/app" and documents 2 and 3
