# ADR-0019: Index the workspace with Jolt's own binary index, walked and hashed in parallel

- **Status:** accepted (2026-11-30, option b)
- **Date:** 2026-11-30
- **Requirements:** DIST-001 (rule 3, S22, S23), IDENT-001, ENGINE-001, DSL-022, DSL-024, CACHE-001, CACHE-004, CACHE-005, ENGINE-005; principles.md (go++ first, Scale); ADR-0009, ADR-0013, ADR-0016

## Context

**What DIST-001 asks.** When a build starts, the client indexes the
workspace tree: every file in the directories recipe discovery walks
(ENGINE-001), with its path, executable flag and BLAKE3 content hash
(IDENT-001), as a Merkle tree. The index is kept between builds in the local
cache directory (CACHE-001), one per checkout, named by the workspace root's
path, as legacy Jolt does (`~/.cache/jolt/indexes/<hash of root>`); it holds
the files of included workspaces (DSL-022, DSL-024) too. Only files whose
size or modification time changed are hashed again, and deleted files leave
the index (S22, S23). The same hashes are used for fingerprints.

**What exists.** `ident::DigestIndex` (src/ident/hash.hpp, hash.cpp) is a text
file, one line per file (`<size> <mtime ns> <hex hash> <absolute path>`),
at `~/.cache/jolt/index`, shared by every checkout. It hashes only the files
jobs read, one call per file under one mutex (the hash itself runs outside
the lock), keeps the entries in a `std::map`, never prunes, and on save
re-reads the whole file, merges and rewrites it. It refuses to keep a hash
of a file modified less than 2 s before it was hashed (racy timestamps).

Legacy Jolt runs `fstree write-tree --index <file>` (~/git/fstree, C++20,
GPLv3, by the same author as Jolt). fstree's index (src/index.cpp) is a
binary file of entries sorted by path: path, digest as the string
`blake3:<64 hex>`, mode bits, mtime; a symbolic link also has its target.
Lengths are native `size_t`. `refresh()` walks the tree in parallel
(`sorted_directory_iterator`, one task per directory, lstat for every entry),
sorts it and merges it with the loaded index; an entry whose type, mode,
mtime and link target are unchanged keeps its digest. `write-tree` then
hashes the changed files in a thread pool and copies every file and tree
object into fstree's object cache, which is where directory (Merkle) digests
are computed (`cache::create_dirtree`).

**Benchmark** (2026-11-30; 16 logical CPUs, NVMe ext4, a shared machine;
single runs under the shared build lock, so expect ±20% noise). Harness:
tests/ident/index_bench_test.cpp, a disabled googletest that walks a tree as
discovery does and hashes every file through DigestIndex from 1 or 16
threads (S16: the same, in path order). fstree was measured twice: as its
index library alone (fstree's index, walk and pool, built from its sources
with the Nix shell's GCC 16 for musl, statically, with mimalloc as Jolt
links it; no cache, no remote), and as the `fstree write-tree --threads N`
command (26.11.209, glibc build), which also fills its object cache. Cold
means no index, and the page cache of every file dropped with
`posix_fadvise(DONTNEED)` (no root for drop_caches; dentries and inodes stay
cached). Touch sets the mtime of 1% of the files; change rewrites 1% with new
bytes. For the three smaller trees, the columns DigestIndex 1, 16 sorted
and fstree index come from a second round, after fstree's index was relinked
with mimalloc (with musl's malloc its 16-thread walk took 5 to 10 times the
CPU); the others from the first. Wall seconds / CPU seconds:

| Tree | Case | DigestIndex 1 | DigestIndex 16 | DigestIndex 16 sorted | fstree index 1 | fstree index 16 | write-tree 1 | write-tree 16 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 10k files, 68 MB | cold | 3.16 / 0.62 | 0.17 / 0.63 | 0.28 / 0.89 | 0.88 / 0.64 | 0.22 / 0.80 | 3.04 / 1.94 | 0.57 / 2.93 |
| | warm | 0.10 / 0.10 | 0.06 / 0.18 | 0.10 / 0.30 | 0.08 / 0.11 | 0.08 / 0.19 | 0.10 / 0.11 | 0.06 / 0.16 |
| | touch 1% | 0.22 / 0.18 | 0.11 / 0.30 | 0.14 / 0.32 | 0.06 / 0.09 | 0.07 / 0.20 | 0.09 / 0.10 | 0.06 / 0.19 |
| | change 1% | 0.18 / 0.18 | 0.10 / 0.27 | 0.13 / 0.33 | 0.08 / 0.11 | 0.07 / 0.18 | 0.10 / 0.11 | 0.07 / 0.22 |
| 100k files, 696 MB | cold | 15.3 / 5.72 | 2.01 / 6.72 | 2.81 / 8.94 | 7.14 / 5.28 | 2.81 / 7.45 | 29.6 / 19.1 | 4.18 / 25.2 |
| | warm | 0.75 / 0.75 | 0.60 / 1.65 | 0.85 / 2.45 | 0.40 / 0.60 | 0.31 / 1.00 | 0.74 / 0.88 | 0.35 / 1.48 |
| | touch 1% | 1.12 / 1.08 | 1.05 / 2.27 | 1.17 / 2.87 | 0.40 / 0.61 | 0.34 / 1.05 | 0.68 / 0.83 | 0.34 / 1.27 |
| | change 1% | 1.07 / 1.06 | 1.13 / 2.75 | 1.19 / 2.88 | 0.41 / 0.62 | 0.33 / 1.02 | 0.76 / 0.94 | 0.42 / 1.84 |
| linux sources, 97k files, 2.0 GB | cold | 17.1 / 7.24 | 2.77 / 9.93 | 3.09 / 10.3 | 11.0 / 7.68 | 3.68 / 9.64 | 46.7 / 23.1 | 25.5 / 43.3 |
| | warm | 0.72 / 0.72 | 0.69 / 2.41 | 0.78 / 2.33 | 0.51 / 0.68 | 0.25 / 1.02 | 0.99 / 1.14 | 0.35 / 1.47 |
| | touch 1% | 1.10 / 1.05 | 1.05 / 2.98 | 1.18 / 2.99 | 0.52 / 0.72 | 0.27 / 1.07 | 0.77 / 0.91 | 0.41 / 1.83 |
| | change 1% | 1.12 / 1.03 | 1.01 / 2.76 | 1.16 / 2.71 | 0.59 / 0.71 | 0.37 / 1.18 | 1.21 / 1.32 | 0.49 / 2.13 |
| 1M files, 6.8 GB | cold | 179 / 71.2 | 29.9 / 87.1 | 36.6 / 102 | 80.9 / 57.0 | 28.4 / 74.8 | not run | 109 / 400 |
| | warm | 13.9 / 13.7 | 13.4 / 31.0 | 13.4 / 31.3 | 5.93 / 6.29 | 3.75 / 9.38 | not run | 5.2–8.3 / 14.2 |
| | touch 1% | 24.1 / 19.4 | 14.8 / 27.9 | 19.7 / 32.8 | 8.29 / 8.88 | 4.89 / 12.3 | not run | 4.57 / 17.6 |
| | change 1% | 20.4 / 18.1 | 20.7 / 34.4 | 23.2 / 35.0 | 11.7 / 10.6 | 7.53 / 14.4 | not run | 7.44 / 21.1 |

Index file sizes: DigestIndex 171 bytes per file (1.7, 17.1, 16.9 and 190
MB); fstree 138 bytes per entry, directories and links included (1.4, 13.6,
13.7 and 158 MB). The synthetic trees have log-normal file sizes (median
2 KiB), 5% executable files, 0.2% symbolic links, 1% empty directories,
wide (up to 2000 files) and deep (up to 14 levels) directories. The linux
tree is a copy of ~/git/linux without .git.

What the numbers say:

- Cold indexing is I/O and parallelism: 16 threads are 6 to 8 times faster
  than one, through DigestIndex's API as much as through fstree (100k: 2.0
  against 2.8 s; 1M: 29.9 against 28.4 s). DigestIndex's mutex isn't what
  limits it. Single-threaded, reading in path order rather than directory
  listing order helps (1M: 127 s sorted against 179 s).
- Warm indexing, the common case, is where DigestIndex loses: at 1M files it
  takes 13 to 14 s, whatever the thread count, against 3.75 s for fstree's
  index with 16 threads. Its time goes into parsing the text index into a
  `std::map` (2.5 to 3.5 s), `std::filesystem`'s single-threaded walk (4 to
  5 s), a separate `stat`, an absolute path normalization and a map lookup
  per file (3.5 to 5.5 s), and, when anything changed, re-reading and
  merging the whole file on save (4 to 7 s). fstree gets each file's
  metadata from the walk's own lstat, merges two sorted lists, and loads a
  binary file in 0.45 s.
- `fstree write-tree` costs much more cold (1M: 109 s and 400 CPU s)
  because it copies every file into its object cache, which Jolt doesn't
  need: DIST-001 pushes only the workspace objects remote jobs need.
- fstree's file digest equals IDENT-001's content hash: for every file of
  the 10k and the linux trees, the BLAKE3 in fstree's index equals
  DigestIndex's (`blake3:` prefix aside).

**fstree as a library (feasibility).** Indexing alone needs index, inode,
digest, hash_blake3, directory_iterator(_posix), glob_list,
filesystem_posix, thread, thread_pool, jobserver, event, status,
intrusive_ptr, and, because index.cpp also implements checkout, cache,
lock_file_posix, remote and commit_ostream: about 5,300 lines with headers
(about 1,500 of them only for checkout's object cache), no gRPC and no curl
(the remotes are behind FSTREE_ENABLE_*_REMOTE). All of them compile
with GCC 16.2 for musl, `-std=c++26 -Wall -Wextra -pedantic -Werror`, and
link statically with Jolt's vendored BLAKE3. GPLv3 is Jolt's license
(ADR-0013). But it differs from what Jolt's requirements say:

- **Change detection.** An entry is reused when type, mode, mtime and link
  target are equal; size isn't compared or even stored, so DIST-001's "size
  or modification time" isn't met, and nothing guards against a file
  rewritten within the same mtime tick after it was indexed (DigestIndex's
  2 s rule).
- **What is walked.** Exclusions are .gitignore patterns. ENGINE-001's rules
  are directories: dot directories (`.*/` expresses it), .jolt, the
  workspace's exclude list (`/dir/` patterns), but also every subdirectory
  holding its own jolt.workspace unless included (DSL-022), with each
  included workspace's own exclude list relative to its root; that depends
  on directory contents and can't be written as patterns before the walk.
  fstree also skips any entry named `.fstree`, silently skips entries whose
  `d_type` is unknown (some file systems report DT_UNKNOWN) or whose lstat
  fails, where ENGINE-001 requires an unreadable directory to fail the
  build.
- **One walk, not two.** Recipe discovery (ENGINE-001) walks the same
  directories on every build. With fstree, discovery and indexing are two
  walks of the tree; the warm numbers above are mostly the walk.
- **Merkle tree.** fstree computes directory digests only by writing tree
  objects into its object cache, in fstree's tree format. Jolt's trees are
  its own (contracts/cache.proto, CACHE-004 for links, CACHE-005 for empty
  directories); using fstree's index alone gives no Merkle tree.
- **Links and empty directories** match: fstree records a symbolic link by
  its path and target, never follows it (IDENT-001, CACHE-004), and records
  every directory, so empty ones are kept (CACHE-005).
- **Threads.** fstree runs its own `std::thread` pool and GNU make jobserver
  client, beside go++'s runtime (ADR-0001), and reports errors as
  exceptions.

## Decision

Jolt replaces DigestIndex with its own workspace index, a binary file per
checkout in the local cache (`<local cache>/indexes/<hash of the workspace
root's path>`), built by one parallel walk that recipe discovery and the
index share, on go++, following fstree's design: entries sorted by path,
the walk's lstat merged with the loaded index, changed files hashed in
parallel in path order, and the Merkle tree computed in memory in Jolt's
own encoding.

Detail:

- An entry holds the path relative to its workspace root, type, executable
  flag, size, mtime in nanoseconds, the 32-byte BLAKE3 digest of a file or
  the target of a link; directories are entries, so empty ones are kept.
  Included workspaces' files are in the including checkout's index, under
  their path from its root (DSL-022), or under a separate root for a remote
  include (DSL-024). The file starts with a magic number and a format
  version, uses fixed-width little-endian integers, and is replaced at once
  (write to a temporary file, rename), only when something changed.
- A file's digest is reused only if its size and mtime are equal and it
  wasn't modified within 2 s before it was hashed, as DigestIndex does now.
- Hashing runs in parallel on the machine's CPUs, within ENGINE-005's CPU
  limit and `-j` (ENGINE-005 rule 14, decided 2026-11-30; see the amendment
  below).
- The fingerprint code asks the index for a file's digest, as it asks
  DigestIndex now; a file outside the indexed tree (a toolchain file, for
  example) is hashed as today.
- Targets: at 1M files and nothing changed, at most 4 s (fstree's index
  with 16 threads measured 3.75 s), and at 100k files 0.35 s, on this
  machine, measured with the same harness.

## Alternatives considered

- **(a) Use fstree's index library** (a submodule third_party/fstree, its
  indexing sources built by build.jolt and jolt.build): it exists, is tested
  in legacy Jolt, has Windows code, compiles cleanly under Jolt's flags, is
  GPLv3, and is today the fastest option warm (table above). Not chosen,
  because Jolt would need fstree to change before it meets the requirements:
  size and racy-mtime checks, a walk filter that can stop at nested
  jolt.workspace files and fail on unreadable entries instead of patterns,
  directory digests without its object cache, no hard-coded `.fstree`, and
  its thread pool sized by Jolt. Then Jolt still walks twice (fstree's walk
  and discovery), carries a second thread pool beside go++'s, and builds
  about 5,300 lines of which much (checkout, merge, glob, partial refresh,
  the object cache) indexing doesn't use. As the same author
  maintains both, this is the strongest alternative: if fstree takes those
  changes, (a) costs less code in Jolt.
- **(c) Keep DigestIndex, moved to the local cache per checkout:** the
  smallest change, and with 16 threads its cold numbers equal fstree's. Not
  chosen: warm it is 2 to 3.5 times slower than fstree's index (13.9 s
  against 3.75 s at 1M files, 0.75 against 0.31 s at 100k), its save rewrites
  and re-reads the whole text file, and it has no Merkle tree, no pruning of
  deleted files (S23) and no walk; adding those is most of (b) anyway.
- **(b), chosen:** more code to write in Jolt than (a), but one walk for
  discovery and indexing, Jolt's own tree encoding, and no second thread
  runtime.

## Consequences

- DigestIndex goes away, with `~/.cache/jolt/index`; the first build after
  the change hashes every workspace file once (about 3 s for 100k files, 30 s
  for 1M on this machine, parallel).
- Recipe discovery (ENGINE-001) and the index share a walk, so discovery
  gets the parallel walk too; discovery's rules (excludes, nested and
  included workspaces, errors for unreadable directories) are defined once.
- Every build stats every file under the workspace root, even when one
  target needs few. At 1M files that is seconds per build (fstree's walk
  alone took 2.4 s with 16 threads); a file system watcher could avoid it
  later and would be its own decision.
- tests/ident/index_bench_test.cpp stays, disabled, as the benchmark that
  checks the targets above. It measures DigestIndex today, and must measure
  the new index when it lands.
- Wrong if the new index doesn't reach the targets above with reasonable
  effort; then (a), with the fstree changes listed, is the fallback. Also
  wrong if a warm build at 1M files is dominated by something else, so that
  the index's few seconds don't matter (measure `jolt build` of a cached
  target on the 1M tree once the index exists).

## Amendment (2026-11-30)

Decided after acceptance, refining the detail above without changing the
decision:

- **Indexing CPUs.** Hashing threads take CPUs from ENGINE-005's CPU limit
  and the build's `-j`, one each, never wait for one, and always run at
  least one thread (ENGINE-005 rule 14, S27, S28). The walk and lstat take
  none.
- **Files changed during a build.** The index is a snapshot taken once, at
  the start of an invocation; fingerprints and input trees read it. When a
  job's workspace input is staged, its size and mtime are checked against
  the index; if they differ, the job fails with an error naming the file and
  saying it changed during the build, so that no artifact is stored under a
  fingerprint of content it wasn't built from (DIST-001). A later build
  indexes the new content.
- **Files outside the workspace.** Toolchain files, host programs and system
  libraries, which the walk doesn't reach, are kept in a second section of
  the same per-checkout index file, keyed by absolute path, with the same
  size, mtime and 2-second rules, and hashed again only when those change
  (DIST-001).
