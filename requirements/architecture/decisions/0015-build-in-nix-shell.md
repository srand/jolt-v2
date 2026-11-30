# ADR-0015: Build Jolt with the Nix shell's GCC 16

- **Status:** accepted
- **Date:** 2026-11-28
- **Requirements:** constrains how Jolt itself is built (ADR-0001, ADR-0002, CXX-005)

## Context

- Jolt must be compiled with GCC 16 (ADR-0001). ADR-0002 builds it with
  legacy Jolt through `build.jolt`, whose included go++ build fetches and
  builds GCC 16 from source (legacy Jolt's `jolt.pkgs.gcc`).
- Building GCC from source takes a long time on every cache miss, fills
  the cache (the local caches had grown to 87 GB), and fails inside a Nix
  shell, where Nix's compiler wrapper makes GCC's own build fail on
  -Werror=format-security. So the legacy build had to run outside the
  Nix shell, while the new-Jolt build (`jolt.build`) runs inside it.
- `shell.nix` already provides GCC 16, the system libraries and the tools
  for the new-Jolt build (CXX-005, DSL-018).

## Decision

The legacy build no longer builds GCC: it runs inside the Nix shell of
`shell.nix` and compiles with the `gcc` and `g++` on PATH, its GCC 16.
`build.jolt` sets `GOPP_TOOLCHAIN=host` before including go++'s build, so
go++ builds with the same compiler, and Jolt's own tasks require no
toolchain task. ADR-0002's decision stands: legacy Jolt still builds Jolt.

## Alternatives considered

- **Keep building GCC 16 from source:** slow, large, and the reason the two
  builds needed different environments.
- **The machine's GCC outside Nix:** most distributions don't ship GCC 16,
  and it would make the compiler depend on the machine.

## Consequences

- Both builds run in the same Nix shell with the same compiler.
- The legacy build needs Nix: run it as `nix-shell --run 'python3 -m jolt
  build ...'` (AGENTS.md).
- The compiler is no longer a task whose identity legacy Jolt fingerprints:
  changing shell.nix's GCC doesn't by itself rebuild legacy artifacts.
  After a compiler change, clear the cache or use `--force`.
- Wrong if Nix's compiler wrapper (hardening flags) breaks a dependency's
  build that GCC from source built.

## Note (2026-11-30): the legacy build compiles through ccache

`shell.nix` builds ccache's masquerade directory (gcc, g++, cc and c++ that
are ccache) and names it in `JOLT_CCACHE_BIN`; `build.jolt` puts it first on
PATH for legacy Jolt's builds only, so `CC` and `CXX` stay `gcc` and `g++`, as
configure scripts want them. There is one cache for every checkout and worktree
(`$HOME/.cache/ccache`, `CCACHE_BASEDIR` the checkout,
`CCACHE_NOHASHDIR=1` because of `-g`, `CCACHE_COMPILERCHECK=content`). A
legacy build under another salt, or the same sources in another worktree,
compiles from the cache instead of from scratch. ccache is a developer tool
in the shell, not a dependency of Jolt: the new Jolt doesn't read these
variables, and its own builds use its own cache. Because the compiler check
is the content of the compiler driver, a change of shell.nix's GCC misses
the cache rather than reusing objects of the old compiler. go++'s C++ module
interface units aren't cacheable by ccache and always compile.
