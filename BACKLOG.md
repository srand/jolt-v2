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
