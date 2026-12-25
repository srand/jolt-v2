# ADR-0016: Build Jolt with GCC 16 for musl and link the jolt binary statically

- **Status:** accepted
- **Date:** 2026-11-29
- **Requirements:** constrains how Jolt itself is built (ADR-0001, ADR-0002, ADR-0015); serves the server images (ADR-0014, DIST-004, CACHE-003) and the client and worker on Linux (principles.md, Platforms per component)

## Context

- Jolt is built in the Nix shell of `shell.nix` with its GCC 16 (ADR-0015),
  against glibc, and links libstdc++ and libgcc statically
  (`-static-libstdc++ -static-libgcc` in `build.jolt` and go++'s build); glibc,
  OpenSSL, zlib and liburing stay dynamic. The binary therefore needs a glibc
  at least as new as the Nix shell's (2.44) on the machine that runs it, and
  the Nix store paths of its libraries, unless they are provided otherwise.
- ADR-0014 assembles the scheduler's and the shared cache's container images
  from a statically linked jolt binary and a minimal base image, and leaves
  open how far the binary can link statically ("glibc's limits on static
  linking need to be checked").
- glibc doesn't support fully static programs well: NSS, iconv and dlopen
  need the shared glibc at run time. go++ doesn't use NSS for name resolution
  (it has its own resolver, which reads resolv.conf, hosts and nsswitch.conf
  itself), but a static glibc binary is still an unsupported configuration.
- musl supports fully static linking. The pinned nixpkgs has GCC 16.2.0 for
  musl (`pkgsMusl.gcc16Stdenv`, `pkgsStatic.gcc16Stdenv`) and static musl
  builds of OpenSSL, zlib, liburing and googletest; none of them is in
  cache.nixos.org, so each machine builds them from source once per nixpkgs
  pin.
- The Nix shell's compiler is also the toolchain that Jolt's own tests drive
  (CXX-005, DSL-018: rules/system.rules links OpenSSL, zlib, liburing and
  libstdc++exp found through NIX_LDFLAGS), and legacy Jolt builds go++'s
  dependencies (OpenSSL, zlib, liburing, SQLite, libpq, googletest) from
  source with it.

## Decision

`shell.nix` provides GCC 16 targeting musl (x86_64-unknown-linux-musl), and
both builds (legacy Jolt's `build.jolt` and the new Jolt's `jolt.build`) link
the jolt binary and the test program fully statically (`-static`), against
static musl builds of OpenSSL, zlib, liburing and googletest. The result is
one executable with no dynamic dependencies, which runs on any Linux of its
architecture and is what ADR-0014's images contain.

Details:

- The toolchain is native musl (`pkgsMusl`), with `gcc` and `g++` unprefixed
  on PATH, so that `GOPP_TOOLCHAIN=host` (ADR-0015) and Jolt's toolchain
  discovery (CXX-005) keep finding it by name; the libraries are their static
  variants.
- Anything in go++ that doesn't work on musl is fixed in go++, not worked
  around in Jolt (principles.md, ADR-0003).
- ADR-0015's decision stands: legacy Jolt still builds Jolt in the Nix shell
  with its GCC 16; only the C library and the linking change.

## Alternatives considered

- **Keep glibc, link dynamically (do nothing):** the binary depends on the
  machine's glibc version and on the Nix store or a distribution for OpenSSL,
  zlib and liburing; the server images need a glibc base image, which
  ADR-0014 rejected in spirit (a base image's library versions). No rebuild
  of the toolchain, no malloc change.
- **glibc, fully static (`-static`):** keeps glibc's faster malloc and the
  cached toolchain (no GCC rebuild), and go++ avoids NSS; but static glibc is
  unsupported upstream (NSS, iconv, dlopen, and warnings for getaddrinfo and
  getpwnam if anything links them), so a later dependency could break it at
  run time rather than at link time.
- **musl via `pkgsStatic` (a cross toolchain):** gives static libraries by
  default, but its compilers are prefixed (`x86_64-unknown-linux-musl-gcc`),
  which `GOPP_TOOLCHAIN=host` and Jolt's toolchain discovery don't look for
  without extra symlinks or settings.

## Consequences

- One static binary for the client, the worker and both servers on Linux;
  ADR-0014's images need no libraries from their base image.
- The first `nix-shell` on a machine builds GCC 16 for musl and the musl
  libraries from source (expect an hour or more), once per nixpkgs pin; the
  Nix store keeps them. A binary cache of our own would avoid it on CI.
- musl's malloc is slower than glibc's for multi-threaded, allocation-heavy
  programs such as Jolt. If it costs too much, linking another allocator
  (for example mimalloc) is a separate decision with its own dependency.
- musl's default thread stack is small (128 KiB): go++'s runtime must give
  the threads it starts an explicit stack size, and code that recurses deeply
  on a thread rather than a fiber must be checked.
- Jolt's tests then compile their test projects with the musl toolchain, and
  link system libraries statically (DSL-018 resolves lib<name>.a when there
  is no lib<name>.so). Tests that assume glibc behavior must be fixed.
- legacy Jolt builds go++'s dependencies from source with the musl toolchain
  (SQLite, libpq included); each must build there, as with ADR-0015's
  hardening flags.
- Wrong if: go++'s test suite can't be made to pass on musl in go++; a
  cached `jolt build jolt.cli` (0.49 s on 2026-11-27, BACKLOG.md) or the unit
  test suite becomes more than 20% slower and an allocator doesn't fix it; or
  GCC 16 for musl doesn't build from the pinned nixpkgs.
- Note (2026-11-29): the allocator is mimalloc (3.5.3, pkgsMusl's, as a
  static library from `shell.nix`), linked into the jolt binary and the test
  program in both builds (`syslib mimalloc` in `rules/system.rules`; the
  whole archive in `build.jolt`). It defines malloc, free, realloc, calloc,
  aligned_alloc, posix_memalign, malloc_usable_size and musl's internal
  `__libc_malloc`, and the binaries have none of musl's mallocng. With
  musl's own malloc, a cached `jolt build jolt.cli` was 15% to 30% slower
  than on glibc (median 0.89 s against 0.775 s, and 1.23 s against 0.95 s
  under heavier load): `perf` showed contention on mallocng's lock, with ten
  times the context switches. With mimalloc, paired runs under the same load
  against master on glibc gave 0.790 s against 0.830 s and 0.690 s against
  0.770 s (medians of 20 runs or more), 5% to 10% faster, and the unit test
  suite took 321.6 s against 311.9 s (+3%, 1112 tests). Both are within
  the 20% above.
- Note (2026-12-25): on x86-64 Linux the jolt binary and the test program
  define memcpy, memmove and memcmp themselves (`src/mem/fast.cpp`), in
  place of musl's, in both builds; the user chose that on 2026-12-25, after
  a profile of a build that runs nothing. musl's memcpy copies byte by byte
  up to an aligned address and then with `rep movsq`, whatever the size,
  and its memcmp compares byte by byte; most of Jolt's copies and
  comparisons are of a few dozen bytes (names, paths, digests), where that
  costs several times what is needed. The replacements copy up to 64 bytes
  with a few moves of fixed sizes that may overlap, compare 8 or 16 bytes
  at a time, and use `rep movsq` for large sizes, as musl does. They are
  the C library's functions for the whole program, musl's own code and the
  other libraries included: the program calls `jolt::mem::Fast()`, so the
  linker takes their object before it reads libc.a, and never takes
  musl's. Other processors and Windows keep their C library's. Measured on
  the reference workspace (2,000 tasks, 20,000 compiles, medians, the
  build before against the one with them): a build that runs nothing 0.80 s
  against 0.73 s (CPU time in user mode 1.60 s against 1.25 s, 20 runs
  each), and the same with `--evaluate` 3.50 s against 2.71 s (13.46 s
  against 9.69 s, 6 runs each). The tests `MemFast.*` compare them with
  byte loops at every size up to 300 bytes and around the larger sizes
  where they change how they copy, at different alignments and with
  overlapping regions. Wrong if a profile on another x86-64 processor shows
  them slower than musl's, or if a musl with faster ones is pinned: then
  the file goes.
