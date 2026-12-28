# Jolt on macOS

Status: milestone 1 (building `jolt` and the test program on Apple silicon,
running the tests) in progress. The client and workers run on Linux, macOS
and Windows (`requirements/product/vision.md`); the scheduler and the shared
cache run on Linux only. go++ (`third_party/go++`) runs on Apple silicon
since its own port (`third_party/go++/docs/macos-port.md`), which needs
macOS 14.4 or later. Intel Macs are on hold, as in go++.

A missing go++ backend is a blocker in go++, never a platform shim in Jolt
(ADR-0003, ADR-0021).

## Building and testing

CMake (ADR-0026) builds Jolt on macOS: a jolt that runs there doesn't exist
before the port does. It takes Homebrew's GCC 16, OpenSSL, codecs and
protoc; googletest must be compiled with GCC too, as
`.github/workflows/macos.yml` does. That workflow, on GitHub's Apple silicon
runners, is where the port is built and tested. It isn't a gate.

The programs keep macOS' malloc, as ADR-0016's mimalloc replaces musl's,
and link libSystem and Homebrew's libraries dynamically.

## Source layout

As for Windows (`docs/windows-port.md`): the macOS build leaves out the
sandbox's `linux.cpp`, `seccomp.cpp` and `record.cpp` and the files named
`*_linux.cpp`. `src/sandbox/darwin.cpp` is macOS's; `shared_store_windows.cpp`
serves every OS but Linux. Small differences inside a portable file use
`#if defined(__APPLE__)`, and those of the file system calls are in
`src/files/sys.hpp`.

## What differs

- **Memory** (ENGINE-005): the available memory is the machine's times
  `kern.memorystatus_level`, the kernel's percentage of memory that is
  available before it is under pressure.
- **CPUs**: macOS has no CPU affinity. A job sees the machine's CPUs
  (SANDBOX-002 rule 13).
- **Dependency artifacts** (SANDBOX-001 rule 17, ADR-0020): each job gets its
  own copy, cloned with `clonefile(2)` on APFS. `.jolt/out` is cloned too
  (ENGINE-004 rule 15).

## Milestones

1. `jolt` and `jolt.tests` build on Apple silicon, and the tests that need
   no sandbox pass. Until milestone 2 `sandbox::Unavailable()` fails every
   job, as a job never runs without a sandbox (SANDBOX-001 rule 1).
2. The sandbox (ADR-0008, "macOS (partial)"): Seatbelt, process groups, the
   time limit. ADR-0008 asks for a spike first: whether denials can be read
   from the unified log without administrator rights. If they can't,
   SANDBOX-001 has to change before S13 can be met.
3. Toolchains and builds end to end: Apple's clang, the SDK, frameworks,
   dSYM bundles (CXX-015 S55), `compdb`.
4. The worker and the client against a Linux scheduler and cache.
5. Releases for macOS.
