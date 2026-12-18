# Backlog

Ideas recorded for later. Nothing here is a requirement or authorizes
work; each item needs a requirement or ADR first (AGENTS.md).

## Performance

Measured on 2026-11-27 with a fully cached `jolt build jolt.cli` in
nix-shell: 0.49 s.

- **Cache toolchain discovery between runs.** About half of a cached
  build is toolchain discovery, mostly its four trial links, which every
  process runs again. The result could be kept like the toolchain identity
  (IDENT-001). Safe for a driver in /nix/store, whose files never change;
  elsewhere it could be keyed only by the driver's file metadata and
  PATH, a weaker guarantee. Decision needed.
- **Place artifacts without copying.** Each build copies requested
  artifacts into .jolt/out (ENGINE-004) and re-hashes them to check the
  cache (CACHE-001): for jolt.cli, a 136 MB binary. Hard links or
  copy-on-write copies (reflinks) would avoid the copy; the integrity
  check is a separate question.
- **Prefer performance cores (ENGINE-005).** On CPUs with performance,
  efficiency and low-power cores, such as the Core Ultra 9 285H, a job
  pinned to a low-power core runs about twice as slowly: session.cpp took
  65 s there and 31 s on a performance core. Options: grant CPUs in order
  of speed (recommended); count CPUs without pinning, letting the kernel
  place jobs; or both, granting a set of CPUs of the same speed.
- **Split src/engine/session.cpp.** It takes 31 s to compile at -O2, 81%
  of it in optimization and code generation of one large translation
  unit. Several smaller files would compile in parallel.

## From the 2026-12-10 TODO walk-through

- **Containers as services during a job.** For example a Selenium server
  for a test run: start an image in its own sandbox sharing the job's
  private network namespace, wait until ready, stop it with the job.
  Parked by the user.
- **rule.kbuild.** Linux kernels and out-of-tree modules. A dry-run import
  of Kbuild's make graph isn't reliable (recursive makes run under -n,
  generated config decides the objects, multi-pass vmlinux link); phase
  jobs (config+prepare, vmlinux, modules) are the likely design. Parked by
  the user.
- **jolt inspect marks final presets** as a value's origin and in a
  preset's uses (ENGINE-009, inspect.schema.json).
- **Link groups for cgo and Rust `cc = true` links** (GO-001, RUST-001),
  as cxx.link has on every gcc/clang link but macOS (CXX-004 rule 14).
  Also check clang targeting the MSVC ABI on Windows, whose link.exe or
  lld-link may not accept -Wl,--start-group.
- **Zig:** modules shared across tasks (--dep, -M); a cached job per
  toolchain and target that builds compiler_rt and libc once.
- **Python:** a `${toolchain.python}` placeholder for other rules'
  commands; a depfile of the modules each pytest file imports.
- **Self-contained executables: collect host libraries too.** CXX-003
  rule 4 places only the shared libraries of deps.shared beside an
  executable (rpath $ORIGIN); the toolchain's run-time libraries
  (libstdc++.so.6, libgcc_s.so.1) and linked system libraries (libz.so.1)
  stay on the machine, and a job that runs the program reads them there
  (SANDBOX-001 rule 19, 2026-12-15). Some cases want everything in the
  artifact, for example to deploy or package a program for machines
  without the same libraries: an option (per task or configuration) that
  copies every library the executable resolves to, the host's included,
  and possibly the dynamic loader (run through it, or patch PT_INTERP).
  Open: the artifact's fingerprint must then cover those files' content;
  glibc itself (libc.so.6, ld-linux) and libraries tied to the kernel or
  drivers usually can't move between machines; licensing of what is
  shipped. Requested by the user, 2026-12-15.
- **jolt fix.** Apply the formatted files that rule.lint's format mode
  keeps (LINT-001, its lint and formatted session artifacts) to the
  workspace, refusing a file changed since its job read it; possibly
  clang-tidy's fixes too (CXX-010). Deferred by the user 2026-12-15.
- **Signing (SIGN).** Sign artifacts before publishing: Authenticode with
  osslsigncode, macOS codesign, minisign and GPG signatures, keys from
  caps.secret (SANDBOX-007), the fingerprint covering the public
  certificate; notarization and cosign later. Delayed by the user
  2026-12-15.
- **Vulnerability scanning (SBOM-002, GO-004).** Scan the SBOM of
  SBOM-001 with osv-scanner or grype, covering every ecosystem and the
  C/C++ downloads, in two modes: against a vulnerability database pinned
  like any download (offline, cached, reproducible; updating it is a pin
  bump) and fresh (never cached, caps.network, live database, like
  oci.push, for nightly CI). A severity threshold that fails the build, an
  ignore list with reasons and expiry dates, SARIF and JUnit reports and
  findings in the ENGINE-015 report. Plus rule.go.vulncheck, whose call
  graph analysis reports only reachable vulnerabilities. Secret scanning
  (gitleaks) and SAST (semgrep) as rule.lint presets. Parked by the user
  2026-12-15.
- **Automatic license scanning (SBOM-001).** Identify licenses from the
  text of license and source files (SPDX license matching) for components
  that declare none (Go modules, tasks without rule.sbom.license) and to
  fill in licenseConcluded; the sbom artifact already holds copies of the
  license files for a scanner. Deferred by the user 2026-12-15.

## Artifact layout and job-computed values (2026-12-18)

Both kept as they are for now by the user 2026-12-18, for future
consideration. Drafts DSL-036 and DSL-037 record the first proposals; a
review found problems with both (below).

- **Artifact layout.** A named artifact's files are placed at their path in
  the producing job's output (ENGINE-004 rule 11), so a job that writes
  into html/ gives site/html/html/ (also tree/tree/ for rule.tree and
  crates/crates/ for rust). DOCS-001 and DOCS-002 currently meet their
  scenarios through a placement special case for rule.mkdocs and
  rule.doxygen (docs::RootedArtifact in src/engine/session.cpp) that no
  requirement allows. Goal: everything legacy Jolt's artifact.collect could
  do (dest directory, rename, flatten, cwd, symlinks), everywhere.
  - Draft DSL-037, place <source> at "<dest>" [from <dir>] [flatten] in
    export blocks. Problems: renames, flattening and merges break ADR-0020's
    single read-only bind mount of a dependency artifact; collisions inside
    directory outputs can't be evaluation errors; outputs() patterns clash
    with DSL-031 rule 2; flatten isn't legacy's (recursive); one file gets
    two paths (in its task and for dependents), which reaches fingerprints,
    depfiles, prefix maps and scheduler.proto's DependencyArtifact; a
    second layout language beside rule.tree's map.
  - Alternatives: (A1) an artifact root, export html in outputs("html/")[0]
    { ... }: the artifact is one output directory's contents, known at
    evaluation, one bind mount of a subdirectory, covers cwd and fixes
    tree/ and crates/ too; (A2) finish rule.tree as the one re-layout tool,
    adding rename, flatten, patterns and following links to its
    { dest = source } map; (A3) an export-level files map materialized by
    an implicit tree job (copies every rooted artifact); (A4) layout at
    publication as legacy did, which fails on one cache entry per job
    (doxygen's html and xml). The reviewer recommended A1 + A2.
- **Values a job computes.** SBOM-001 rule 15 wants rule.sbom.license to
  export a map of the license files' hashes, known only after its job ran;
  artifact fields are evaluated before any job runs. The SBOM-001
  implementation exports the path of a license.json manifest instead and
  leaves out expression (a deviation from rule 15).
  - Draft DSL-036, job_value(<output file>) fields: a JSON file converted to
    the export's type, deferred at evaluation and only passed on whole.
    Problems: the type isn't in the job's fingerprint (a changed type still
    hits a value that doesn't convert); collection over deps and Python
    jobs' waiting (DSL-025 rule 6) unspecified; cache.proto and
    scheduler.proto changes not listed; the value is stored twice; a
    general feature for one reader that Jolt performs itself.
  - Alternatives: (B1) typed values declared by the job kind (values("x")
    beside outputs()), in the job's fingerprint, stored once in the
    artifact record, perhaps for Jolt's own job kinds first; (B2) evaluate
    a block that reads a computed value after its producer has run, so the
    value is ordinary (dynamic graph, needs an ADR beside ADR-0004; inspect,
    the LSP and compdb can't see those jobs before a build); (B3) a JSON
    file with a schema that consumer jobs read. The reviewer recommended B1.
