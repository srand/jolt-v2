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
