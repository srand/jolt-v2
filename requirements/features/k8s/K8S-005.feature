@K8S-005
Feature: Pin a Helm chart's dependencies with jolt generate helm.lock, and fetch pinned charts by their hash with rule.helm.pull
  As a developer whose chart depends on other charts, or who deploys a third-party chart
  I want every chart pinned by its hash in a checked-in file
  So that rendering never contacts a chart repository and every machine gets the same charts

  Background:
    Given "deploy/chart/Chart.yaml" lists the dependency "postgresql" with version "^15.2.0" and repository "oci://registry.example/charts"
    And the test registry serves "registry.example/charts/postgresql" with the tags "15.2.0", "15.5.1" and "16.0.0"
    And "deploy/jolt.build" renders "chart" with rule.helm.template in task "app.rendered"

  @K8S-005-S01
  Scenario: The highest version within the constraint is locked with its digest
    When the user runs "jolt generate helm.lock deploy/chart"
    Then "deploy/chart/jolt.helm.lock" holds the entry "postgresql" with chart "oci://registry.example/charts/postgresql", version "15.5.1" and the digest of its manifest
    And the command prints the added dependency and exits with code 0

  @K8S-005-S02
  Scenario: Locking the same inputs again gives the same file
    Given "jolt generate helm.lock deploy/chart" wrote "deploy/chart/jolt.helm.lock"
    When the user runs "jolt generate helm.lock deploy/chart" again
    Then the file is byte-identical and the command prints that it is unchanged

  @K8S-005-S03
  Scenario: A build fetches the locked chart and stages it for helm
    Given "deploy/chart/jolt.helm.lock" is up to date
    When the user runs "jolt build app.rendered"
    Then one helm.pull job fetches "postgresql" 15.5.1 and checks its digest
    And the helm.template job's chart has "charts/postgresql-15.5.1.tgz"

  @K8S-005-S04
  Scenario: A stale lock is an evaluation error
    Given "jolt generate helm.lock deploy/chart" succeeded and the dependency's version in Chart.yaml is changed to "^16.0.0"
    When the user runs "jolt build app.rendered"
    Then evaluation fails with an error naming "deploy/chart", "deploy/chart/jolt.helm.lock", that the lock is stale, and "jolt generate helm.lock deploy/chart"

  @K8S-005-S05
  Scenario: A chart from an HTTPS repository is locked by the sha256 of its archive
    Given the dependency's repository is "https://charts.example" and its index.yaml lists postgresql 15.5.1 with its digest
    When the user runs "jolt generate helm.lock deploy/chart"
    Then the entry's digest is "sha256:" and the sha256 of the .tgz it fetched

  @K8S-005-S06
  Scenario: No version within the constraint fails and leaves the lock as it was
    Given "deploy/chart/jolt.helm.lock" exists and the constraint is "^17.0.0"
    When the user runs "jolt generate helm.lock deploy/chart"
    Then the command exits with code 1 and an error naming "deploy/chart", "postgresql", the constraint and the versions "15.2.0", "15.5.1" and "16.0.0"
    And "deploy/chart/jolt.helm.lock" is unchanged

  @K8S-005-S07
  Scenario: A third-party chart is pulled by digest and rendered
    Given "deploy/jolt.build" contains:
      """
      task postgresql {
        use rule.helm.pull {
          chart   = "oci://registry.example/charts/postgresql"
          version = "15.5.1"
          digest  = "sha256:1f2e…"
        }
      }
      task db.rendered {
        requires = [postgresql]
        use rule.helm.template { chart = postgresql.chart.dir  kube_version = "1.31" }
      }
      """
    When the user runs "jolt build db.rendered"
    Then the helm.pull job fetches the chart and checks its digest, and the manifests artifact of "db.rendered" holds the rendered chart
    And a second build sends no request to the registry

  @K8S-005-S08
  Scenario: A chart served with another digest fails the job
    Given the registry serves "postgresql" 15.5.1 with a manifest whose digest isn't "sha256:1f2e…"
    When the user runs "jolt build db.rendered"
    Then the helm.pull job fails with an error naming the chart and both digests, and publishes nothing
