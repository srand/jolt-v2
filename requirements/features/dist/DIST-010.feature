@DIST-010
Feature: Deploy the scheduler, the shared cache and a worker on every node to Kubernetes with Jolt's Helm chart
  As a cluster operator who runs Kubernetes
  I want one helm install to give me the scheduler, the shared cache and a worker on every Linux node
  So that I run a build cluster without hand-made manifests, privileged pods or tokens in configuration

  Background:
    Given Jolt's chart in deploy/helm/jolt
    And the values tls.secretName = "jolt-tls" and workers.tokenSecret.secretName = "jolt-worker-token"

  @DIST-010-S01
  Scenario: The defaults deploy both servers and a worker DaemonSet, and validate against Kubernetes 1.33
    When the chart is rendered as the release "jolt" in the namespace "build" for Kubernetes 1.33
    Then the manifests hold the StatefulSets "jolt-scheduler" and "jolt-cache" of one replica each, their Services "jolt-scheduler" on port 9091 and "jolt-cache" on port 9090, of type ClusterIP, and the DaemonSet "jolt-worker" with the node selector kubernetes.io/os: linux
    And every container's image is the chart's image with the tag of the chart's appVersion
    And rule.k8s.validate with the Kubernetes 1.33 schemas and strict = true reports no error

  @DIST-010-S02
  Scenario: The configuration files name the mounted certificate, token stores and the servers' Services
    When the chart is rendered as the release "jolt" in the namespace "build"
    Then scheduler.conf holds listen = ":9091", certificate = "/etc/jolt/tls/tls.crt", key = "/etc/jolt/tls/tls.key" and token_store = "/var/lib/jolt/scheduler/token-store"
    And cache.conf holds listen = ":9090", storage = "/var/lib/jolt/cache", the same certificate and key, and token_store = "/var/lib/jolt/cache/token-store"
    And worker.conf holds scheduler = "https://jolt-scheduler.build.svc:9091", cache = "https://jolt-cache.build.svc:9090", token_file = "/etc/jolt/token/token", cache_dir = "/var/lib/jolt/worker" and no ca
    And the worker's container runs "/usr/bin/jolt worker --config /etc/jolt/worker.conf --id $(NODE_NAME)", with NODE_NAME from the pod's spec.nodeName

  @DIST-010-S03
  Scenario: Settings from the values are written into the configuration files as DSL values
    Given the values scheduler.settings.retention = "300 s", cache.settings.size_limit = "2 TiB", workers.settings.cpus = 16 and workers.ca.secretName = "jolt-ca"
    When the chart is rendered
    Then scheduler.conf holds retention = 300 s, cache.conf holds size_limit = 2 TiB, and worker.conf holds cpus = 16 and ca = "/etc/jolt/ca/ca.crt"
    And the settings that aren't set are left out of each file

  @DIST-010-S04
  Scenario: A changed setting replaces only the pods of the component whose file changed
    Given the chart rendered with the defaults
    When it is rendered again with cache.settings.min_free = "50 GiB"
    Then the checksum/config annotation of the shared cache's pod template differs
    And the checksum/config annotations of the scheduler's and the workers' pod templates are the same

  @DIST-010-S05
  Scenario: Each server's pod imports every token from its Secret before the server starts
    Given the values tokens = [{secretName: "ci-token", role: "ci"}]
    When the chart is rendered
    Then the scheduler's pod has two init containers, running "jolt token --config /etc/jolt/scheduler.conf import --role worker --if-absent --file /etc/jolt/import/token" for the worker token and then the same with "--role ci" for "ci-token"
    And the shared cache's pod has the same two init containers with "--config /etc/jolt/cache.conf"
    And each token's Secret is mounted with mode 0400 only into its own init container and, for the worker token, into the workers' container

  @DIST-010-S06
  Scenario: No token appears in the rendered manifests
    Given the Secrets "jolt-worker-token" and "ci-token" hold tokens
    When the chart is rendered with tokens = [{secretName: "ci-token", role: "ci"}]
    Then no ConfigMap, container argument, environment variable, annotation, label or note holds either token
    And each token reaches a container only as a file of a Secret volume

  @DIST-010-S07
  Scenario: A worker's pod runs the sandbox in its own user namespace, not privileged
    When the chart is rendered
    Then the workers' pod has hostUsers false, runs as user and group 0, and uses neither the host's network, process nor IPC namespace
    And its container has privileged false, allowPrivilegeEscalation false, every capability dropped, procMount Unmasked, the seccomp profile Unconfined and the AppArmor profile Unconfined
    And its pod has the termination grace period 3900 s and mounts the node's directory "/var/lib/jolt/worker" at "/var/lib/jolt/worker"

  @DIST-010-S08
  Scenario: The servers run as a non-root user with their state on persistent volumes
    When the chart is rendered
    Then the scheduler's and the shared cache's pods run as user and group 65532 with fsGroup 65532, with a read-only root file system and every capability dropped
    And the scheduler has a volume claim template of 1Gi mounted at "/var/lib/jolt/scheduler" and the shared cache one of 100Gi mounted at "/var/lib/jolt/cache"
    And the scheduler's startup, readiness and liveness probes run "jolt scheduler check --config /etc/jolt/scheduler.conf" and the shared cache's run "jolt cache check --config /etc/jolt/cache.conf"
    And the Secret "jolt-tls" is mounted as a directory at "/etc/jolt/tls" in both, not by subPath

  @DIST-010-S09
  Scenario: A digest pins every container, and workers can run their own image
    Given the values image.digest = "sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", workers.image.repository = "registry.example/jolt-worker-gcc" and workers.image.tag = "14"
    When the chart is rendered
    Then the containers of the scheduler's and the shared cache's pods, init containers included, run the chart's image.repository, with the tag of its appVersion and "@sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
    And the workers' container runs "registry.example/jolt-worker-gcc:14@sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"

  @DIST-010-S10
  Scenario: Workers alone join servers that run elsewhere
    Given the values scheduler.enabled = false, cache.enabled = false, workers.schedulerUrl = "https://build.example:9091" and workers.cacheUrl = "https://build.example:9090"
    And tls.secretName isn't set
    When the chart is rendered
    Then the manifests hold the DaemonSet "jolt-worker" and its ConfigMap and no StatefulSet or Service
    And worker.conf holds scheduler = "https://build.example:9091" and cache = "https://build.example:9090"

  @DIST-010-S11
  Scenario Outline: Invalid values fail the render, naming the value
    Given the values <values>
    When the chart is rendered
    Then rendering fails with an error naming <value>
    And no manifests are produced

    Examples:
      | values                                                                 | value                                  |
      | tls.secretName unset                                                   | tls.secretName                         |
      | workers.tokenSecret.secretName unset                                   | workers.tokenSecret.secretName         |
      | tokens = [{secretName: "i", role: "inspect"}]                          | tokens[0].role                         |
      | scheduler.settings.listen = ":8000"                                    | scheduler.settings and the key listen  |
      | cache.enabled = false and workers.cacheUrl unset                       | workers.cacheUrl                       |
      | workers.schedulerUrl = "http://build.example:9091" with scheduler.enabled = false | workers.schedulerUrl        |
      | image.digest = "sha256:abc"                                            | image.digest                           |
      | workers.appArmorProfile = "Privileged"                                 | workers.appArmorProfile                |

  @DIST-010-S12
  Scenario: Installed on a cluster, workers register and run a remote build, and a restart keeps tokens and artifacts
    Given a Kubernetes 1.33 cluster with two Linux nodes, the Secrets "jolt-tls", "jolt-worker-token" and "ci-token", and tokens = [{secretName: "ci-token", role: "ci"}]
    When the chart is installed with helm install and a client with the ci token runs jolt build --remote of a task that compiles a C source
    Then the scheduler logs two workers registered, with the node names as their ids, each having passed its sandbox check
    And the build succeeds with its job run on a worker and its artifact published to the shared cache
    And after the scheduler's and the shared cache's pods are deleted and replaced, the init containers succeed without importing anything, the ci token is still accepted, and the artifact is still in the shared cache

  @DIST-010-S13
  Scenario: A renewed certificate reaches the running servers without a restart
    Given the chart installed on a cluster and serving the certificate of the Secret "jolt-tls"
    When the Secret "jolt-tls" is updated with a renewed certificate
    Then once the kubelet has updated the mounted Secret, both servers log a certificate reload and serve the renewed certificate to new connections
    And their pods haven't restarted

  @DIST-010-S14
  Scenario: cert-manager issues the servers' certificate when an issuer is named
    Given the values tls.certManager.issuerRef = {name: "internal-ca", kind: "ClusterIssuer"} and tls.certManager.dnsNames = ["build.example"]
    When the chart is rendered as the release "jolt" in the namespace "build"
    Then the manifests hold the cert-manager.io/v1 Certificate "jolt-tls" with secretName "jolt-tls", the issuer "internal-ca" of kind ClusterIssuer, an ECDSA P-256 key and the rotation policy Always
    And its dnsNames are "jolt-scheduler", "jolt-scheduler.build", "jolt-scheduler.build.svc", "jolt-cache", "jolt-cache.build", "jolt-cache.build.svc" and "build.example"
    And rule.k8s.validate with the Kubernetes 1.33 schemas and cert-manager's Certificate CRD reports no error

  @DIST-010-S15
  Scenario: A release pushes the chart to the OCI registry
    Given the release of Jolt 1.2.0 and credentials for the release's registry
    When the release task of jolt.build runs
    Then oci://ghcr.io/srand/charts/jolt:1.2.0 is a Helm chart OCI artifact whose Chart.yaml has version and appVersion 1.2.0 and whose values.yaml has image.repository "ghcr.io/srand/jolt"
    And helm template of oci://ghcr.io/srand/charts/jolt --version 1.2.0 renders the same manifests as the chart of the release's commit
    And no other tag was written
