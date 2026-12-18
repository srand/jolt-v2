# Kubernetes

Jolt publishes Kubernetes manifests as cached build outputs, from YAML
files of the workspace, Helm charts or Kustomize overlays, pins the images
they name to the digests of the images the build pulls or builds, and
validates them against the API schemas of a Kubernetes version, all
offline: no job contacts a cluster or the network. The builtin rules:

- `rule.k8s.manifests` publishes YAML files of the workspace;
- `rule.helm.template` renders a Helm chart with the host program `helm`;
- `rule.kustomize.build` builds a Kustomize overlay with the host program
  `kustomize`;
- `rule.k8s.images` pins the images of pod templates to digests;
- `rule.k8s.validate` validates the manifests against OpenAPI schemas and
  CustomResourceDefinitions;
- `rule.helm.pull` fetches a chart pinned by its digest.

Each rule that produces manifests publishes the artifact `manifests`,
whose `file` is one YAML stream `<task>.yaml`, one object per document,
and passes it on to the task's later `rule.k8s.images` and
`rule.k8s.validate`. The reference with every param:
[Kubernetes rules](../reference/builtin-rules.md#kubernetes-rules).

## Manifests from YAML files

```jolt
task app.manifests {
  use rule.k8s.manifests {
    files = ["deployment.yaml", "service.yaml"]
  }
}
```

Jolt splits each file into its documents, leaves out empty and
comment-only documents and publishes the others in order, each as it was
written, comments included. A document that isn't valid YAML, or isn't a
Kubernetes object with `apiVersion`, `kind` and `metadata.name`, fails the
job with the file, the document's position, its first line and the error
with its line and column. A `List` isn't split: list its items as
documents.

## Pinning images

```jolt
task app.release {
  requires = [app.image, redis]
  use rule.k8s.manifests { files = ["deployment.yaml"] }
  use rule.k8s.images
}
```

`rule.k8s.images` reads the `image` artifacts of the direct dependencies
(`rule.oci.build` and `rule.oci.pull`, see
[Container images](containers.md)), and replaces each image field of a pod
template that equals a built image's tag or a pulled image's `name` with
`<repository>:<tag>@<digest>`: `registry.example/app:1.0` becomes
`registry.example/app:1.0@sha256:…`, and `redis:7.4` of a pull of
`docker.io/library/redis` becomes `docker.io/library/redis:7.4@sha256:…`.
The cluster pulls by the digest. Nothing else of the document changes. An
image pushed to another repository than its tag names is written with
`repositories = {"registry.example/app:1.0": "prod.example/team/app"}`. An
image no dependency matches is a warning after the job's line, or with
`k8s.strict = true` an error; an image that already holds `@sha256:` is
left as it is.

## Validating

```jolt
task kube.schemas {
  use rule.http.get {
    url    = "https://example.com/kubernetes-1.31-openapi-v3.tar.gz"
    sha256 = "…"
    extract = true
  }
}

task app.checked {
  requires = [kube.schemas]
  use rule.k8s.manifests { files = ["deployment.yaml"] }
  use rule.k8s.validate {
    schemas = kube.schemas.download.dir
    crds    = ["crds/servicemonitor.yaml"]
  }
}
```

`schemas` is a directory of the OpenAPI v3 documents of one Kubernetes
version, as the Kubernetes repository publishes them in
`api/openapi-spec/v3`: a pinned download, a `rule.git` checkout or a
workspace directory. Each document is checked against the schema of its
`apiVersion` and `kind`, or that of a CustomResourceDefinition of `crds`
or of the manifests themselves: types, required fields, enums,
int-or-string and quantities, and with `strict` (the default) fields the
schema doesn't define. Every error is reported, naming the file, the
document's position, its kind, namespace and name and the field's path,
such as `spec.template.spec.containers[0].ports[0].containerPort`. Two
objects with the same group, kind, namespace and name are an error too.
`allow_unknown = ["monitoring.coreos.com/v1/*"]` leaves out the documents
of kinds without a schema. A clean result is cached as the empty
`<task>.validated`.

Name the schemas' task otherwise than `k8s.schemas`: that name is the
task-scope address of `rule.k8s.validate`'s param `schemas`.

## Helm charts

```jolt
task app.rendered {
  use rule.helm.template {
    chart        = "chart"
    namespace    = "prod"
    values       = ["prod-values.yaml"]
    set          = {"image.tag": "1.0"}
    kube_version = "1.31"
  }
}
```

The job runs `helm template` in its sandbox, without network and with
empty Helm configuration directories, on every file of the chart and the
values files; its output is the manifests. A template error fails the job
with helm's message. `--dependency-update`, `--repo` and the flags that a
param replaces are refused in `args`.

### Chart dependencies

A chart whose `Chart.yaml` lists dependencies is rendered from pinned
charts only. `jolt generate helm.lock deploy/chart` resolves each
dependency's version constraint against its OCI registry or chart
repository and writes `jolt.helm.lock` next to `Chart.yaml`, which you
check in:

```console
$ jolt generate helm.lock deploy/chart
deploy/chart/jolt.helm.lock: + postgresql 15.5.1
wrote deploy/chart/jolt.helm.lock
```

A build then fetches each locked chart with a `helm.pull` job, checks its
digest, and stages it as `charts/<name>-<version>.tgz` in the job's copy
of the chart. A lock file that is missing, or older than the dependencies
of `Chart.yaml`, is an error that says to run `jolt generate helm.lock`. A
dependency already in the chart's own `charts/` needs no entry, and a
`file://` dependency is staged from its workspace directory.

### A third-party chart

```jolt
task postgresql {
  use rule.helm.pull {
    chart   = "oci://registry.example/charts/postgresql"
    version = "15.5.1"
    digest  = "sha256:…"
  }
}

task db.rendered {
  requires = [postgresql]
  use rule.helm.template {
    chart        = postgresql.chart.dir
    kube_version = "1.31"
  }
}
```

`rule.helm.pull` publishes the artifact `chart`, with the archive and the
chart unpacked in `dir`. Once fetched, it is found in the cache.

## Kustomize overlays

```jolt
task app.prod {
  use rule.kustomize.build {
    inputs = glob("../../base/**") + glob("**")
  }
}
```

`kustomize build` runs in the root of the workspace, in its sandbox and
without network, and may read only the files of `inputs` (by default every
file below `dir`): an overlay lists its bases' files too. Remote
resources, the `helmCharts` generator and plugins fail the job.
