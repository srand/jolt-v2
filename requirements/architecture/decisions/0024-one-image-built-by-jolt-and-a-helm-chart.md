# ADR-0024: One Jolt image, built by the new Jolt; Kubernetes deployments through a Helm chart

- **Status:** accepted
- **Date:** 2026-12-17
- **Requirements:** DIST-009, DIST-010, DIST-004, CACHE-003, SEC-001
- **Supersedes:** ADR-0014

## Context

ADR-0014 chose one image per server (`jolt scheduler`, `jolt cache serve`),
assembled by a legacy Jolt task with docker or podman. That task was never
written: `build.jolt` builds no image, and DIST-004 rule 14 and CACHE-003
rule 13 have no evidence. Since then:

- The jolt binary is fully static (ADR-0016), so the scheduler, the shared
  cache and a worker are the same file. Only the arguments differ.
- The new Jolt assembles OCI images itself, reproducibly and without a
  container runtime (ADR-0018, DOCKER-001), and it already builds `jolt.cli`
  beside the legacy build.
- The new Jolt renders Helm charts and validates manifests offline
  (K8S-002, K8S-006).
- Operators want to run the cluster on Kubernetes: the two servers plus a
  worker on every node. Workers need an image too, and Jolt's sandbox
  (ADR-0008) needs unprivileged user namespaces, which default pod security
  blocks.

## Decision

Jolt ships **one** OCI image whose entrypoint is `jolt`. The scheduler, the
shared cache and workers run from it, and the arguments pick the command
(DIST-009). A task of `jolt.build` builds it with `rule.oci.build` from
`jolt.cli`'s binary. Worker images with toolchains are the operator's, and
start from this image or copy `/usr/bin/jolt` out of it.

The repository holds a Helm chart, `deploy/helm/jolt` (DIST-010):

- the scheduler and the shared cache, each a single-replica StatefulSet;
- the workers, a DaemonSet in pods with their own user namespace
  (`hostUsers: false`), not privileged;
- tokens from Secrets, imported at every start with
  `jolt token import --if-absent`.

`jolt.verify` renders the chart with `rule.helm.template` and validates it
with `rule.k8s.validate`, offline. Running it on a real cluster is a manual
check.

A release pushes the image to `ghcr.io/srand/jolt:<version>` and the chart,
as an OCI artifact, to `oci://ghcr.io/srand/charts/jolt:<version>`, both
under the version only: no `latest` tag. Jolt performs both pushes itself
(DOCKER-003).

## Alternatives considered

- **One image per server (ADR-0014):** not chosen. The images would hold the
  same binary under different digests, and a worker image would make a
  third. The per-image defaults they offered (entrypoint, health check,
  volume) are what the chart's probes and `docker run` options give.
- **Images built by legacy Jolt with docker or podman (ADR-0014):** not
  chosen. It needs a container runtime on the build machine, and the new
  Jolt builds images reproducibly without one.
- **Privileged worker pods:** not chosen. They work on any cluster, but a
  worker container would be root-equivalent on its node. The user-namespace
  pod needs Kubernetes 1.33 or later.
- **`jolt cluster serve` with enrollment in Kubernetes (DIST-008):** not
  chosen. Its scheduler and cache share one process and one advertise
  address, and every restarted worker pod would enroll a new token.
- **An automated install on kind or k3s in the test suite:** not chosen for
  now. It needs a container runtime and a cluster on the test machine. The
  offline render and validation cover the manifests, and a manual check
  covers the cluster.

## Consequences

- The image's task builds with the new Jolt only. Its binary is the new
  Jolt's `jolt.cli`, not legacy Jolt's `artifacts/jolt/bin/jolt`. The legacy
  build stays the reference for the gates (ADR-0002).
- `docker run` users name the command and, for the shared cache, the health
  check themselves (CACHE-003 rule 13).
- arm64 images wait for go++'s arm64 support (ADR-0003), as before.
- `helm` and the Kubernetes 1.33 API schemas become inputs of `jolt.verify`
  (a host program in `shell.nix`, and pinned schema files).
- Clusters older than 1.33, or whose nodes lack idmapped mounts (Linux 6.3),
  can't run the chart's workers. If many operators need that, a privileged
  option has to be added to DIST-010.
- ADR-0014 is superseded. In principles.md, the scheduler's and the shared
  cache's rows say they run as Jolt's container (DIST-009), with Jolt's Helm
  chart (DIST-010) or with `jolt cluster serve`.
