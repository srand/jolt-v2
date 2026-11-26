# BLAKE3 (vendored)

The official BLAKE3 C implementation, version 1.8.7, from
https://github.com/BLAKE3-team/BLAKE3 (directory `c/` at tag `1.8.7`), and its
published test vectors (`test_vectors.json`). See ADR-0009.

Jolt uses it under **CC0 1.0** (`LICENSE_CC0`), which is compatible with
GPLv2. The Apache-2.0 licenses (`LICENSE_A2`, `LICENSE_A2LLVM`) are the
project's alternative terms and are kept for completeness; Jolt doesn't use
them.

Only the files Jolt builds are copied: the portable code, the dispatcher, the
SIMD code for x86-64 (GNU assembly for Unix and for Windows GNU toolchains)
and NEON for arm64. The files are unmodified. To update, copy the same files
from a new release tag and check that every test in `tests/ident` still
passes; no hash may change.
