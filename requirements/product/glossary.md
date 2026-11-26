# Glossary

| Term | Meaning | Not to be confused with |
| --- | --- | --- |
| Jolt | This product (working name "jopp") | |
| legacy Jolt | The current Python implementation of Jolt, which this product replaces | not: Jolt |
| workspace | Directory tree, marked by a `jolt.workspace` file at its root, that holds the recipes of one build | |
| output directory | `.jolt` at the workspace root, where Jolt writes its output; never part of recipe discovery | |
| recipe | A file named exactly `jolt.build`, at most one per directory | not: `*.jolt` (legacy Jolt's Python recipes) |
| task | Named, parameterizable unit of work defined in a recipe | not: target, rule |
| task instance | A task with all of its parameters bound | not: variant, configuration |
| job | Unit of scheduling and execution; may produce an artifact, create jobs, or both | not: action, step, executor |
| rule | Reusable recipe logic (for example the builtin C/C++ rules) that tasks use; never runs by itself | not: task |
| fingerprint | Hash of everything that influences a job's result | not: hash, digest, identity, key |
| artifact | Cached output of a job, keyed by its fingerprint | not: output, package, result |
| build | One `jolt build` invocation: its root jobs and every job they created | |
| staging | Job state: assigned to a worker that is preparing its sandbox and fetching its inputs | not: running |
| local cache | Cache on the machine that runs the client or a worker | not: client cache |
| shared cache | The cache all builds share over the network | not: remote cache, cache server |
| hold | A build's protection of an artifact from eviction | not: lease, lock, pin (reserved for a later feature) |
| worker | Process that runs jobs, with an OS, an architecture and toolchains | not: executor, agent, node |
| scheduler | Assigns ready jobs to workers | not: coordinator, master |
| client | The `jolt` process that a developer or CI runs | not: CLI (as a component name) |
| toolchain | Installed compiler suite (gcc, clang or msvc) identified by version and binary hash | |
