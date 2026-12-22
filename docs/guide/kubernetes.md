# Kubernetes

This page shows how to make the Kubernetes manifests of a project an
output of the build. Use it when the workspace holds what you deploy to a
cluster: plain YAML files, a Helm chart or a Kustomize overlay.

Jolt doesn't deploy anything. It produces the manifests, the YAML that
`kubectl apply` or a GitOps tool would later take, and does three things
with them on the way:

- it **publishes** them as a cached build output, from YAML files of the
  workspace, Helm charts or Kustomize overlays;
- it **pins the images** they name to the digests of the images the same
  build pulls or builds, so that what the cluster runs is exactly what
  the build made;
- it **validates** them against the API schemas of a Kubernetes version,
  so that a misspelled field fails the build instead of the deployment.

All of it happens offline: no job contacts a cluster or the network.

The page builds on [tasks and `requires`](../language/tasks.md), on
[use blocks](../language/data-flow.md), the `{ ... }` after a `use` line
that set a rule's params for that rule only, and, for pinning, on
[Container images](containers.md).

The builtin rules:

- `rule.k8s.manifests` publishes YAML files of the workspace;
- `rule.helm.template` renders a Helm chart with the host program `helm`;
- `rule.kustomize.build` builds a Kustomize overlay with the host program
  `kustomize`;
- `rule.k8s.images` pins the images of pod templates to digests;
- `rule.k8s.validate` validates the manifests against OpenAPI schemas and
  CustomResourceDefinitions;
- `rule.helm.pull` fetches a chart pinned by its digest.

A [host program](../rules/tools-and-hosts.md#host-programs) is a program
installed on the machine that runs the job, found on its `PATH`. `helm`
and `kustomize` are builtin host programs, so a workspace uses them
without defining them, but the machine must have them.

The first three rules produce manifests, and the next two work on
manifests. They connect in one way throughout the page. Each rule that
produces manifests publishes them as the task's
[artifact](../language/artifacts.md) `manifests`, a named output of the
task. Its field `file` is one YAML stream `<task>.yaml`, one object per
document. The rule also passes the manifests on to a `rule.k8s.images` or
`rule.k8s.validate` that comes later in the same task, which is why those
two need no param that names them. The reference with every param:
[Kubernetes rules](../reference/builtin-rules.md#kubernetes-rules).

## Manifests from YAML files

The plainest case is a set of YAML files you write by hand:

```jolt
task app.manifests {
  use rule.k8s.manifests {
    files = ["deployment.yaml", "service.yaml"]
  }
}
```

`files` lists the YAML files, relative to the recipe's directory.
`jolt build app.manifests` joins them into one stream,
`app.manifests.yaml`:

- Jolt splits each file into its documents, the parts that lines `---`
  separate.
- It leaves out empty and comment-only documents and publishes the others
  in order, each as it was written, comments included.

The job also checks each document. A document that isn't valid YAML, or
isn't a Kubernetes object with `apiVersion`, `kind` and `metadata.name`,
fails the job with the file, the document's position, its first line and
the error with its line and column. A `List` isn't split: list its items
as documents.

## Pinning images

A manifest usually names an image by a tag, such as
`registry.example/app:1.0`. A tag can be moved to another image later, so
the manifest alone doesn't say what the cluster will run. A digest,
`sha256:…`, names one image for good. `rule.k8s.images` writes the
digests of the images the build itself pulled or built into the
manifests:

```jolt
task app.release {
  requires = [app.image, redis]
  use rule.k8s.manifests { files = ["deployment.yaml"] }
  use rule.k8s.images
}
```

- `requires = [app.image, redis]` names the tasks that make the images:
  here `app.image` builds one with `rule.oci.build` and `redis` pulls one
  with `rule.oci.pull` (see [Container images](containers.md)). Each
  publishes an `image` artifact.
- `use rule.k8s.manifests` produces the manifests from `deployment.yaml`.
- `use rule.k8s.images` receives those manifests and rewrites them. The
  task's `manifests` artifact holds the rewritten stream.

`rule.k8s.images` reads the `image` artifacts of the direct dependencies,
the tasks in `requires`. It looks at each image field of a pod template
(the `image` of a container in a Deployment, a StatefulSet, a CronJob and
so on). A field that equals a built image's tag or a pulled image's
`name` is replaced with `<repository>:<tag>@<digest>`:

- `registry.example/app:1.0` becomes `registry.example/app:1.0@sha256:…`;
- `redis:7.4`, the `name` of a pull of `docker.io/library/redis`, becomes
  `docker.io/library/redis:7.4@sha256:…`.

The cluster pulls by the digest. Nothing else of the document changes.

Three cases to know:

- **An image pushed to another repository than its tag names.** Say where
  with `repositories`:
  `repositories = {"registry.example/app:1.0": "prod.example/team/app"}`
  writes that repository instead of the tag's.
- **An image no dependency matches.** It is a warning after the job's
  line, or with `k8s.strict = true` an error.
- **An image that already holds `@sha256:`.** It is left as it is.

## Validating

`rule.k8s.validate` checks the manifests against the schemas of the
Kubernetes API, so that a wrong type or a misspelled field is a build
error. The schemas aren't built into Jolt: you choose the Kubernetes
version by giving the rule that version's schemas.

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

- `kube.schemas` downloads an archive of the schemas, pinned by its
  SHA-256, and unpacks it ([Downloads](downloads.md)). The download is
  cached, so later builds send no request.
- `app.checked` requires it, and
  `schemas = kube.schemas.download.dir` reads the directory of the
  unpacked archive: the field `dir` of the artifact `download` of the
  task `kube.schemas`.
- `crds` lists YAML files of CustomResourceDefinitions, for the kinds
  that aren't part of Kubernetes itself.

`schemas` is a directory of the OpenAPI v3 documents of one Kubernetes
version, as the Kubernetes repository publishes them in
`api/openapi-spec/v3`. It can be a pinned download as above, a
`rule.git` checkout or a workspace directory.

Each document of the manifests is checked against the schema of its
`apiVersion` and `kind`. That schema comes from `schemas`, or from a
CustomResourceDefinition of `crds` or of the manifests themselves. The
check covers:

- types, required fields and enums;
- int-or-string values and quantities;
- with `strict` (the default), fields the schema doesn't define.

Every error is reported, not only the first. Each names the file, the
document's position, its kind, namespace and name and the field's path,
such as `spec.template.spec.containers[0].ports[0].containerPort`. Two
objects with the same group, kind, namespace and name are an error too.

A kind that has no schema is an error as well. For kinds whose schema
you don't have, `allow_unknown = ["monitoring.coreos.com/v1/*"]` leaves
their documents out of the validation; an entry is `<apiVersion>/<kind>`
or `<apiVersion>/*`.

A clean result is cached as the empty file `<task>.validated`: the
validation runs again only when the manifests, the schemas, the CRDs or
the params change. A failed validation isn't cached, so it runs again in
every build until the manifests pass.

Name the schemas' task otherwise than `k8s.schemas`: that name is the
task-scope address of `rule.k8s.validate`'s param `schemas`, the name by
which a task's body sets the param outside a use block.

## Helm charts

A Helm chart is a directory with a `Chart.yaml`, templates and default
values. `rule.helm.template` renders it into manifests, as
`helm template` does, with the values the task gives:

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

- `chart` is the chart's directory, here `chart` beside the recipe.
- `namespace` is the release's namespace.
- `values` lists values files, applied in order, and `set` single values,
  applied after them.
- `kube_version` is the Kubernetes version the chart is rendered for. It
  is required: without a cluster to ask, the task has to say it.

The job runs `helm template` in its [sandbox](../rules/sandbox.md),
without network and with empty Helm configuration directories, so
nothing of the machine's Helm setup influences the result. It reads every
file of the chart and the values files. Its output is the manifests. A
template error fails the job with helm's message.

`args` passes more arguments to `helm template`. `--dependency-update`,
`--repo` and the flags that a param replaces are refused there.

A task can render a chart and then pin and validate the result, with
`use rule.k8s.images` and `use rule.k8s.validate` after
`use rule.helm.template`, as after `rule.k8s.manifests` above.

### Chart dependencies

A chart can depend on other charts, which its `Chart.yaml` lists with a
version constraint such as `15.x`. Helm would normally download them when
asked, and what it gets depends on the day. A job has no network, and a
build must give the same result every time, so Jolt renders such a chart
from pinned charts only. Pinning is a step you run yourself, when you
add or update a dependency:

```console
$ jolt generate helm.lock deploy/chart
deploy/chart/jolt.helm.lock: + postgresql 15.5.1
wrote deploy/chart/jolt.helm.lock
```

`jolt generate helm.lock deploy/chart` resolves each dependency's version
constraint against its OCI registry or chart repository and writes
`jolt.helm.lock` next to `Chart.yaml`, with the exact version and digest
of each dependency. You check the lock file in.

A build then does the rest:

1. It fetches each locked chart with a job of the kind `helm.pull`, and
   checks its digest.
2. It stages the chart as `charts/<name>-<version>.tgz` in the job's copy
   of the chart, where `helm template` finds it.

A lock file that is missing, or older than the dependencies of
`Chart.yaml`, is an error that says to run `jolt generate helm.lock`. A
dependency already in the chart's own `charts/` needs no entry, and a
`file://` dependency is staged from its workspace directory.

See [jolt generate helm.lock](../reference/cli.md#jolt-generate-helmlock)
for how versions are chosen and where its credentials come from.

### A third-party chart

To render a chart that isn't in the workspace, such as a database's
published chart, fetch it with `rule.helm.pull` in a task of its own and
render it from another:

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

- `postgresql` names the chart, its exact version and its digest. The
  digest pins the content: a chart with another digest fails the job.
- `rule.helm.pull` publishes the artifact `chart`, with the archive and
  the chart unpacked in `dir`.
- `db.rendered` requires `postgresql` and reads that directory as
  `postgresql.chart.dir`.

Once fetched, the chart is found in the cache, and later builds send no
request.

## Kustomize overlays

A Kustomize overlay is a directory with a `kustomization.yaml` that
adjusts a base, usually a directory elsewhere in the repository.
`rule.kustomize.build` builds it into manifests:

```jolt
task app.prod {
  use rule.kustomize.build {
    inputs = glob("../../base/**") + glob("**")
  }
}
```

The recipe is in the overlay's directory, which is the rule's `dir` by
default. `kustomize build` runs in the root of the workspace, in its
sandbox and without network.

The job may read only the files of `inputs`, by default every file below
`dir`. That default is enough for a kustomization that reads nothing
outside its directory. An overlay reads its bases too, so it lists their
files as well: above, every file below `../../base` and every file below
the overlay's own directory.

Remote resources (a URL or a git repository), the `helmCharts` generator
and plugins fail the job: the job has no network, and Jolt passes
kustomize no flag that enables plugins.
