# ADR-0026: CMake builds of go++ and Jolt, beside the Jolt builds

- **Status:** proposed
- **Date:** 2026-12-25
- **Requirements:** none directly; constrains how Jolt itself is built
  (ADR-0002, ADR-0015, ADR-0016) and changes one sentence of
  `../principles.md` ("Built by legacy Jolt")

## Context

- The user asked for CMake builds of go++ and Jolt on 2026-12-25.
- Jolt and go++ each have two build descriptions, and both need a Jolt:
  `build.jolt` needs legacy Jolt (the Python package, ADR-0002), and
  `jolt.workspace` with `jolt.build` needs a jolt binary, which someone has
  to have built already. Whoever has neither can't build Jolt, and can't
  use go++ in a project of their own that isn't built with Jolt.
- ADR-0002 rejected CMake and Meson because they "would redo the toolchain
  and dependency provisioning that legacy Jolt already handles for go++",
  and concluded "No other build system is added to the repository";
  `../principles.md` says "Do not add CMake, Meson or another build
  system."
- Since ADR-0015 and ADR-0016, legacy Jolt no longer provisions the
  toolchain or the libraries of Jolt's own build: the Nix shell of
  `shell.nix` provides GCC 16 for musl and every library as a static musl
  library, and it has `cmake` and `ninja` too, for the tests of rule.cmake
  (CMAKE-001). The reason ADR-0002 gave against CMake no longer holds for
  a build that finds its dependencies on the machine.
- The quality gates (`../../verification/quality_gates.yaml`) run the
  legacy build. The ADR-0021 check and the tutorial's check (DOCS-003) are
  tasks of the two Jolt builds.

## Decision

go++ and Jolt each get a CMake build, as an additional way to build them
for those who have neither Jolt. The legacy build stays the reference for
the quality gates, and the new Jolt's build stays what a change is built
and tested with; CMake is part of no gate.

Details:

- go++'s `CMakeLists.txt` (with `cmake/GoppSystemLibrary.cmake`) builds
  what its `jolt.build` builds: the library `gopp` and the libraries of
  `x/`, `drivers/` and `compress/bzip2` as targets with the aliases
  `gopp::gopp`, `gopp::grpc`, `gopp::cmd` and so on, the protoc plugin
  `protoc-gen-gopp`, and, unless go++ is a subdirectory of another project,
  the test program `gopp_tests`, registered with CTest. It works on its own
  and through `add_subdirectory`.
- Jolt's `CMakeLists.txt` takes go++ from the submodule with
  `add_subdirectory(third_party/go++)`, generates the C++ of
  `requirements/contracts/scheduler.proto` and `cache.proto` with the
  machine's protoc and the protoc-gen-gopp it built (ADR-0010), and builds
  the vendored BLAKE3 (ADR-0009), Jolt's library, the `jolt` client and the
  test program `jolt.tests`, registered with CTest.
- The CMake builds compile what the Jolt builds compile, with their
  settings: C++26 with `-freflection`, `-Wall -Wextra -pedantic -Werror`,
  `-O2` (go++: with `-g`, as its `build.jolt`; Jolt: with `-g1` and
  `NDEBUG`, as `jolt.build`), programs linked fully statically
  when the compiler targets musl (ADR-0016), with mimalloc in Jolt's.
  Sources are found by the same patterns, so a new source file needs no
  change to them.
- They build no dependency: OpenSSL, zlib, liburing, libzstd, liblz4,
  liblzma, libbz2, mimalloc and googletest are found on the machine. The
  compiler's own search paths are asked first (`-luring`), which is how the
  Jolt builds link them (DSL-018) and how the Nix shell's compiler finds
  them; a CMake package or a pkg-config module is asked only for a library
  the compiler doesn't find, because it can be another compiler's: in the
  Nix shell, which isn't pure, the `pkg-config` on PATH is the machine's
  and names the machine's glibc libraries. The supported environment is
  the Nix shell of `shell.nix` (ADR-0015); the builds add nothing to it.
- They don't run the ADR-0021 check or the tutorial's check, and aren't
  what a requirement's verification is recorded against.

## Alternatives considered

- **Do nothing:** building Jolt then needs legacy Jolt, installed from its
  own repository, or a prebuilt jolt; go++ can't be used from a CMake
  project without writing its build first. This is what ADR-0002 chose,
  for a reason that ADR-0015 and ADR-0016 removed.
- **A bootstrap script** (a shell script or Makefile that compiles every
  source with fixed flags): no new tool, but it rebuilds everything every
  time or grows into a build system of its own, and gives a project that
  uses go++ nothing to include.
- **Meson:** as capable, and also in the Nix shell; CMake is the more
  common choice for a C++ library that others consume
  (`add_subdirectory`, `FetchContent`), and what the user asked for.
- **CMake as the reference build, replacing legacy Jolt** (superseding
  ADR-0002): not asked for, and it would move the gates, the ADR-0021 check
  and the tutorial's check to a third description before the new Jolt takes
  over from legacy Jolt.
- **Let CMake fetch and build the dependencies** (`FetchContent`,
  `ExternalProject`): redoes what the Nix shell provides, the cost ADR-0002
  named; a build outside the Nix shell uses the machine's packages instead.

## Consequences

- Jolt can be built in the Nix shell with nothing but what the shell has:
  `cmake -S . -B build/cmake -G Ninja`, `cmake --build build/cmake`. A CMake
  project can use go++ with `add_subdirectory`.
- There are three descriptions of each build to keep in step. What is
  compiled is found by patterns in all three, so a new source file needs no
  edit; a new go++ library (a task in go++'s `build.jolt` and `jolt.build`),
  a new system library, a new generated file or a new platform condition
  needs one in `CMakeLists.txt` too. Nothing checks that: the CMake builds
  can fall behind until someone builds with them. If that happens often,
  a job that builds with CMake (not a gate) or dropping the CMake builds is
  the next decision.
- The sentence "Do not add CMake, Meson or another build system" of
  `../principles.md`, and ADR-0002's consequence "No other build system is
  added to the repository", no longer hold as written. This ADR is
  proposed: neither file is changed with it. On acceptance, the sentence in
  `../principles.md` becomes: "CMake builds of go++ and Jolt exist beside
  it for those who have neither Jolt (ADR-0026); they are part of no gate.
  Do not add Meson or another build system.", and ADR-0002 gets a note
  that names this ADR. ADR-0002's decision itself stands: legacy Jolt still
  builds Jolt for the gates.
- Only Linux x86-64 in the Nix shell is verified. The conditions for
  Windows are written as the Jolt builds have them and aren't tested; go++
  has no macOS backend, so neither build does more for macOS than the Jolt
  builds do.
- go++'s SQLite and PostgreSQL drivers are built only where SQLite and
  libpq are installed, and `gopp_tests` is then without their tests: the
  Nix shell has neither, where legacy Jolt builds both from source.
- Wrong if the CMake builds are found broken more often than they are
  used, or if they start to be treated as the reference (a requirement
  verified only with them, a gate that runs them) without a decision that
  supersedes ADR-0002.
