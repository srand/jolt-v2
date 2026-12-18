# ADR-0023: Read and edit YAML with a go++ package, x/yaml

- **Status:** accepted (2026-12-17)
- **Date:** 2026-12-17
- **Requirements:** K8S-001, K8S-004, K8S-005, K8S-006; builds on ADR-0001
  and ADR-0021

## Context

The Kubernetes rules need Jolt itself to read YAML, and in one case to edit
it:

- K8S-001 splits YAML files into documents and checks that each is a mapping
  with apiVersion, kind and metadata.name, reporting errors with line and
  column.
- K8S-004 changes the value of image fields and must leave every other byte
  of a document as it was, comments and order included (K8S-004 rule 4).
- K8S-005 reads Chart.yaml and a chart repository's index.yaml on the client
  (jolt generate helm.lock) and in helm.pull jobs.
- K8S-006 reads manifests and CustomResourceDefinitions and validates them
  against OpenAPI schemas, naming each error by the field's path.

Neither Jolt nor go++ reads YAML today: go++'s `encoding/` has json, csv,
pem, base64, binary and hex. Jolt's own files (recipes, client.conf, lock
files) are not YAML. Go's standard library has no YAML package either; Go
programs use gopkg.in/yaml.v3, whose `yaml.Node` keeps each node's kind,
style, tag, line, column and comments.

go++ ports Go's packages with Go's API, and packages from outside Go's
standard library live under go++'s `x/` (x/grpc, x/protobuf, x/pflag, x/zstd).
What go++ lacks is added to go++, not worked around in Jolt (ADR-0021,
`../principles.md`). Jolt adds no third-party C++ library without a decision
(AGENTS.md), and every dependency must be compatible with GPLv3 (ADR-0013).

## Decision

YAML is read, and edited, through a new go++ package `x/yaml`, a port of
gopkg.in/yaml.v3's API (`Unmarshal`, `Marshal`, `Decoder` for streams of
documents, `Node`), with one addition: each `Node` records the byte offsets
of its start and end in the input. Jolt uses it for every YAML it reads and
does not parse YAML itself.

- K8S-004 edits by offsets: it finds the image scalars through `Node` and
  replaces their bytes in the original text, keeping each replacement's
  quoting style, so the rest of the document is untouched. It never
  re-encodes a document with `Marshal`.
- YAML 1.2 core schema, as yaml.v3 parses it: `yes`/`no` are strings, as
  Kubernetes reads them (sigs.k8s.io/yaml, also yaml-based).
- Errors carry line and column, which K8S-001 rule 4 and K8S-006 rule 5
  report.
- Limits against hostile input (alias expansion, the "billion laughs", and
  nesting depth) are those of yaml.v3; a document exceeding them is a parse
  error, not unbounded memory. Manifests and index.yaml come from the
  workspace and from chart repositories, so they are untrusted input.

## Alternatives considered

- **A YAML reader in Jolt (src/util).** Smaller at first, but a second copy
  of a general-purpose parser outside the framework that owns Jolt's
  encodings, which ADR-0021's "add it to go++" rule exists to avoid; other
  go++ users could not use it.
- **A C or C++ library (libyaml, yaml-cpp, rapidyaml).** A new third-party
  dependency, linked statically for musl (ADR-0016); yaml-cpp throws and
  allocates per node, libyaml is a low-level event API that still needs the
  node model built on it, and none keeps byte offsets for in-place editing
  in the form K8S-004 needs (rapidyaml comes closest). It also wouldn't give
  Go's API, which every other encoding in go++ follows.
- **Convert with a host program (yq) in jobs.** Doesn't serve the client
  (jolt generate helm.lock) and adds a host program to every manifests rule.
- **Do nothing: only host programs touch YAML.** kubeconform could validate
  and kustomize's images transformer could pin digests, but K8S-001's checks,
  K8S-005's lock and error messages that name Jolt's inputs would all be
  lost or depend on several external tools.

## Consequences

- go++ gains x/yaml before K8S-001 can be implemented; it is go++ work, done
  and pushed in the go++ repository, then picked up through the submodule.
- K8S-004's byte-preserving edit depends on the offsets addition; if it
  proves hard to keep exact for every scalar style, K8S-004 rule 4 would have
  to be relaxed (a requirement change), which is how we'd know this part was
  wrong.
- Later YAML inputs (GitHub workflow files, OpenAPI documents in YAML,
  docker-compose) reuse the same package.
- Fuzzing x/yaml with hostile documents belongs to go++'s tests; Jolt's tests
  cover the errors it reports.
