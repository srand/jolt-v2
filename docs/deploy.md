# Jolt's image and Helm chart

Jolt's releases include two things for running Jolt in containers:

- a **container image**, which runs any of Jolt's commands;
- a **Helm chart**, which deploys a build cluster on Kubernetes: the
  scheduler, the shared cache and a worker on every Linux node.

A build cluster is what `jolt build --remote` runs a build's jobs on. Its
**scheduler** assigns jobs to **workers**, which run them, and its
**shared cache** stores the jobs' outputs for every build to reuse; see
[Remote builds](remote-builds.md). If you don't use Kubernetes,
[Setting up a cluster](cluster.md) is the shorter way to get one, and
[Setting up a cluster by hand](cluster-by-hand/index.md) describes the
servers and workers that the chart runs.

This page has two readers. If you deploy Jolt, read
[The container image](#the-container-image) and
[The Helm chart](#the-helm-chart). The sections named "Building it",
"Releasing it" and "Tests" are for those who work on Jolt itself: both the
image and the chart are built from Jolt's repository with Jolt, and the
recipes are in `deploy/jolt.build`.

## The container image

```sh
docker run --rm ghcr.io/srand/jolt:1.2.0 --help
```

`ghcr.io/srand/jolt:<version>` is an image index for linux/amd64 (arm64
follows when Jolt builds for it). Its only program is the static jolt
binary, `/usr/bin/jolt`, which is also its entrypoint, so the arguments of
`docker run` are those of `jolt`: the command above runs `jolt --help`.

The image holds nothing else but:

| Path | What |
| --- | --- |
| `/etc/ssl/certs/ca-certificates.crt` | the CA certificates jolt trusts for HTTPS downloads and registries: the Mozilla bundle of nixpkgs' `cacert`, at the version shell.nix pins |
| `/etc/jolt` | the directory of the configuration files, owned by 65532 |
| `/var/lib/jolt` | the directory of the servers' state, owned by 65532 |

It runs as user and group 65532, with no shell, no package manager and no
other user. It exposes 9090 (the shared cache) and 9091 (the scheduler).

It declares no volume and no health check, so you provide both:

- mount the configuration file and the state's directory;
- check a server with `jolt scheduler check` or `jolt cache check`, which
  exit with 0 when the server completes a TLS handshake with its
  certificate, and with 1 otherwise (see
  [`jolt scheduler check`](reference/cli.md#jolt-scheduler-check) and
  [`jolt cache check`](reference/cli.md#jolt-cache-check)).

For example, to run the scheduler:

```sh
docker run -d -v /srv/jolt/etc:/etc/jolt:ro -v /srv/jolt/state:/var/lib/jolt \
    -p 9091:9091 ghcr.io/srand/jolt:1.2.0 scheduler --config /etc/jolt/scheduler.conf
```

This mounts the host's `/srv/jolt/etc`, which holds `scheduler.conf`,
read-only as `/etc/jolt`, and `/srv/jolt/state` as `/var/lib/jolt`, where
the scheduler keeps its state. The container runs as user 65532, so that
user must be able to read the first and write the second. It publishes port 9091 and runs `jolt scheduler --config
/etc/jolt/scheduler.conf`. See
[`jolt scheduler`](reference/cli.md#jolt-scheduler) for what
`scheduler.conf` holds; the certificate and key it names must be in a
mounted directory too.

Its labels name its version, its source repository, the commit it was built
from (`org.opencontainers.image.revision`) and its license. Building the
same commit twice gives the same digest.

The image holds no compiler. For workers that need toolchains, the Helm
chart's `workers.image` value names an image of your own, with jolt and
the toolchains their jobs use.

### Building it

In a checkout of Jolt's repository:

```sh
jolt build jolt.image:revision=$(git rev-parse HEAD)
jolt build jolt.image:version=1.2.0,revision=$(git rev-parse HEAD)
```

`jolt.image` is a task, and `revision` and `version` are its parameters,
given after the colon:

- `revision` is the commit, which the request names because a recipe
  can't read it;
- `version` is Jolt's version (`JoltVersion` of `src/cli/scheduler.hpp`).

The task builds the image with `rule.oci.build`, Jolt's rule that builds
an image from a Dockerfile without a container runtime (see
[Container images](guide/containers.md)). Its build context holds
jolt.cli's binary, the CA bundle of `jolt.ca_bundle` and the directories of
`deploy/image/base.tar` and `deploy/image/state.tar`; the Dockerfile is
`deploy/image/Dockerfile`. The result, an OCI layout archive, is in
`.jolt/out/linux-amd64-gcc/jolt.image+.../`.

`jolt.ca_bundle` copies the file that the environment variable
`JOLT_CA_BUNDLE` names, which shell.nix sets to nixpkgs' `cacert` bundle:
build the image inside nix-shell, or from a terminal with Nix on PATH
(jolt.workspace names shell.nix). A newer bundle comes with a newer nixpkgs
pin.

### Releasing it

```sh
jolt build jolt.image.release:version=1.2.0,revision=$(git rev-parse HEAD)
```

pushes the image to `ghcr.io/srand/jolt:1.2.0` and under no other tag (no
`latest`), with the credentials of the Docker config file
(`~/.docker/config.json` or `$DOCKER_CONFIG`; `docker login ghcr.io`
writes them). Because it pushes, run it only for a release.

## The Helm chart

The chart deploys a whole build cluster into one namespace. It is in
`deploy/helm/jolt`; a release publishes it as
`oci://ghcr.io/srand/charts/jolt`.

It needs Kubernetes 1.33 or later, on nodes whose container runtime
supports user namespaces for pods: the workers' pods run in their own user
namespace (`hostUsers: false`), in which they set up Jolt's sandbox
without being privileged.

### Before installing

The chart creates no certificate and no token: you give it both as
Secrets. The servers accept only TLS, so they need a certificate, and
every worker and client presents a token (see
[Certificates](cluster-by-hand/index.md#certificates) and
[Tokens](cluster-by-hand/index.md#tokens) for what each must be, and for
the tokens' roles).

Create, in the release's namespace:

- a Secret of type `kubernetes.io/tls` with the servers' certificate and
  key, valid for the Services `<release>-scheduler` and `<release>-cache`
  (and `.<namespace>`, `.<namespace>.svc`), or let cert-manager write it
  (`tls.certManager.issuerRef` under [Values](#values));
- a Secret with the workers' token under the key `token`: a token of the
  role worker (`jolt token create --role worker` on a machine with a
  token store, or any `jolt_` token you generate);
- a Secret for each further token, such as a ci token, that clients will
  use.

```sh
kubectl -n build create secret tls jolt-tls --cert=server.pem --key=server.key
kubectl -n build create secret generic jolt-worker-token --from-file=token=worker.token
kubectl -n build create secret generic ci-token --from-file=token=ci.token
```

In this example the namespace is `build`; `server.pem` and `server.key`
are the certificate and key, and `worker.token` and `ci.token` are files
that each hold one token.

### Installing

```sh
helm install jolt oci://ghcr.io/srand/charts/jolt --version 1.2.0 -n build \
    --set tls.secretName=jolt-tls \
    --set workers.tokenSecret.secretName=jolt-worker-token \
    --set 'tokens[0].secretName=ci-token,tokens[0].role=ci'
```

The command installs the release `jolt` in the namespace `build` and names
the three Secrets made above: the TLS Secret, the workers' token, and one
entry of `tokens` that gives the token in `ci-token` the role `ci`.

This deploys:

- **The scheduler and the shared cache,** each a StatefulSet of one
  replica with a ClusterIP Service (ports 9091 and 9090), running as user
  65532 with a read-only root file system. Each keeps its state on a
  persistent volume (1Gi and 100Gi) and has probes that run `jolt
  scheduler check` and `jolt cache check`.
- **A worker on every Linux node,** a DaemonSet whose pods run Jolt's
  sandbox in their own user namespace: not privileged, every capability
  dropped, with the seccomp and AppArmor profiles Unconfined and the
  node's `/var/lib/jolt/worker` as its local cache. Each worker's id is
  its node's name.

How the tokens reach the servers: before each server starts, an init
container imports every token of the values, the workers' first, into its
token store with `jolt token import --if-absent --file`. A token the store
already holds is left as it is, so a token revoked with `jolt token
revoke` stays revoked across restarts. Tokens never appear in the chart's
ConfigMaps, arguments or environment.

The servers reload a renewed certificate from the mounted Secret without a
restart.

The chart's notes, which `helm install` prints, give the `client.conf`
lines that reach the servers.
[`client.conf`](reference/workspace.md#clientconf-your-own-cluster) is a
client's own configuration file; with those lines and a token,
`jolt build --remote` uses the cluster. The Services are ClusterIP by
default, reachable only inside the Kubernetes cluster; `scheduler.service`
and `cache.service` change their type for clients outside it.

### Values

| Value | Default | What |
| --- | --- | --- |
| `image.repository`, `image.tag`, `image.digest` | `ghcr.io/srand/jolt`, the chart's appVersion, none | the image; a digest (`sha256:<64 hex>`) pins every container |
| `tls.secretName` | (required with a server) | the servers' TLS Secret |
| `tls.certManager.issuerRef` | none | `{name, kind: Issuer or ClusterIssuer}`: the chart renders a cert-manager Certificate (ECDSA P-256, rotation Always) for the Services and `dnsNames` |
| `tokens` | `[]` | `[{secretName, key: token, role: developer, ci or worker}]` |
| `scheduler.enabled`, `cache.enabled`, `workers.enabled` | `true` | which components to deploy |
| `scheduler.settings`, `cache.settings`, `workers.settings` | `{}` | the other settings of scheduler.conf, cache.conf and worker.conf, as the files write them: `retention: "300 s"`, `size_limit: "2 TiB"`, `cpus: 16` |
| `scheduler.persistence`, `cache.persistence` | 1Gi, 100Gi | the state's volume: `size`, `storageClass` |
| `scheduler.service`, `cache.service` | ClusterIP | `type`, `annotations` |
| `workers.image` | the chart's image | the workers' own image, with jolt at `/usr/bin/jolt` and the toolchains its jobs use |
| `workers.tokenSecret` | (required with workers) | `secretName`, `key: token` |
| `workers.ca` | none | a Secret with more CA certificates for the workers (`secretName`, `key: ca.crt`) |
| `workers.schedulerUrl`, `workers.cacheUrl` | the release's Services | https urls of servers that run elsewhere |
| `workers.appArmorProfile` | `Unconfined` | or `Localhost/<profile>`, such as Jolt's profile (`packaging/apparmor/jolt`) where the nodes have it loaded |
| `workers.terminationGracePeriodSeconds` | 3900 | the job time limit plus time to upload |
| `workers.cacheDir` | `/var/lib/jolt/worker` | the node's directory of the worker's local cache |
| `*.resources`, `workers.nodeSelector`, `workers.tolerations`, `workers.affinity`, `imagePullSecrets` | none | as Kubernetes has them |

The settings that `scheduler.settings`, `cache.settings` and
`workers.settings` take are those of
[`jolt scheduler`](reference/cli.md#jolt-scheduler),
[`jolt cache serve`](reference/cli.md#jolt-cache-serve) and
[`jolt worker`](reference/cli.md#jolt-worker).

Values the chart can't use fail the install and name the value: a missing
Secret, the role inspect, a setting the chart writes itself (`listen`,
`certificate`...), an http url, a malformed digest or an AppArmor profile
other than those above.

With `scheduler.enabled=false` and `cache.enabled=false`, the chart deploys
only workers that join the servers of `workers.schedulerUrl` and
`workers.cacheUrl`, for example those of [`jolt cluster`](cluster.md). Use
this to add a Kubernetes cluster's nodes as workers to servers that run
elsewhere.

### Releasing it

```sh
jolt build jolt.chart.release:version=1.2.0
```

packages the chart with version and appVersion 1.2.0 (the same archive,
byte for byte, from the same commit) and pushes it to
`oci://ghcr.io/srand/charts/jolt:1.2.0`, under no other tag, with the
credentials of the Docker config file. Because it pushes, run it only for
a release.

### Tests

The chart's tests (`tests/dist/chart_test.cpp`) render it with
`rule.helm.template` and validate it with `rule.k8s.validate`, Jolt's
rules for rendering a chart and for checking Kubernetes manifests against
schemas (see [Kubernetes](guide/kubernetes.md)). They validate against the
Kubernetes 1.33 API schemas and cert-manager's CRDs that shell.nix pins
(`JOLT_TEST_K8S_SCHEMAS`, `JOLT_TEST_CERT_MANAGER_CRDS`).

Installing it on a cluster (workers registering and running a remote
build, a restart keeping tokens and artifacts, a renewed certificate
reaching the servers) is checked by hand on a Kubernetes 1.33 cluster.
