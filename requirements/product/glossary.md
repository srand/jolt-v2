# Glossary

| Term | Meaning | Not to be confused with |
| --- | --- | --- |
| Jolt | This product | |
| legacy Jolt | The current Python implementation of Jolt, which this product replaces | not: Jolt |
| workspace | Directory tree, marked by a `jolt.workspace` file at its root, that holds the recipes of one build | |
| included workspace | Workspace inside another workspace, listed in its `include`, whose recipes, with its own rules, are part of the including workspace's build (DSL-022) | not: subproject, nested workspace |
| remote include | Included workspace fetched as an archive pinned by its URL and SHA-256, listed in `include` as `{ url, sha256 }` (DSL-024) | not: channel, overlay |
| joltpkgs | Repository of recipes that build third-party packages, such as zlib and OpenSSL, for use as an included workspace; a project separate from Jolt, with its own requirements (https://github.com/srand/joltpkgs) | not: the builtin rules, nixpkgs |
| output directory | `.jolt` at the workspace root, where Jolt writes its output; never part of recipe discovery | |
| recipe | A file named exactly `jolt.build`, at most one per directory | not: `*.jolt` (legacy Jolt's Python recipes) |
| task | Named, parameterizable unit of work defined in a recipe | not: target, rule |
| abstract task | Task defined with `abstract task`, only a base for the tasks derived from it (`task <name> : <base>`); never built, requested, required or listed itself, and may leave params unbound (DSL-019) | not: template, preset, class |
| build request | A task to build, with parameter bindings and an optional configuration, as given to `jolt build`: `<task>[:<param>=<value>[,<param>=<value>...]][@<config>][:<job>]`, the parameters after one colon and separated by commas (for example `lib:debug=true,opt=2@linux-amd64-gcc`, DSL-004); a bare `jolt build` requests the task named `default` | not: target |
| task instance | A task with all of its parameters bound | not: variant, configuration |
| job | Unit of scheduling and execution; may produce an artifact, create jobs, or both | not: action, step, executor |
| rule | Reusable recipe logic (for example the builtin C/C++ rules) that tasks use; never runs by itself | not: task |
| family | The first part of a rule's name (`cxx` for `rule.cxx.library`), or the name its `family` line gives; its rules' params are addressed in task scope as `<family>.<name>`, and cxx, cmake, meson, http and googletest belong to the builtin rules (DSL-008) | not: namespace, prefix |
| task scope | A task's values outside use blocks, from its own assignments, file blocks, presets and unassigned uses' provides, addressed as `<family>.<name>` (DSL-008) | not: use block |
| rule result | The symbol a use line is assigned to (`pp = use rule.<name>`), whose fields are what the rule provides; read in later use blocks, export blocks and file blocks (DSL-008) | not: artifact |
| fingerprint | BLAKE3 hash of everything that influences a job's result, including the fingerprint format version (IDENT-001) | not: hash, digest, identity, key |
| include record | The headers one compile read and their content hashes, stored in the cache under the compile's base fingerprint (IDENT-002) | not: manifest, depfile |
| generator | A builtin command of jolt generate that writes a file for another tool or for the workspace, such as compdb (the compilation database) or maven.lock (a Maven lock file) (CLI-002) | not: generated source, rule |
| traceback | The list of a program's active function calls that it prints or records, such as on SIGQUIT (go++) or with std::stacktrace, each frame named by function and, with line tables, source file and line (CXX-018) | not: stack trace of a build error |
| compilation database | `compile_commands.json` in clang's JSON Compilation Database format, which jolt generate compdb writes for the requested tasks and their dependencies, with real paths on the client (IDE-002) | not: include record, compdb record |
| compdb record | The compiles an opaque job ran, with the generated files they read, recorded in its artifact at its fixed paths and read only by jolt generate compdb (IDE-002) | not: compilation database, depfile |
| coverage data | Per source file, the hit counts of its executable lines, the call counts of its functions and which of its branches were taken, in Jolt's own format, that a test job collects and coverage.report jobs merge (COVERAGE-001) | not: coverage report, profile |
| coverage report | The HTML pages, html/index.html and one page per listed file, that a coverage.report job writes from merged coverage data into a coverage artifact (COVERAGE-001) | not: coverage data, test report |
| base fingerprint | A compile's fingerprint without header contents, with only the paths of its candidate headers (IDENT-002) | not: fingerprint |
| workspace tree | Merkle tree of the BLAKE3 hashes of the workspace's files, indexed by the client and pushed to the shared cache's workspace object store for remote builds (DIST-001) | not: snapshot, checkout |
| build priority | A build's rank for the scheduler, -10 to 10, capped by the token's role (DIST-001) | |
| artifact | Cached output of a job, keyed by its fingerprint | not: output, package, result |
| Kubernetes manifests | A YAML stream of Kubernetes objects, one document each with apiVersion, kind and metadata.name, that a task publishes in its manifests artifact (K8S-001) | not: image manifest (OCI), include record |
| Helm chart | A directory with a Chart.yaml, templates and default values, or its .tgz archive, that helm template renders into Kubernetes manifests (K8S-002) | not: Helm release (an installed chart in a cluster) |
| build | One `jolt build` invocation: its root jobs and every job they created | |
| staging | Job state: assigned to a worker that is preparing its sandbox and fetching its inputs | not: running |
| local cache | Cache on the machine that runs the client or a worker: artifacts, include records and the unpacked roots of images that jobs run in (CACHE-001, SANDBOX-008) | not: client cache |
| shared cache | The cache all builds share over the network | not: remote cache, cache server |
| hold | A build's protection of an artifact from eviction | not: lease, lock, pin (reserved for a later feature) |
| worker | Process that runs jobs, with an OS, an architecture and toolchains | not: executor, agent, node |
| cluster directory | Directory on the cluster's machine, made by `jolt cluster init`, that holds the cluster's CA, server certificate, server configurations, token stores and join secrets (DIST-008) | |
| join string | Credential starting `jolt_join_` that names a cluster's servers, pins its CA and carries a role's join secret; `jolt cluster join` trades it for a per-machine token (DIST-008) | not: token |
| scheduler | Assigns ready jobs to workers | not: coordinator, master |
| client | The `jolt` process that a developer or CI runs | not: CLI (as a component name) |
| toolchain | Compiler suite (gcc, clang or msvc), or a go, rust, zig, python, perl, java or dotnet toolchain (GO-001, RUST-001, ZIG-001, PYTHON-001, PERL-001, JAVA-001, DOTNET-001), installed on the machine, provided by a task (DSL-016) or found inside a configuration's image (SANDBOX-008), identified by its kind, version and files: for C/C++ the hashes of its programs and runtime files and the contents of its default include directories and sysroot, for go its GOROOT, for rust its sysroot, or for a distribution's rustc under /usr only rustc, cargo, lib/rustlib/ and the libraries rustc loads, for zig its executable and library directory, for python its interpreter and standard library, with the content of its packages file when it has one, for perl its interpreter and core library directories, with the content of its modules file when it has one, for java its JDK home, with the content of its Maven lock file when it has one, for dotnet its dotnet root and target framework, with the content of its NuGet lock file when it has one (IDENT-001, RUST-001, ZIG-001, PYTHON-001, PERL-001, JAVA-001, DOTNET-001) | |
| Maven lock file | The file a java toolchain definition names with lock, written by jolt generate maven.lock: every Maven jar of the resolved dependency graph with its sha256 and direct dependencies, and the hash of the definition's inputs, which tells a stale lock (JAVA-001, JAVA-002) | not: hold; not a lock in the sense of mutual exclusion |
| NuGet lock file | The file a dotnet toolchain definition names with lock, written by jolt generate nuget.lock: every NuGet package of the resolved dependency graph for the toolchain's target framework with the sha512 of its .nupkg and its direct dependencies, and the hash of the definition's inputs, which tells a stale lock (DOTNET-001, DOTNET-002) | not: NuGet's own packages.lock.json; not a lock in the sense of mutual exclusion |
| configuration | Named set of attributes in `jolt.workspace`: target OS, architecture, toolchain, optional toolchain version and sysroot, any other attributes, and an execution platform | not: platform, profile, variant |
| Nix environment | The variables and store path closure of the Nix shell of a configuration, named in its config block or else in the workspace block, in which its jobs' toolchains, host programs and system libraries are found (DSL-045, DIST-005) | not: Nix shell (the file, such as `shell.nix`, that it is made from) |
| execution platform | The OS and architecture a configuration's jobs must run on (`exec`); defaults to the target's own | not: target, host |
| resources | The CPUs, memory and time limit a job declares; used for scheduling and stopping hung jobs, never part of its fingerprint | not: requirements, limits, quota |
| job kind | The primitive a job uses (for example `cxx.compile`), or `job` for a plain job block | not: job type |
| sandbox | The confinement every executing job runs in: it reads only declared inputs, dependency artifacts, its toolchain and declared host programs, writes only its own directories, and has only a private loopback network, unless its rule grants it caps.network (SANDBOX-004) | not: container, jail |
| audit | A build that checks its jobs for sandbox violations and fails those that break a sandbox rule, naming what they reached for; asked for with `--audit` or `audit = true` in the workspace block. Other builds confine their jobs the same way without checking them (SANDBOX-011) | not: strict mode, detection |
| host program | A program installed on the machine that runs a job (for example `python3`), defined once with `host` in a `*.rules` file (or built into Jolt), used in rules with `use host.<name>`, and fingerprinted by its executable's hash; python3 is a fallback that python jobs use when the workspace doesn't define it (DSL-025) | not: tool (built by a task), toolchain |
| primitive | A job kind implemented in C++ inside Jolt (sandboxed command, C/C++ compile, link, archive) that rules use | not: rule |
| named artifact | One of several artifacts a task publishes, such as `headers` or `archive` | |
| class | Reusable set of task definitions in a `*.classes` file | not: rule, template |
| task reference | An element of a class param of type `list<task>`: a requires entry (task name, optional `@<config>`, bindings and `private`) given as a value, which the class uses in its tasks' `requires` (DSL-038) | not: tool, task instance |
| preset | Named group of values in a `jolt.build`, applied to tasks with `use preset.<name>`; not a task (DSL-020) | not: profile, class, task |
| final preset | A preset applied with `use final preset.<name>`: nothing applied to the task after it may set with `=` an address it sets with `=`, and its `+=` values come after everything else, so no task drops them (DSL-020, DSL-027) | |
| enum type | Type written `enum { a, b, ... }` whose values are the names it lists, written bare, as in `warnings = extra` (DSL-041) | not: allowed values (`string in [...]`), string |
| local | Name for a value inside one block, defined with `let <name>[: <type>] = <expression>`; immutable, visible from its `let` to the end of the block, and never seen by rules (DSL-029) | not: param, task-scope value, variable |
| component | Named instance in a `jolt.build` that applies one or more classes and holds their shared values | not: project, module |
| range | The ints an int param allows, declared after its type as `in <min>..<max>`, `in <min>..` or `in ..<max>`, both ends included; a value outside it is an error where the value was given (DSL-043) | not: list of allowed values (`in [...]`), enum type |
| check | A question a recipe asks the configuration's toolchain, such as whether a header exists or how large a type is, with a check function (`cc.has_header(...)`, CXX-019); its answer comes from a check job, a cached job that the task's evaluation waits for (DSL-044) | not: test (a program that is run), lint (LINT-001), `aint check` |
