# Performance baseline: large workspaces (vision.md O1)

Measured on 2026-12-05 with the harness of this directory and the generator of
`scripts/refws/`. This is the measurement phase: nothing in `src/` was changed.
Every number below comes from a run whose JSON (hyperfine), perf data and logs
were kept under `/var/tmp/refws-claude/<scale>/` while the work went on (and
deleted afterwards; "Reproducing" below regenerates them); the tables are
copied from them.

## Setup

| | |
| --- | --- |
| Machine | Intel Core Ultra 9 285H: 16 CPUs, 6 P-cores (CPUs 0-5, 5.4 GHz), 8 E-cores (6-13, 4.5 GHz), 2 LP E-cores (14-15, 2.5 GHz); 30 GB RAM; NVMe, ext4 (no reflink), `/var/tmp` on it; governor powersave, EPP balance_performance |
| OS | Linux 7.0.0-44-generic; perf 7.0.14, hyperfine 1.19.0, strace 6.19, Python 3.14.4 |
| New Jolt | master 5a21e84, go++ a06173d, built with the legacy build (`artifacts/jolt/bin/jolt`, static musl, mimalloc, `-fno-omit-frame-pointer`), sha256 `96716194e52b12284099803ce18decaa81ff46fd32939f12a1bed4d840cfe243` |
| Legacy Jolt | `python3 -m jolt` 0.10.101 (`~/git/jolt`), ninja plugin, CXXLibrary/CXXExecutable |
| Toolchain | host gcc 15 (`/usr/bin/g++`, not from the Nix store), config `linux-amd64-gcc` |
| CPUs | `taskset -c 0-7` (6 P + 2 E) unless the table says "all 16" |
| Caches | `XDG_CACHE_HOME=<ws>/cache` (new Jolt), `JOLT_CONFIG_PATH=<ws>/legacy-config` (legacy cachedir `<ws>/legacy-cache`) |

Every run went through `flock .git/jolt-build.lock systemd-run --user --scope
-p MemoryMax=8G -p MemorySwapMax=0` (other agents shared the machine; the
lock kept runs from overlapping theirs). Only the text reports of recorded
profiles (`bench.py report`, `perf script`) ran outside the lock, in a 4 GB
scope.

### Workspaces

`scripts/refws/gen.py` writes, from one seed, the same module graph four ways:
a new-Jolt workspace (one `jolt.build` per library, `use rule.cxx.library` /
`rule.cxx.executable`), the equivalent legacy workspace (`build.jolt` +
`lib.jolt` per library), and a CMake and a Meson project that `rule.cmake` /
`rule.meson` import (CMAKE-002, MESON-002). Libraries sit on `--depth` levels;
each requires one library of the level below and others from up to 3 levels
below, within a window of its position; headers include headers of their own
library and of dependencies; sources include their own headers and two of their
dependencies'. `--scale` multiplies recipes, sources and headers.

| Scale | Recipes | Sources | Headers | Transitive deps (median / p90 / max) | Candidate headers per compile (median / p90) | Candidate headers, all compiles | Headers a source reads (mean) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| tiny | 12 | 12 | 36 | 6 / 10 / 11 | 21 / 33 | 234 | 11 |
| s05 (0.05) | 100 | 1,000 | 3,000 | 17 / 46 / 70 | 540 / 1,410 | 628,500 | 93 |
| s10 (0.1) | 200 | 2,000 | 6,000 | 17 / 54 / 109 | ~710 mean | 1,419,600 | 92 |
| s25 (0.25) | 500 | 5,000 | 15,000 | 25 / 73 / 111 | 780 / 2,220 | 4,939,800 | 108 |
| full (O1) | 2,000 | 20,000 | 60,000 | 50 / 188 / 299 | 1,530 / 5,670 | 44,904,600 | 139 |
| CMake/Meson s10 | 40 targets | 400 | 1,200 | 9 / 16 / 20 | (one candidate set per srcdir) | | 59 |
| CMake/Meson full | 400 targets | 4,000 | 12,000 | 15 / 49 / 82 | | | 68 |

"Candidate headers" are IDENT-002's: every header of the task and of the
headers artifacts of its transitive dependencies. The full workspace's 44.9
million (compile, candidate) pairs are what everything below scales with.

## Results

### Scenario timings, s10, CPUs 0-7

From `s10/results/20261205T192722Z-cpus0-7` (hyperfine, mean ± σ; "Runs"
after warmups).

| Scenario | Mean ± σ (s) | User (s) | System (s) | Runs | What |
| --- | --- | --- | --- | --- | --- |
| cached | 6.423 ± 0.379 | 21.0 | 2.4 | 10 | O1: `jolt build` (task `default`), everything in the local cache, index up to date |
| cached-top | 6.237 ± 0.505 | 21.2 | 2.7 | 5 | the 20 top-level executables named: also places their bin artifacts in .jolt/out |
| cached-one | 1.870 ± 0.288 | 2.6 | 0.5 | 10 | one top-level executable (and what it requires) |
| cold-index | 6.633 ± 0.816 | 20.5 | 2.8 | 3 | cached, after deleting the workspace index |
| touch-hot | 7.114 ± 0.708 | 21.3 | 2.9 | 10 | mtime of the most widely read header (558 readers) changed, content the same |
| edit-leaf | 8.047 ± 0.555 | 21.6 | 4.1 | 10 | content of a header one source reads changed: one compile, one link |
| edit-hot | 106.7 ± 13.3 | 248.7 | 403.3 | 2 | content of the most widely read header changed: 558 compiles |
| list | 0.036 ± 0.009 | 0.06 | 0.06 | 10 | `jolt list`: parse every recipe |
| inspect | 1.975 ± 0.110 | 2.7 | 0.5 | 10 | `jolt inspect -vv` of one top-level executable |
| cmake-cached | 0.570 ± 0.018 | 0.43 | 0.41 | 10 | Ninja import (CMAKE-002), all cached |
| cmake-touch-hot | 0.568 ± 0.024 | 0.44 | 0.40 | 5 | |
| cmake-edit-leaf | 2.357 ± 0.029 | 1.20 | 1.53 | 5 | configure, import, one compile, install rerun |
| meson-cached | 0.600 ± 0.044 | 0.44 | 0.43 | 10 | Ninja import (MESON-002), all cached |
| meson-touch-hot | 0.573 ± 0.028 | 0.43 | 0.41 | 5 | |
| meson-edit-leaf | 2.905 ± 0.085 | 1.66 | 1.72 | 5 | |
| legacy-cached | 2.502 ± 0.025 | 0.77 | 0.21 | 3 | legacy Jolt, `build default`, all in its cache |
| legacy-edit-leaf | 3.244 ± 0.081 | 0.96 | 0.34 | 3 | legacy Jolt, the same edit as edit-leaf |
| legacy-edit-hot | 26.841 ± 2.595 | 20.3 | 11.8 | 2 | legacy Jolt, the same edit as edit-hot |

All 16 CPUs (`s10/results/20261205T193422Z-all`): cached 8.402 ± 0.406 s
(user 29.0 s, system 4.8 s), cached-one 2.044 ± 0.182 s, legacy-cached 2.833 ±
0.069 s. More CPUs make the new Jolt slower: the extra CPUs are E and LP
E-cores, and more threads spin longer on the workspace index's mutex (hotspot
2).

### Scaling

| Scale | new cached (s) | legacy cached (s) | legacy / new | new cached-one (s) | inspect (s) | peak RSS, cached (MiB) |
| --- | --- | --- | --- | --- | --- | --- |
| tiny | 0.184 ± 0.017 | 0.554 ± 0.037 | 3.0 | | | |
| s05 | 1.914 ± 0.131 | 1.456 ± 0.027 | 0.76 | 1.378 ± 0.137 | 1.313 ± 0.118 | 1,043 |
| s10 | 6.423 ± 0.379 | 2.502 ± 0.025 | 0.39 | 1.870 ± 0.288 | 1.975 ± 0.110 | 1,949 (16 CPUs) |
| s25 | not measurable: the cold build needs more than 8 GB | 6.420 ± 0.127 | | | | > 8,192 (cold build) |
| full | not measurable (see "Broken at scale") | 16.732 ± 2.087 | | | | est. tens of GB (legacy: 279) |
| CMake full | 5.780 ± 0.200 | | | | | 229 |
| Meson full | 5.750 ± 0.374 | | | | | 202 |

s05 to s10 doubles the recipes and the sources and multiplies the candidate
pairs by 2.26; the cached build's time goes up 3.4x and its user time 3.0x.
Legacy Jolt grows about linearly (1.46, 2.50, 6.42, 16.7 s for 1x, 2x, 5x,
20x).

Full-scale CMake and Meson (4,400 jobs each), CPUs 0-7, from
`full/results/*-cmake-meson`:

| Scenario | Mean ± σ (s) | User (s) | System (s) | Runs |
| --- | --- | --- | --- | --- |
| cmake-cached | 5.780 ± 0.200 | 4.49 | 3.22 | 10 |
| cmake-touch-hot | 5.957 ± 0.052 | 4.57 | 3.24 | 5 |
| cmake-edit-leaf | 17.592 ± 1.198 | 10.89 | 10.57 | 5 |
| meson-cached | 5.750 ± 0.374 | 4.33 | 3.51 | 10 |
| meson-touch-hot | 5.912 ± 0.157 | 4.32 | 3.47 | 5 |
| meson-edit-leaf | 19.184 ± 0.243 | 12.52 | 10.85 | 5 |

Cold builds (priming, mostly `-j 6`; not benchmarks): s05 new 69 s / legacy 24 s;
s10 new 398 s / legacy 45 s (legacy `-j 8`); s10 CMake 89 s, Meson 107 s;
full CMake 451 s (peak RSS 1,579 MiB), full Meson 375 s (1,208 MiB); s25
legacy 106 s (188 MB); full legacy 490 s (431 MB).

### O1

O1 asks for a fully cached build of the reference workspace in under 5 s and
at least 10x faster than legacy Jolt. Today:

- **Full scale: fails, and can't be measured.** The new Jolt can't build s25
  within 8 GB, and the full workspace has 9x s25's candidate pairs, so it
  can't be built on this 30 GB machine (below) and no cached time exists.
  Legacy Jolt takes 16.7 ± 2.1 s (user 5.6 s; peak RSS 279 MiB), so O1's
  ratio asks for 1.7 s or less, a stricter bound than its 5 s.
- **s10: 6.42 s against legacy's 2.50 s, a ratio of 0.39** (the new Jolt is
  2.6x slower; 3.0x on all 16 CPUs). O1 needs a ratio of 10 or more.
- s05: 0.76. tiny: 3.0 (the only scale where the new Jolt is faster).
- The ratio falls as the workspace grows because the new Jolt's cached cost
  is superlinear in the candidate pairs (hotspots 1 and 3) while legacy's is
  linear. s05 to s10 gives time ∝ pairs^1.49; extrapolated with it from s10
  (31.6x the pairs), the full workspace would take on the order of 15-20
  minutes cached, even if memory allowed it. A rough figure, but the order
  of magnitude is the point.

## Broken at scale

**Memory: the instantiation of a large workspace needs more memory than the
machine has.** Peak RSS of a cached build: s05 1.0 GB, s10 1.9 GB. The s25
cold build reached 4.3 GB before its first job ran, grew by about 100 MB/s
while jobs ran, and was killed by its 8 GB scope after 62 s
(`s25/prime-jolt.log.rss`). Memory follows the candidate pairs: every compile
job's input list holds a copy of every candidate header as a `dsl::Value`
(about 150 bytes plus the path, `src/dsl/value.hpp:43`), and every task
instance's merged dependency artifacts hold the transitive headers lists. At
44.9 million pairs that is tens of GB for the compile inputs alone.

Reproduction:

```sh
python3 scripts/refws/gen.py --out /var/tmp/refws --scale 0.25 --kinds jolt
cd /var/tmp/refws/jolt
XDG_CACHE_HOME=/var/tmp/refws/cache systemd-run --user --scope -p MemoryMax=8G -p MemorySwapMax=0 \
  /usr/bin/time -f '%M KB' jolt build -j 6       # killed by the scope at 8 GB
python3 scripts/refws/gen.py --out /tmp/x --scale 0.25 --stats-only   # pair counts, writes nothing
```

**Cold builds: the local cache's size check is quadratic.** `LocalCache::Store`
(`src/cache/local.cpp:306`) calls `Size()` (`:1013`), which walks every file of
`artifacts/`, `includes/` and `roots/`, for every artifact stored; a cold
build of N jobs walks O(N²) files. In the s10 cold build's profile,
`Mutex::lockSlow` is 21% of samples, 13.4% under `Store → Size → WalkDir`. To
prime the full CMake/Meson projects in reasonable time, they were primed with
a binary built with that one check disabled (`jolt-prime`: the
`if (Size() + bytes > limit_) evict(...)` line removed; the cache stayed far
below its limit; the s05 and tiny workspaces were primed with it too).
Every benchmarked or profiled run used the unmodified binary.

**Edits that run many jobs are 4x slower than legacy.** s10 edit-hot (558
compiles) takes 106.7 s against legacy's 26.8 s, with 403 s of system time
against legacy's 11.8 s. Its profile (`profiles/edit-hot`, perf -F 499, the
jolt process only): `LocalCache::Size` 37% (the cache walk per `Store`,
above), `CpuSlots::Acquire` 15-16% (polling the machine-wide CPU slots,
hotspot 6), the fork of the client for each sandboxed job 7-8.5%
(`copy_process` and `exit_mmap`: go++'s `ForkExec` uses
`CLONE_VM|CLONE_VFORK` only when the child doesn't enter a user namespace,
`third_party/go++/src/syscall/exec_linux.cpp:574-578`, and a sandboxed job
does, SANDBOX-001, so each job copies the page tables of a 2 GB client),
`sandbox::Run` 3.5-4%, instantiation 2.7%.

## Profiles

`bench.py profile` (perf record -F 2999, frame-pointer call graphs, then
`bench.py report`, which filters on comm `jolt`; `timeline.py` classifies
samples by the outermost phase frame). The P-core (`cpu_core`) section of each
report is quoted; the E-core section ranks the same symbols.

### s10 cached (6.4 s wall, 21 CPU-s)

Phases (timeline.py): instantiate 52.4%, fingerprint (lookups) 35.1%,
teardown (~Session) 3.3%, include records 2.7%, exec 0.8%, discover/parse
0.2%, index 0.1%, place 0.0%. Instantiation runs alone for the first 2.5 s,
then lookups.

| Self | Symbol | Main callers |
| --- | --- | --- |
| 35.7% | memcmp | `std::find` over `vector<dsl::Value>`: in `cxx::compile` 19.9%, in `Session::dedupe` 10.6% |
| 21.2% | `dsl::Value::operator==` | the same two `std::find`s (`cxx::Translate` 5.3%) |
| 6.5% (14.4% on E-cores) | `gopp::sync::Mutex::lockSlow` | `WorkspaceIndex::Hash` and `waitSnapshot`, from the candidate lambda of `Executor::run` |
| 4.9% | memcpy | `dsl::Value` copies |

Inclusive: `Session::instantiateOrFail` 67.0%, `cxx::Translate` 38.4%,
`cxx::compile` 33.0%, `Session::fingerprintOf` 25.4%, `Executor::run` 22.4%,
`Session::dedupe` 17.4%, `WorkspaceIndex::Hash` 11.4%,
`WorkspaceIndex::waitSnapshot` 3.4%, `ident::Fingerprint` 2.5%,
`Session::~Session` 2.9%, `LocalCache::MatchedIncludeRecord` 1.4%.

### Other s10 scenarios

| Scenario | Phases | Top self symbols |
| --- | --- | --- |
| touch-hot | as cached | memcmp 34.2%, `Value::operator==` 20.4%, lockSlow 7.0%, memcpy 5.1% |
| edit-leaf | instantiate 56.2%, fingerprint 29.9%, exec 3.0% | memcmp 32.5%, `Value::operator==` 18.8%, lockSlow 6.4% |
| inspect | instantiate 59.3%, fingerprint 21.1% | memcmp 29.8%, `Value::operator==` 14.1%, memcpy 12.2%, `IndexOrder` 4.1% |
| cached-one | instantiate 55.5%, fingerprint 20.3% | memcmp 31.1%, `Value::operator==` 15.8%, memcpy 9.7%, `IndexOrder` 3.4% |
| cmake-cached | fingerprint 46.9%, place 8.5%, exec 6.4%, include records 3.9% | memcpy 10.2%, `os::ReadDir` 9.0%, `__d_lookup_rcu` 5.4% (kernel), memcmp 2.6%, `parseRecords` 1.7% |

### Full-scale CMake (4,400 jobs; Meson ranks the same symbols)

cmake-cached (5.8 s wall, 7.7 CPU-s): inclusive `Session::fingerprintOf`
80.5%, `Executor::host` **41.2%** (of it `os::Stat`/`isDirectory` 20.9%,
`os::ReadDir` 14.5%; meson-cached: 50.7%), `Session::placeArtifacts` → `LocalCache::ExtractFile`
8.9% (`copyFile` 6.2%), `LocalCache::MatchedIncludeRecord` 6.1%,
`Executor::candidateSet` 3.4%, `WorkspaceIndex::Hash` 2.9%. Self: memcpy
9.9%, `os::ReadDir` 7.1%, memcmp 6.9%, `__d_lookup_rcu` 3.3%. System calls
(strace -f -c): 4.35 million futex, 1.75 million stat, 330,000 lstat,
42,810 copy_file_range, 26,299 getdents64, 22,869 unlinkat, 21,409 fchmod,
4,051 renames. Only 1.3 CPUs are busy on average (7.7 CPU-s in 5.8 s); why
the lookups don't spread over more CPUs wasn't investigated.

cmake-edit-leaf (17.6 s): `LocalCache::Store` 33.8%, of it **`LocalCache::Size`
31.6%** (the walk of the whole cache, for each of the few artifacts the edit
stores: hotspot 4), `Session::fingerprintOf` 28.3%, `Executor::host` 14.8%,
`LocalCache::ExtractFile` 11.0%, `Executor::runImport` 9.7%.

### System calls, s10 cached (strace -f -c)

282,742 calls (legacy: 83,663). Most frequent: futex 89,096, lstat 33,701,
lseek 33,105, read 27,319, fstat 18,295, close 14,759, openat 14,081, write
13,255, getdents64 5,677, stat 5,656, utimensat 2,232, flock 2,018, rename
2,000, execve 35. The 2,000 renames, 2,018 flocks and most of the
opens/reads/writes are `LocalCache::MatchedIncludeRecord` rewriting each
compile's include-record file, the 2,232 utimensat `LocalCache::touch`.

### Toolchain discovery (IDENT-003) and artifact placement (ENGINE-004 rule 15)

- **IDENT-003.** The host gcc isn't in the Nix store, so `ToolchainSpecKey`
  (`src/ident/fingerprint.cpp:819`) returns nullopt and every run discovers
  the toolchain again: 43 executions (`g++ -dumpfullversion`,
  `-print-search-dirs`, `-E -v` and six test links with their `cc1`/`cc1plus`,
  `as`, `collect2` and `ld`; strace of the tiny workspace), mostly in
  parallel. Its cost is bounded by
  the tiny workspace's whole cached build, discovery included: 0.184 ±
  0.017 s wall, 0.41 CPU-s with the children; `jolt build l0010` (archives
  only) against `jolt build l0011` (also the link): 184.7 ± 11.7 ms against
  192.4 ± 26.1 ms (20 runs each, `tiny/ident003.json`), no measurable
  difference. So IDENT-003 can save at most about 0.15 s of wall time per
  build on this machine.
  At s10 the discovery overlaps instantiation, which takes 2.5 s, so it is off
  the critical path; its share of the cached build is below the noise (the
  link lookups' 0.7-3 s in jolt.log are waits behind the CPU-bound
  fingerprinting, not discovery).
- **Placement.** cached-top (which places the 20 executables in .jolt/out) is
  6.24 ± 0.51 s against cached's 6.42 ± 0.38 s: no measurable cost; the
  timeline's "place" phase is 0.0% of cached and every `fetch ... bin` line
  says 0.0 s. Hard links or reflinks (ENGINE-004 rule 15, CACHE-001 rules 11
  and 17) would not change O1 for C++ workspaces. For Ninja imports placement
  is 8.9% of cmake-cached's samples and 11.0% of cmake-edit-leaf's: every
  build copies the install tree's ~21,000 files into .jolt/out again
  (42,810 copy_file_range, 22,869 unlinkat, 21,409 fchmod per cached build),
  even when they are already there. Hard links would replace each copy with a
  link; skipping files whose placed copy is current would remove most of the
  work whatever the placement method (hotspot 8).

## Hotspots, ranked

Ranked by what they cost O1 first (the cached build of a large C++
workspace), then edits and Ninja imports. Gains are estimates from the
profiles; "s10 cached" is 6.4 s wall and 21 CPU-s on 8 CPUs. The quadratic
ones grow far more at full scale.

1. **Quadratic dedupe of each compile's candidate headers.**
   `src/cxx/primitives.cpp:182-184` appends each candidate header to the
   compile's inputs after a `std::find` over the inputs so far: O(c²) per
   compile, c = 710 on average at s10, 1,530 median and 5,670 p90 at full
   scale. `cxx::compile` is 33% of s10 cached's CPU and the bulk of every
   C++ scenario's (memcmp and `Value::operator==` under `std::find`). Fix:
   the candidate list is already unique per task, so check only the job's
   own few inputs against it, with a hash set; better, keep one shared,
   immutable candidate list per task (every compile of a task has the same
   one) and reference it from each compile instead of copying it into each
   job's inputs, which also removes most of the memory growth (hotspot 11).
   Gain: about 30% of s10 cached's CPU (≈2 s); the dominant term at full
   scale. Governing: IDENT-002 (candidate headers), CXX-002/CXX-003 (the
   compile jobs), DSL-009 (headers artifacts), ENGINE-002 (instances).
2. **Per-candidate, per-compile hashing under one mutex in lookups.**
   `Executor::run`'s `addCandidate` (`src/engine/execute.cpp:3011`) calls
   `WorkspaceIndex::Hash` (`src/ident/index.cpp:638`) for every candidate of
   every compile (1.42 million calls at s10, 44.9 million at full), and each
   call takes the index's mutex up to three times (`walk_`, `waitSnapshot`,
   `findLocked`) and normalizes the path again (`absoluteNormal`,
   `relative`); then `:3397` builds a `std::map` of all candidates per
   compile, though matching an include record needs only the ~100 headers
   the record lists (IDENT-002: "every listed header has the same content
   hash as the job's candidate header now"). `Mutex::lockSlow` is 6.5% of
   P-core and 14.4% of E-core samples (spinning: the reason 16 CPUs are
   slower than 8), `WorkspaceIndex::Hash` 11.4% inclusive, `Executor::run`
   22.4%. Fix: once complete, the snapshot is immutable: read it without the
   mutex (a completion latch); hash candidates lazily, only the paths an
   include record names, memoized for the build (one header is a candidate
   of thousands of compiles); keep the candidates' sorted path list once per
   task for the base fingerprint and the record match. Gain: ≈20% of s10
   cached's CPU and the contention; at full scale, 44.9 million lookups
   become about 20,000 × 139. Governing: IDENT-002, IDENT-001, ADR-0019
   (workspace index), ENGINE-004.
3. **Quadratic dedupe of merged dependency artifacts.**
   `Session::dedupe` (`src/engine/session.cpp:4242-4253`) removes duplicates
   from every list field of every instance's merged artifacts (headers,
   archives, ...) with `std::find` on `dsl::Value`s, keeping the last; the
   lists come from `merge` (`:4226`), which appends every dependency's
   transitive lists, so diamonds make them long. 17.4% of s10 cached's CPU.
   Fix: one pass from the end with a hash set keyed by (kind, text,
   producer); share a dependency's transitive lists instead of copying
   them. Gain: ≈15% of s10 cached's CPU. Governing: DSL-009 (artifacts; link
   order of static libraries), ENGINE-002.
4. **The local cache's size is computed by walking it on every Store.**
   `LocalCache::Store` (`src/cache/local.cpp:306`) calls `Size()` (`:1013`),
   which stats every file of `artifacts/`, `includes/` and `roots/`. Its cost
   grows with the cache, not the build: 37% of s10 edit-hot's jolt samples,
   31.6% of full cmake-edit-leaf's, 13-21% of the s10 cold build's, where it
   is quadratic (see "Broken at scale"). Fix: a running size kept in memory
   or in a small file under the cache lock, adjusted by `Store`, `evict` and
   the reclaimers; a full walk only when the limit may be crossed or once
   per build. Gain: cmake-edit-leaf 17.6 s to about 12 s; edit-hot about a
   third of the client's CPU. Governing: CACHE-001 (size limit, eviction).
5. **Host programs resolved again for every job.** `Executor::host`
   (`src/engine/execute.cpp:1180`), called for each host program of each
   job's fingerprint (`:3111`) and run (`:1778`), searches PATH, identifies
   the executable, and expands its `dirs` globs with `os::ReadDir` and a
   stat per entry, every time. 41.2% of full cmake-cached's CPU, 50.7% of
   meson-cached's, 14.8% of cmake-edit-leaf's (1.75 million stat calls per
   cmake-cached build). Fix: memoize `host()` per (workspace, name,
   configuration) for the build. Gain: full CMake/Meson cached from 5.8 s
   to about 3.5 s. Governing: DSL-015 (host programs), CMAKE-002, MESON-002.
6. **Waiting jobs poll the machine-wide CPU slots with file opens.**
   `CpuSlots::Acquire` (`src/engine/cpus.cpp:290-330`) retries every 20 ms
   for each waiting job, and each try opens (and chmods) the gate and up to
   `limit` slot lock files (`openLock`, `:134`), flocks and closes them, and
   checks `EnoughMemory()`. With hundreds of ready compiles waiting for 8
   CPUs that is 15-16% of s10 edit-hot's jolt samples. Fix: one waiter per
   process polls the machine-wide slots and hands grants to the others
   through an in-process queue; keep the slot files open; chmod only when
   creating. Gain: ≈15% of the client's CPU in job-heavy builds. Governing:
   ENGINE-005 (machine-wide CPU limit, -j).
7. **Fork of the client for each sandboxed job.** See "Broken at scale":
   `third_party/go++/src/syscall/exec_linux.cpp:425, 574-578`, through
   `src/sandbox`. 7-8.5% of s10 edit-hot's jolt samples, 15% of the s10 cold
   build's, growing with the client's RSS. Fix: create the user namespace
   from a small helper process (or `clone3` with `CLONE_VM` and its own
   stack, the child then unsharing and writing its maps), so that the
   client's page tables aren't copied; or start jobs from a long-lived
   helper forked while the client is small. Governing: SANDBOX-001,
   ADR-0008, ADR-0021 (go++ only).
8. **Artifacts placed again on every build.** `LocalCache::ExtractFile` and
   `placeEntry` (`src/cache/local.cpp:648`, `:497`), called from
   `Session::placeArtifacts` (`src/engine/session.cpp:4072`), unlink and copy
   every placed file each time, even when .jolt/out already holds it: about
   21,000 files per full CMake/Meson build (8.9% of cmake-cached's samples,
   11.0% of cmake-edit-leaf's; negligible for the C++ workspace, which places
   20 executables). Fix: skip files whose placed copy is current (size and
   mtime recorded at placement, or the artifact's fingerprint recorded per
   placed directory); ENGINE-004 rule 15's hard links would make the rest
   cheap. Governing: ENGINE-004 (.jolt/out), CACHE-001.
9. **Include-record bookkeeping rewrites a file per compile.**
   `LocalCache::MatchedIncludeRecord` (`src/cache/local.cpp:777`) runs
   `updateRecords` (`:744`): open and flock a lock file, read and parse the
   records, write a temporary file and rename it, even when the matched
   record is already first and nothing changes; `IncludeRecords` (`:737`)
   has just read and parsed the same file through an `istringstream`. 2,000
   renames and 2,018 flocks per cached s10 build; 1.4% of s10 cached's CPU,
   6.1% of full cmake-cached's, 6.7% of meson-cached's. Fix: when the record
   is already first, only mark it used (a Chtimes, as `touch` does for
   artifacts) and skip the rewrite; parse with string views. Governing:
   IDENT-002 (most recently added or matched first), CACHE-001 (a record is
   used when matched; LRU eviction).
10. **Debug log volume.** Every compile lookup writes
   `lookup ...: include record matched:` with every header of the record and
   its hash (`src/engine/execute.cpp:3441`) to jolt.log, through
   `Session::emit` under one log mutex (`src/engine/session.cpp:963-1010`):
   19 MB per cached s10 build (200-265 KB per task), on the order of 0.5 GB
   per build at full scale. ENGINE-006 requires this line in jolt.log. Fix
   within the requirement: build the line without `std::format` per header
   and write the log through a buffered writer; shortening it is a
   requirement question (below). Gain: a few % of CPU; disk.
11. **Memory per compile and per instance.** See "Broken at scale":
   `dsl::Value` (`src/dsl/value.hpp:43`) copies of every candidate header
   per compile and of every transitive list per instance; `~Session` is 3%
   of s10 cached's samples. Fixes 1 and 3 (shared lists) address most of it.

Measured and not hotspots: toolchain discovery (IDENT-003, at most about
0.15 s per build) and, for C++ workspaces, placement (ENGINE-004 rule 15);
the workspace index (0.07 s for 9,015 entries at s10; cold-index is within
noise of cached: 6.63 ± 0.82 s against 6.42 ± 0.38 s); parsing (`jolt list`: 0.036 s at s10, 0.69 s at full
scale).

## Work packages

Three packages with disjoint source files. Each can be tested with the
existing suites (`--gtest_filter` on its requirement IDs) and measured with
`bench.py run`.

**WP1: instantiation (hotspots 1, 3, 11).** Files: `src/cxx/primitives.cpp`
(and `src/cxx/*.hpp` if the candidate list becomes a shared reference),
`src/engine/session.cpp` (`merge`, `dedupe`, `instantiateOrFail`,
`declareJobs`), `src/dsl/value.hpp`/`value.cpp` (a hash for `dsl::Value`).
Target: nothing quadratic in a task's candidates or merged lists; one
candidate list per task; memory proportional to tasks × dependencies, not
compiles × candidates. Expected: s10 cached from 6.4 s to about 3.5 s; s25
and the full workspace buildable within 8 GB. Measure: `--only
cached,cached-one,inspect,touch-hot,edit-leaf` and `mem` at s05, s10, s25.
Requirements: IDENT-002, CXX-002, CXX-003, DSL-009, ENGINE-002.

**WP2: lookups (hotspots 2, 5, 10).** Files: `src/engine/execute.cpp` and
`execute.hpp` (`Executor::run`: candidates hashed lazily and memoized, no
per-compile map, the debug line; `Executor::host` memoized per build),
`src/ident/index.cpp`/`index.hpp` (lock-free reads of the completed
snapshot), `src/ident/fingerprint.cpp` (a task's sorted candidate paths
encoded once). Target: work per compile lookup proportional to the headers
in its include records; no mutex in the hot path; host programs resolved
once per build. Expected: s10 cached a further 1.5-2 s, touch-hot and
edit-leaf likewise; full CMake/Meson cached from 5.8 s to about 3.5 s.
Measure: `--only cached,touch-hot,edit-leaf` at s10 and `--only
cmake-cached,meson-cached` at full scale. Requirements: IDENT-002,
IDENT-001, ADR-0019, ENGINE-004, ENGINE-006, DSL-015, CMAKE-002, MESON-002.

**WP3: the local cache and jobs (hotspots 4, 6, 7, 8, 9).** Files:
`src/cache/local.cpp`/`local.hpp` (a running cache size instead of a walk
per `Store`; placement that skips current files; include records not
rewritten when unchanged), `src/engine/cpus.cpp`/`cpus.hpp` (one poller per
process, slot files kept open), `third_party/go++/src/syscall/exec_linux.cpp`
or `src/sandbox/*` (no copy of the client's address space per job). Target:
a store's cost independent of the cache's size; placement proportional to
what changed; waiting jobs cost nothing; job start independent of the
client's RSS. Expected: s10 edit-hot from 107 s towards legacy's 27 s
(about half of the client's CPU there is hotspots 4, 6 and 7);
cmake-edit-leaf from 17.6 s to about 10 s; cold builds no longer quadratic.
Measure: `--only edit-leaf,edit-hot,cmake-edit-leaf,meson-edit-leaf` and a
cold prime. Requirements: CACHE-001, ENGINE-005, ENGINE-004 (placement),
IDENT-002 (include records), SANDBOX-001, ADR-0008, ADR-0021.

WP1 and WP2 both speed up the cached scenarios, and their gains add up
(instantiation runs before the lookups). After both, s10 cached should be
around 1.5-2 s, still far from O1's ratio (legacy's 2.5 s / 10 = 0.25 s at
s10, 1.7 s at full scale): O1 will need a further step, for example not
instantiating or looking up what an up-to-date index and a cached result of
the requested tasks prove unchanged. That is a design question for after
these packages, and it may need a requirement or ADR.

IDENT-003 (toolchain discovery kept between runs) and ENGINE-004 rule 15
(placement by reflink or hard link) are left out: the first costs at most
about 0.15 s per build here; the second matters only for Ninja imports, and
skipping current files (hotspot 8) comes first.

## Open questions (for the user)

- ENGINE-006 requires jolt.log to hold "the include record that matched" for
  every compile lookup; at full scale that is hundreds of MB of jolt.log per
  cached build. Writing it more cheaply is in WP2; shortening it (e.g. the
  record's digest, with the full record at `-vv` only) would need the
  requirement to change.

## Reproducing

```sh
python3 scripts/refws/gen.py --out /var/tmp/refws/s10 --scale 0.1        # all four trees
python3 scripts/bench/bench.py setup --ws /var/tmp/refws/s10 --jolt artifacts/jolt/bin/jolt --legacy
python3 scripts/bench/bench.py run --ws /var/tmp/refws/s10 --cpus 0-7    # every scenario
python3 scripts/bench/bench.py profile --ws /var/tmp/refws/s10 --scenario cached --comm jolt
python3 scripts/bench/bench.py report --ws /var/tmp/refws/s10 --scenario cached   # outside the build lock
perf script -i /var/tmp/refws/s10/profiles/cached/perf.data --comm jolt -F time,ip,sym --no-inline \
  | scripts/bench/timeline.py --bucket 0.5
python3 scripts/bench/bench.py mem --ws /var/tmp/refws/s10 --only cached,inspect
python3 scripts/bench/bench.py syscalls --ws /var/tmp/refws/s10 --scenario cached
```

Wrap each in the build lock and a memory-capped scope on a shared machine.

## WP1 (2026-12-06): instantiation

Hotspots 1, 3 and 11, on branch `worktree-agent-a33486a5fd4997eea`.
Binaries (fixed paths, sha256 in each workspace's `bin/jolt.json`):
base `4d89a37` (`0a2112e4…`), WP1 step 1 `7b4ca29` (`597a1e3c…`), WP1 final
`94db9b3` (`c02ecd5d…`). CPUs 0-7, hyperfine, 10 runs each; peak RSS from
`bench.py mem` (one run).

What changed:

1. **Candidate headers once per task, shared by its compiles** (hotspot 1;
   IDENT-002, CXX-002). `cxx::CandidateHeaders` (`src/cxx/primitives.hpp`)
   holds a task's candidate list, without duplicates (the first of each
   kept, as before), and a sorted hash index; `cxx::compile` no longer
   searches the inputs so far for each candidate, and a compile's inputs
   are a `dsl::ValueList`: its source, then the task's list, shared
   (`InputsOf`; a source that is itself a candidate gets a list of its own,
   without it). The rule evaluator builds the list once per task instance
   (`src/dsl/rules.cpp`, `TaskEvaluator::candidates_`). A job that changes
   its inputs (relocation, the protobuf and FlatBuffers code generators)
   takes its own copy (`ValueList::Own`).
2. **Merged artifacts without duplicates in linear time** (hotspot 3;
   DSL-009). `dsl::ValueHash` and `dsl::KeepLast` (`src/dsl/value.cpp`):
   one pass from the end with a hash set, the last of each kept;
   `Session::dedupe` uses it. `Session::merge` removes duplicates as it
   appends each dependency's lists (`dsl::AppendKeepLast`: KeepLast(a ++ b)
   = (KeepLast(a) without b's values) ++ KeepLast(b)), so a merged list
   never holds every dependency's transitive list whole.
3. **Memory** (hotspot 11; CXX-001, ENGINE-002). The jobs of a task instance
   share one map of where dependencies' files are staged
   (`engine::SharedMap`, copy on write, `src/engine/shared_map.hpp`;
   `RunRequest::staged`), which is also the map the instance passes up when
   no private dependency adds to it; `Session::Run` moves the instances'
   information into its result instead of copying every declared job.

Fingerprints are unchanged: on s05, all 252 fingerprints (job and base
fingerprints of 12 tasks, `jolt inspect --json`) and the whole JSON output
are byte-identical between base and WP1 final, taken on the same workspace
state.

| Scale | Scenario | base (s) | WP1 step 1 (s) | WP1 final (s) |
| --- | --- | --- | --- | --- |
| s05 | cached | 2.574 ± 0.386 | 1.337 ± 0.320 | 1.104 ± 0.029 |
| s05 | cached-one | 1.188 ± 0.208 | 2.139 ± 3.151 (one outlier run of 8.7 s; min 0.597) | 0.607 ± 0.052 |
| s05 | inspect | 1.286 ± 0.142 | 0.687 ± 0.050 | 0.683 ± 0.031 |
| s05 | touch-hot | 2.551 ± 0.168 | 1.120 ± 0.031 | 1.113 ± 0.046 |
| s05 | edit-leaf | 2.824 ± 0.239 | 1.322 ± 0.031 | 1.311 ± 0.043 |
| s10 | cached | 6.349 ± 0.417 | 2.060 ± 0.056 | 1.988 ± 0.149 |
| s10 | cached-one | 2.153 ± 0.069 | 0.929 ± 0.039 | 0.860 ± 0.056 |
| s10 | inspect | 2.080 ± 0.078 | 0.936 ± 0.026 | 0.926 ± 0.030 |
| s10 | touch-hot | 6.650 ± 0.454 | 2.000 ± 0.031 | 2.064 ± 0.350 |
| s10 | edit-leaf | 7.442 ± 0.301 | 2.533 ± 0.075 | 2.456 ± 0.058 |
| s25 | cached | not measurable (cold build > 8 GB) | 8.001 ± 0.298 | 7.684 ± 0.317 |
| s25 | cached-one | | 0.828 ± 0.033 | 0.857 ± 0.056 |
| s25 | inspect | | 0.852 ± 0.048 | 0.848 ± 0.034 |
| s25 | touch-hot | | 8.543 ± 0.532 | 7.679 ± 0.279 |
| s25 | edit-leaf | | 10.091 ± 0.487 | 9.013 ± 0.378 |

User CPU of s10 cached: 17.1 s (base) to 6.5 s.

| Scale | Peak RSS, cached (MiB): base | WP1 step 1 | WP1 final | inspect: base | WP1 final |
| --- | --- | --- | --- | --- | --- |
| s05 | 918 | 478 | 411 | 384 | 208 |
| s10 | 1,779 | 699 | 646 | 495 | 242 |
| s25 | > 8,192 (cold build) | 1,389 | 1,260 | | 239 |

s25 builds within 8 GB now: the cold build (WP1 step 1, with the priming
binary's cache size check removed, `-j 6`) took 982 s with a peak RSS of
4.55 GiB. The s25 page-fault profile (`perf record -e page-faults`, cached)
went from 224K to 147K faults with the final step; what remains is
`Executor::run` (21% of faults, the lookups: WP2), the rule evaluation of
the instances (23%: `Evaluator::member` copying dependencies' artifacts,
`TaskEvaluator::runRule`), the merged lists themselves (`AppendKeepLast`,
14%: one per instance and artifact field, proportional to tasks ×
transitive headers) and declared jobs (7%).

**Full scale: still over 8 GB.** A cold build of the full workspace with
WP1 final (`-j 6`, 8 GB scope, RSS sampled each second,
`full/probe/rss.tsv`): instantiating every task takes RSS to 6.0 GB in 33 s
and 6.3 GB by the first finished job (96 s); then RSS grows by about 65 MB/s
while jobs run, and the scope killed the build at 8.2 GB after 129 s and 87
finished jobs. At that point 2,336 jobs had started staging and 2,033 had
finished staging: `Executor::run` stages every ready job, with its
influences (one `ident::FileId` per candidate header) and mounts, before the
job asks for CPUs, so thousands of waiting compiles each hold about 0.8 MB.
That is `src/engine/execute.cpp` (WP2: candidates hashed lazily, no
per-compile candidate state; or staging after the CPUs are granted). The
6.3 GB of instantiation itself is about 1.4 KB per (task, candidate header)
pair at full scale (4.5 million pairs): the merged lists of each instance, the rule
evaluator's copies of dependencies' artifacts (`Evaluator::member`,
`src/dsl/eval.cpp`) and the declared jobs; sharing transitive lists between
instances (copy-on-write lists in `dsl::Value`) would be the next step and
reaches beyond WP1's files.

The s10 cached CPU profile after WP1 (`s10/profiles/cached`): 70% under
`Session::addLookup` → `Executor::run` (`WorkspaceIndex::Hash` 39%,
`waitSnapshot` 13%: hotspot 2, WP2), `instantiateOrFail` 16%
(`EvaluateTask` 7%, `merge` 1.5%, `dedupe` 0.8%); `cxx::compile` and
`std::find` are no longer in it.

## WP2: lookups (2026-12-06)

Hotspots 2, 5 and 10 and ENGINE-006 S26. Branch commit 14b3c83 against master
9775865 (go++ 6ca8ae8 for both), each built with the new Jolt (`jolt build
jolt.cli`) and copied to a fixed path:

| Binary | Commit | sha256 |
| --- | --- | --- |
| base | 9775865 | `d6e9810b2466465b112d8827b11632cad4114e479ad7924a1df6e33b08eadab7` |
| wp2 | 14b3c83 | `bc8d10a83acdf9fecc0f9aeb7b5a7844571da59a76e1ed179562bf525ead26eb` |

Same machine and setup as above (CPUs 0-7, host gcc 15, the build lock and an
8 GB scope). The workspaces were generated under `~/.cache/jolt-refws/wp2`
and primed with master.

### What changed

- **Hotspot 2.**
  - The snapshot is read without a lock once it is complete: a release/acquire
    `ready_` flag and a path map built before it is set. `Find`, `Hash` and the
    new `SnapshotFile` take no mutex.
  - The executor keeps one candidate list per distinct candidate list. These
    lists are keyed by content and shared by every compile of a task. Each one
    holds:
    - the sorted keys, which the base fingerprint encodes as is (bit-identical);
    - their positions in the job;
    - the few candidates a lookup must still check: the generated ones, those
      outside the snapshot, and the first unreadable one.
  - A lookup no longer hashes and maps every candidate. It hashes only the
    headers its include records name, by binary search in the shared sorted
    list.
  - The per-compile `std::map` is built only when the job runs.
- **Hotspot 5.** `Executor::host` remembers each host program it finds, per
  (workspace, name, the configuration's attributes, PATH) for the executor's
  life, which is one build. PATH is the Nix shell's when the workspace names
  one. Failures aren't remembered.
- **Hotspot 10, ENGINE-006 S26.** jolt.log names a compile's matched include
  record by its id (the shared store's `IncludeRecordId`, BLAKE3 of the sorted
  headers) and its header count. `jolt inspect -vv` still lists the headers.
  The s10 cached build's jolt.log went from 19.0 MB to 0.68 MB, and s05's from
  9.6 MB to 0.34 MB.

### Results

s10, from `s10/results/20261206T015425Z-base-9775865` and
`20261206T051621Z-wp2-14b3c83` (10 runs each):

| Scenario | base (s) | wp2 (s) | User (s) | System (s) |
| --- | --- | --- | --- | --- |
| cached | 6.118 ± 0.435 | 5.459 ± 0.273 | 18.6 → 13.8 | 3.9 → 4.5 |
| touch-hot | 6.174 ± 0.248 | 5.728 ± 0.337 | 19.4 → 14.1 | 3.8 → 4.5 |

The wall time falls by 0.4-0.7 s and the CPU time by 26%. The lookups ran in
parallel already, and the serial instantiation in front of them (WP1's
hotspots 1 and 3) takes most of the wall time, so most of WP2's CPU saving
doesn't show in the wall time. It adds to WP1's gain once instantiation is
fast.

Full-scale CMake and Meson: the planned `cmake-cached` and `meson-cached`
can't be measured on master 9775865 (below). In their place, `jolt inspect -vv`
of the whole import, which fingerprints the 4,400 jobs the way the cached
build looks them up, without placing (hyperfine, 5 runs after 1 warmup):

| | base (s) | wp2 (s) | User (s) | System (s) |
| --- | --- | --- | --- | --- |
| inspect bigcmake | 12.102 ± 0.062 | 4.818 ± 0.060 | 9.22 → 4.49 | 3.13 → 0.57 |
| inspect bigmeson | 11.235 ± 0.050 | 3.578 ± 0.030 | 8.10 → 3.24 | 3.40 → 0.58 |

That is 2.5x and 3.1x faster. The fall in system time matches hotspot 5:
`Executor::host`'s stats and directory reads, 41% of cmake-cached's samples in
the baseline profile.

### Fingerprint identity

The base and wp2 binaries were run in turn on the same primed workspaces:

- **Cached builds' jolt.log, s05 and s10.** Every lookup has the same
  fingerprint and result: 1,100 of 1,100 and 2,200 of 2,200 identical, all
  hits. Every compile matched a record with the same number of headers
  (1,000 and 2,000).
- **`jolt inspect -vv` outputs.** These are byte-identical:
  - s05 l0097, l0098 and l0099;
  - s10 l0199;
  - the full CMake import, 401,248 lines (4,403 fingerprints);
  - the full Meson import, 407,397 lines.

### Found on master (for WP3)

- **Full Ninja imports' cached builds take about 750 s instead of 5.8 s.**
  The cause is that hard-link placement (ENGINE-004 rule 15) changes the
  cache files' ctime. The `checked` records' stamps of CACHE-001's metadata
  check (`src/cache/local.cpp`, `checkFiles`/`updateStamps`) then stop
  matching. The placed files are rehashed, and the whole artifact's record is
  rewritten for each job that places from it. With about 21,000 files in the
  install artifact and 4,400 jobs, that is quadratic.
- **A cold full Meson prime hung.** Master, with the cache size check of
  `local.cpp:308` taken out for priming, stopped at 0% CPU on a futex after
  about 4,000 of 4,400 jobs and was killed after 3,542 s. A debugger couldn't
  attach (ptrace_scope 1). The full CMake prime finished in 384 s.

## WP3: the local cache and jobs (2026-12-06)

Branch `worktree-agent-a47d01c9a47a634dc` at a79ad2d (go++ 9cd64cd, on 8235be0; after
the merge of master, branch `wp3-cheap-clone` 5a99b36 on 6ca8ae8), against master 2db06c2 (go++ 8235be0), which has
IDENT-003 and ENGINE-004 rule 15 (placement by reflink or hard link). Both
binaries built with the legacy build and copied to fixed paths
(`~/.cache/jolt-refws/wp3/bins/jolt-base-2db06c2`, sha256 `4f47cd795638eb24…`;
`jolt-wp3-a79ad2d`, sha256 `b38be09ec5d9711e…`). Same machine and setup as
above (CPUs 0-7, host gcc); the s10 C++ workspace and the full CMake and Meson
projects generated afresh under `~/.cache/jolt-refws/wp3` and primed by the
WP3 binary (the same fingerprints), then benchmarked with each binary in turn.

| Scenario | master 2db06c2 | WP3 a79ad2d | |
| --- | --- | --- | --- |
| s10 cached | 6.593 ± 0.394 s (user 20.2, sys 4.3) | 5.955 ± 0.319 s (user 16.8, sys 4.7) | -10% |
| s10 edit-hot (558 compiles) | 77.4 ± 8.4 s (user 173.2, sys 298.4) | 23.0 ± 0.3 s (user 76.7, sys 77.6) | 3.4x |
| full cmake-edit-leaf | 20.5 s (1 run, see below) | 11.93 ± 0.13 s (user 8.7, sys 6.0) | 1.7x |
| full meson-edit-leaf | 768 s (1 run; user 739) | 13.00 ± 0.26 s (user 10.0, sys 5.5) | 59x |
| full cmake-cached | (not run: as meson-edit-leaf's) | 5.17 ± 0.20 s (user 4.1, sys 2.5) | |
| full meson-cached | (not run) | 4.81 ± 0.04 s (user 3.9, sys 2.7) | |

Legacy Jolt's s10 edit-hot was 26.8 s above: the new Jolt is now faster at it.

**Master with hard links: every Ninja-import build is quadratic.** Since
ENGINE-004 rule 15, .jolt/out holds hard links to the cache's files, and
the next build empties it link by link (`LocalCache::RemovePlaced`). Each
unlink changes the cache file's change time, which CACHE-001 rule 11
records; master read and rewrote the whole `checked` record file of the
artifact for every link: 21,000 links × a 21,000-line file per build. On
master, emptying the CMake project's .jolt/out alone took over 9 minutes
(seen while profiling; the run was stopped), and meson-edit-leaf took
768 s, 739 s of it the client's CPU. The 20.5 s of master's cmake-edit-leaf
is a run that found .jolt/out already emptied by the stopped one: it is
master without that cost. The earlier full-scale numbers above (17.6 s and
19.2 s, before hard links) are the fairer "before" for both.

### What changed

- **Hotspot 4, the cache's size (CACHE-001 rules 8-10, 14-17).**
  `<cache>/size` holds the counted size and when a walk last set it
  (`src/cache/local.cpp:242` `SizeLock`, `:288` `adjustSize`, `:294`
  `makeRoom`), under an exclusive flock on `size.lock`. Every change of the
  cache's content adds or subtracts its bytes: a stored artifact is counted
  before its rename makes it visible, a removed one once it is gone, and a
  rewritten or appended record once written, so that a walk running
  meanwhile counts a change twice rather than not at all. Store walks only
  when the count is missing, damaged, older than an hour, or says the limit
  would be crossed, and the walk's exact size decides eviction as before.
  Checked on s10 (`find` over the cache before and after each build): with
  a fresh count, a leaf and a hot edit each ended with the count exactly
  the cache's size; with a count two hours old, so that the build's first
  store walks while other jobs write, it ended 24-28 KB above (of 200 MB).
  That check also found a reservation RemovePlaced took for its appended
  records lost when a walk came in between (16 KB below), fixed in the
  commit 3c75e97 by counting each appended record like the others.
- **Hotspot 6, CPU slots (ENGINE-005).** `src/engine/cpus.cpp:200`
  `CpuSlotsState`: the slot files and the gate stay open; one waiting job
  per process polls for all (`:275` `pass`, `:453` `Acquire`), oldest
  first, the job held back too long taking the gate exclusively as before;
  a slot given back in this process wakes the poller at once (`:327`).
- **Hotspot 7, job start (SANDBOX-001, ADR-0008, ADR-0021).** go++'s
  `ForkExec` clones a child that enters a new user namespace with
  `CLONE_VM` instead of copying the client
  (`third_party/go++/src/syscall/exec_linux.cpp:608`), keeping its stack
  until it has exec'd (`:433` `childStack`) and its signal mask in its
  arguments (`:183`). The sys time of s10 edit-hot fell from 298 s to 78 s.
- **Hotspot 8, placement (ENGINE-004 rules 13, 15; CACHE-001 rule 11).**
  `RemovePlaced` (`src/cache/local.cpp:1071`) reads an artifact's records
  once for all its links and appends each new change time (a later line
  for a path replaces an earlier one) instead of rewriting the file per
  link. Extract and ExtractFile use the memoized manifest instead of
  copying the artifact's output.
- **Hotspot 9, include records (IDENT-002, CACHE-001 rule 9).**
  `MatchedIncludeRecord` (`:1233`) only sets the file's time when the
  matched record is the first one of the file this process read, unchanged
  since (`IncludeRecords`, `:1168`, remembers its stamp and first record).

Cold builds (priming with the WP3 binary, `-j 6`, not benchmarks): s10 65 s,
full CMake 212 s, full Meson 105 s, against 398 s, 451 s and 375 s above
(primed then by a binary without the size check, on an older master).

### After merging WP1 and WP2

Master 71148e7 (WP1 and WP2 merged) doesn't compile: WP2's lookup takes a
`std::span` over `job.inputs`, which WP1 made a `dsl::ValueList`. Master
e32d09c's fix keeps the span over a copy that ends with its block, where a
compile's inputs have no shared list (a worker's job: ClusterTest crashed
in `Executor::run`); WP3 keeps the copy for the whole of `run`. The merge
also brings the second regression found by the WP2 agent on master 9775865: since the records hold the change time
(5bf4b45), every hard link that staging made into a job's directory, and
its removal with the directory, made the next job's staging hash the file
again and write the whole artifact's records. Now the cache makes and
removes those links itself, one at a time per process, and where the file
was as recorded just before and only its change time changed, the record
takes the new one (CACHE-001 rule 11, as for .jolt/out); those records are
written at most every 10 s and when the cache is closed
(`src/cache/local.cpp:713` `placeEntry`, `:727` `relink`, `:783`
`unstage`, `:813` `writeRelinked`, `:1403` `Stage::~Stage`).

Cold builds, a fresh local cache and no .jolt, `-j 6` (not benchmarks):

| Binary | full Meson | full CMake |
| --- | --- | --- |
| master 2db06c2 (legacy build) | 581 s | |
| WP3 6336f62, WP1 and WP2 merged (new Jolt build) | 151 s, 120 s | 181 s |

The hang the WP2 agent saw (a cold full Meson build of master 9775865
with the size check removed, stopped at 0% CPU after about 4,000 of 4,400
jobs) didn't happen in these four cold builds; a watchdog would have sent
SIGQUIT, which makes go++ print every fiber's stack.

Final benchmarks, WP3 6336f62 with WP1 and WP2 merged, built with the new
Jolt (`jolt build jolt.cli`, as WP2's; the legacy build of the merged
sources went over the 8 GB scope), sha256 `1e6dc966b4242529…`, at
`~/.cache/jolt-refws/wp3/bins/jolt-dev-6336f62`; same workspaces, primed by
it (cold, as the fingerprints changed: s10 70 s, full CMake 262 s, full
Meson 161 s):

| Scenario | Mean ± σ (s) | User (s) | System (s) | Runs |
| --- | --- | --- | --- | --- |
| s10 cached | 1.601 ± 0.102 | 3.0 | 1.3 | 10 |
| s10 edit-leaf | 2.255 ± 0.211 | 3.3 | 1.7 | 10 |
| s10 edit-hot | 22.36 ± 0.09 | 80.1 | 78.5 | 2 |
| full cmake-cached | 2.867 ± 0.140 | 2.4 | 1.1 | 10 |
| full meson-cached | 2.452 ± 0.113 | 2.0 | 1.0 | 10 |
| full cmake-edit-leaf | 10.20 ± 0.23 | 6.8 | 4.4 | 5 |
| full meson-edit-leaf | 12.09 ± 0.23 | 9.2 | 4.0 | 5 |

Full-scale cached builds are back below the 5.8 s of the Dec 5 baseline
(master with hard links: about 750 s, emptying .jolt/out). Tests: the full
suite on the merged branch (b84c7f6), 2,758 passed, 1 skipped (the reflink
test, ext4), none failed.

### Open questions

- CACHE-001 rule 11 names .jolt/out for recording the change time of
  Jolt's own hard link; WP3 does the same for a job's staging links. A
  write through a link that keeps the size and modification time is still
  found by its change time, except one made within the same tick of the
  file system's clock as Jolt's own link or removal, which Linux's
  multigrain timestamps (6.13 and later) rule out for a time Jolt has read;
  .jolt/out has the same window. Should rule 11 say so for staging?
- The count is upward-biased but not exact: a write by a program that
  doesn't count (an older Jolt sharing the cache) is corrected only by the
  hourly walk; and a cache kept at its limit walks on every store (no
  hysteresis), as eviction stops right under the limit. Hysteresis would
  change rule 9 ("until it is under the limit again").
- CPU slots: the jobs waiting in one process are served oldest first, and
  a later job that wants fewer CPUs may start while an earlier one waits
  for more (ENGINE-005 rule 14's gate still bounds the wait).

## WP5: Value copies and instantiation, round 2 (2026-12-06)

Branch `worktree-agent-adc9ce889c0e02ce7`, on master 9420ed0. Binaries,
both built with the new Jolt (`jolt build -j 6 jolt.cli`), at
`~/.cache/jolt-refws/wp5/bins/`: base `jolt-base-9420ed0`
(sha256 `ff80faa5bbd6282a…`), WP5 `jolt-wp5-062ee19` (`3678d4171f556fe7…`).
CPUs 0-7, hyperfine `-N`, 1 warm-up; peak RSS from `/usr/bin/time` (one
run); each under `systemd-run --user --scope -p MemoryMax=10G`. The
workspaces are generated by `scripts/refws/gen.py` as before.

Profile first (perf, page faults and CPU, full `jolt inspect default`,
6.26 GB): every read of a dependency's artifacts (`deps.x.y`, a member, an
index, `Scope::Set`, the `+` of two lists, Coerce) copied each item of its
lists, and each declared job's copies (session, instance information)
copied its arguments and candidate list; the instance's visible artifacts
held a copy of the candidate headers its compiles already share; each
compile's `-I<dir>` arguments were strings of their own. CPU time was
mostly page faults of those copies (half of it in the kernel's compaction)
and, at full scale, instances merging their dependencies' artifacts one at
a time under the session's mutex.

What changed (DSL-002, DSL-003, DSL-009, IDENT-001, IDENT-002, CXX-002,
ENGINE-002, ENGINE-009; ADR-0021):

1. **Copy-on-write storage in `dsl::Value`** (`src/dsl/value.hpp`,
   `CowVector`): a value's items, entries and segments are one shared,
   immutable vector until a copy is changed, which then gets its own
   (`Mut()`, `push_back`, `insert`, `erase`, `Append`); reading is
   read-only. Copying a value is O(1). `KeepLast` and `AppendKeepLast`
   leave a list without duplicates as it is, so a merged list with one
   contributor shares it; `+` onto an empty list shares the other; Coerce
   keeps a value that already has its type.
2. **Declared jobs** (`src/dsl/rules.hpp`): `run` and `candidates` are
   CowVectors, shared by the session's copies of a job.
3. **Interning per task** (`dsl::ValueInterner`, `src/dsl/value.cpp`): a
   task's jobs' arguments and fields become the first Identical value (the
   same in every field, not only those `==` compares), so the `-I<dir>` of
   its compiles share one string and equal field lists one vector.
4. **Visible headers share the candidate list** (`src/engine/session.cpp`):
   when an instance's merged `headers.files` is Identical to one of its
   compiles' candidate lists (`TaskEvaluation::candidate_lists`), it holds
   that list instead of a copy.
5. **Merging outside the session's mutex** (`src/engine/session.cpp`,
   `instantiateOrFail`): an evaluated instance's artifacts don't change and
   `instances_` keeps it in place, so the dependencies' artifacts are merged,
   and the instance's visible artifacts made, without holding the mutex.
   Without a private dependency, the transitive artifacts passed up are the
   ones seen: merged once, shared.

Behavior and fingerprints are unchanged: `jolt inspect -vv` (text) and
`jolt inspect --json` are byte-identical between base and WP5 on primed
workspaces: s05 l0000, l0050, l0097, l0098, l0099 and `default`; s10 l0100,
l0190, l0199 (11 fingerprint lines each, "in the local cache"); full CMake
import `bigcmake` (401,248 lines, 4,403 fingerprint lines, 52 MB of JSON)
and full Meson import `bigmeson` (407,397 lines, 4,403 fingerprint lines),
each primed by a cold build with the base binary (CMake 211 s / 1.3 GB,
Meson 134 s / 1.1 GB).

| Scale | Scenario | base (s) | WP5 (s) | base user / sys (s) | WP5 user / sys (s) | Runs |
| --- | --- | --- | --- | --- | --- | --- |
| s10 | `inspect default` | 0.950 ± 0.013 | 0.200 ± 0.016 | 1.87 / 0.28 | 0.60 / 0.19 | 10 |
| s10 | cached `build` | 1.221 ± 0.050 | 0.492 ± 0.017 | 3.00 / 0.43 | 1.69 / 0.31 | 10 |
| s25 | `inspect default` | 3.401 ± 0.030 | 0.604 ± 0.030 | 6.25 / 1.36 | 1.82 / 0.37 | 5 |
| s25 | cached `build` | 3.923 ± 0.074 | 1.073 ± 0.041 | 9.21 / 1.62 | 4.80 / 0.62 | 5 |
| full | `inspect default` | 30.15 ± 0.37 | 6.07 ± 0.65 | 43.2 / 20.5 | 15.7 / 9.2 | 3 |
| full | CMake cached `build bigcmake` | 2.764 ± 0.055 | 2.917 ± 0.176 | 2.34 / 1.09 | 2.28 / 1.10 | 5 |
| full | Meson cached `build bigmeson` | 2.371 ± 0.021 | 2.342 ± 0.027 | 1.92 / 1.07 | 1.92 / 1.04 | 5 |
| full | `inspect bigcmake` | 0.101 ± 0.001 | 0.106 ± 0.006 | 0.12 / 0.20 | 0.13 / 0.20 | 3 |

| Scale | Peak RSS (MiB) | base | WP5 |
| --- | --- | --- | --- |
| s10 | `inspect default` | 503 | 375 |
| s10 | cached `build` | 536 | 397 |
| s25 | `inspect default` | 1,135 | 707 |
| s25 | cached `build` | 1,148 | 781 |
| full | `inspect default` | 5,975 | 3,396 |
| full | CMake cached build | 204 | 199 |
| full | Meson cached build | 208 | 196 |

Peak RSS of full `inspect default` by step (one run each, before the
final benchmark): base 6,255 MB; items and entries copy on write 5,449 MB;
declared jobs' run and candidates shared, visible headers sharing the
candidate list 4,230 MB; segments copy on write and interning 3,581 MB;
merging outside the mutex 3,488 MB (wall 35.0 s to 6.4 s, user CPU 43.5 s
to 21.5 s with that step alone).

The CMake and Meson imports instantiate one task each, so they don't
change. The full-scale C++ tree's cached build isn't measured: it needs a
cold full build to prime the cache, which this round didn't run (the s25
cold build with WP5: 229 s, 2.4 GB peak, `-j 6`).

What remains at full `inspect default` (3.4 GB, from allocation counts
taken during the work): the executables' candidate header lists, which
`execute.cpp` turns into a contiguous span of their own (about 1.1 million
values, about 200 MB; left for WP4, which changes `execute.cpp`); the
staged-file maps (`SharedMap<std::string, std::string>` by `StagedKey`,
about 4.5 million entries, about 640 MB), whose keys and placements are
strings made per instance; the jobs' run arguments (about 500 MB); and
the go++ fiber stacks (256 KB each). Of the CPU time left, half is still
page faults (mimalloc's fresh pages, the kernel's compaction), then
`AppendKeepLast` (19 %) and the `std::map` merges of artifacts.

## WP4: staging after the CPU grant (2026-12-06)

Branch `worktree-agent-afb9ca9defba90848`, against master c1e688e (WP5
merged; go++ 5a99b36 for both). Both binaries built with the new Jolt
(`jolt build -j 6 jolt.cli`) and copied to
`~/.cache/jolt-refws/wp4/bins`: base `jolt-base-c1e688e` (sha256
`3678d4171f556fe7…`), WP4 `jolt-wp4-dev` (`7585ebbda1993cda…`, the same
bytes as the branch head a6936a8 builds). Same machine as above, host gcc
15, `taskset -c 0-7`, `-j 6`, every run under the build lock in a 10 GB
scope. The C++ trees generated afresh under `~/.cache/jolt-refws/wp4`
(`gen.py --kinds jolt`); the trees, caches and binaries were removed
afterwards, and the sampled RSS series, GNU time lines and smaps summaries
kept in `~/.cache/jolt-refws/wp4/summary`. Peak RSS is GNU time's maximum resident set size
of the client, one run each unless the table says otherwise; "cold" is a
fresh local cache and no `.jolt`.

### What changed

- **A compile's candidate headers are gathered once it has its CPUs**
  (ENGINE-005 last rule, IDENT-002 rules 8 and 13, SANDBOX-001). The
  `Candidate` list (each candidate's key and content hash) and the
  workspace files to mount were built in `Executor::run` after the
  lookup missed and before `AcquireCpus`, so every compile waiting for
  CPUs held them: about 0.2 MB per waiting compile at s10 (710 candidates
  on average), 0.8 MB at full scale (WP1's estimate). They are built now
  right after the grant, with the rest of the staging
  (`src/engine/execute.cpp`). The lookup, the hit check and the device
  locks stay ahead of the CPU gate; the fingerprint, the include record
  matched or added, and what the sandbox shows are computed from the same
  values (the index's snapshot) as before.
- **A compile whose candidate list is its own reads it in place**
  (IDENT-002, CXX-002). A compile whose source is one of its task's
  candidates has no shared tail (`CandidateHeaders::InputsOf`), and
  neither have a worker's jobs and an included workspace's (`Relocate`);
  `run` copied their candidates into a vector for the whole of the job,
  waiting included. `dsl::ValueList::Head()` gives the values before the
  shared tail, which `run` now reads as a span; a copy is left only for a
  list that has both (none is made today). Full `jolt inspect default`
  doesn't change with it (two runs each: base 3,440 and 3,396 MiB, WP4
  3,403 and 3,394 MiB): a lookup's copy lasts only as long as the lookup,
  and instantiation sets the peak; the copy mattered for the compiles
  waiting for their CPUs, which held it.
- `engine::PeakStagingJobs()` counts the jobs of the process that hold
  that state at once; ENGINE-005 S29's new test
  (`ResourcesTest.ENGINE005_S29_OnlyJobsThatHoldTheirCpusGatherTheirCandidates`,
  10 compiles with 20 candidates each, a CPU limit of 1) sees 10 with the
  old order and 1 with the new.

### Results

| Workspace, scenario | base c1e688e | WP4 | |
| --- | --- | --- | --- |
| s10 cold, `-j 1`, stopped after 60 s (about 2,100 compiles waiting for the CPU) | 867 MB at 55 s (heap 770 MB, fiber stacks 84 MB) | 456 MB (heap 361 MB, stacks 82 MB) | -47% |
| s10 cold | 944 MiB, 60.9 s | 656 MiB, 60.6 s | -31% |
| s10 cached (5 runs) | 392-421 MiB, 0.57 s mean (0.46-0.67) | 398-425 MiB, 0.56 s mean (0.53-0.59) | same |
| s25 cold | 2,330 MiB, 244.9 s | 1,327 MiB, 208.3 s | -43% |
| s25 cached | 809 MiB, 1.37 s | 744 MiB, 1.32 s | |
| full cold | killed by the 10 GB scope after 25 s (RSS 10.1 GB, rising about 400 MB/s) | **5,837 MiB, 2,046 s** (user 6,603 s, sys 5,210 s), 20,614 jobs executed | fits |
| full cached (WP4's cache) | 3,632 MiB, 9.9 s | 3,698 and 3,651 MiB, 10.9 and 11.1 s | same |

Master 9420ed0 (before WP5), for comparison: s10 cold at `-j 1` reached
1,015 MB in 60 s. With WP5 instantiation is about 5x faster, so lookups
and executing jobs start sooner: the base's full cold build now grows
about 400 MB/s from 15 s on, where 9420ed0 grew 65 MB/s from 96 s
(WP1).

The full cold build with WP4 (RSS sampled each second): 4.1 GB at 10 s
(instantiation), 4.7 GB at 20 s, then a slow climb of 1-2 MB/s to the
peak of 5.8 GB at the end. A page-fault profile of 45 s in the middle
(`perf record -e page-faults -p`, the client's own faults only) shows no
per-job state any more: what faults is the copying of workspace inputs
into staging directories (`copyFile`, `gopp::io::Copy`) and the job
starts; the climb looks like mimalloc's fresh pages spread over the
heap, not something held per job.

### Fingerprint identity

- The full workspace's cache, filled by the WP4 binary's cold build, gave
  the base binary a cached build of 20,780 hits and no miss, executing
  nothing: every fingerprint and include record WP4 stored is the base's.
- s10, on a cache filled by the base binary: the cached builds' jolt.log
  of both binaries hold the same 2,200 lookups, all hits, with the same
  fingerprints and the same 2,000 include records matched (id and header
  count), byte-identical once sorted; `jolt inspect -vv` of the last
  top-level executable is byte-identical (1.96 MB).

### What else grows per ready job: fiber stacks

Each ready job runs on its own go++ fiber from the moment it is ready
(`Build::startReadyLocked`), and a compile waiting for its CPUs has
already fingerprinted and looked up on that fiber, touching about 38 KB
of its 256 KB stack. At full scale, 20 s into the WP4 build, the client
had 18,882 fiber stacks holding 696 MB of the 4.8 GB (smaps). Freed
stacks go back to go++'s pool with their pages, so that memory stays
for the whole build. It isn't fixed here: a compile can't wait for its
CPUs earlier without delaying its lookup's hit check (ENGINE-005 S05),
and bounding it needs both a limit on the executing jobs this process
starts at once (in `Build`, for the jobs that take CPUs, with the 60 s
rule counted from readiness) and go++'s stack pool giving back the pages
of stacks it keeps beyond a few hundred: the lookups' fibers, as many as
the ready lookups, dirty the same stacks first. About 0.6 GB at full
scale.

### Open questions

- The cold full build's jolt.log is 3.3 GB: the verbose description of
  each job that ran lists every path its sandbox can read ("reads:"),
  every candidate header of every compile: jolt.log holds everything
  printed at the debug level (ENGINE-006 rule 20). As with the include records of
  WP2, shortening it would need ENGINE-006 to say so.
- WP5's staged-file maps (`SharedMap<std::string, std::string>` by
  `StagedKey`, about 640 MB at full scale) are instantiation state of
  `session.cpp`, not per ready job; left for a later round.

## O1: a fully cached build of the full reference workspace (2026-12-06)

Vision outcome O1: a fully cached build of the full reference workspace
(`scripts/refws/gen.py`, 2,000 recipes, 20,000 sources, 60,000 headers,
20,614 jobs looked up) in under 5 s on 8 CPUs. Branch
`worktree-agent-a77f8862200512ba2`, from master 6728856 (WP4), master
1f70848 merged before the last measurements. Binaries built with the new
Jolt (`jolt build -j 6 jolt.cli`) and kept in `~/.cache/jolt-refws/o1/bins`:
base `jolt-base-6728856` (sha256 `7585ebbda1993cda…`, WP4's binary), O1
`jolt-o1-final` (`8799d58d6094a57e…`, the branch head d8b9d9d plus the
merge). CPUs 0-7 (`taskset`), every run under the build lock in a 10 GB
scope, workspaces and caches in `~/.cache/jolt-refws/o1/<scale>`, primed
once by the base binary (`jolt build -j 6`, cold). Phases from a stamped
`jolt build -v` (each job's finish time) and `perf record -F 999 -g
--call-graph fp`, samples classified by the job kind on their stack.

### Where the base's 11.9 s went

| Phase | base 6728856 | O1 |
| --- | --- | --- |
| discovery, parsing (8,014 + 2,001 jobs) | 0.02-0.33 s, 8 CPUs | 0.02-0.41 s |
| instantiation (1,875 instances) | 0.16-5.97 s, about 7 CPUs | 0.19-2.99 s, 5-6 CPUs; the candidate lists made meanwhile |
| fingerprints and lookups (166 lookup jobs, 20,614 fingerprints, 18,740 include records matched) | 5.5-9.98 s, 6-7 CPUs | 2.5-3.97 s, 6-7 CPUs |
| placing artifacts (166 fetch jobs), index, logs | under 0.1 s | under 0.1 s |
| after the last job: freeing the session, the result and the executor | 1.5-1.9 s on one CPU | 0.24 s (index, records, log) |
| total (stamped `-v` run) | 11.86 s, user 46 s, sys 19 s | 4.21 s, user 18.6 s, sys 3.3 s |

CPU of the base by cause (perf, 78,000 samples): page faults 28%, of
which the kernel's compaction for transparent huge pages 21.6% (mimalloc
madvises its arenas, and the machine's defrag setting compacts
synchronously on each 2 MiB fault); in the fingerprint phase,
`Executor::candidateList` 38% (each compile hashed its 2,000 candidates'
contents to find the task's shared list, then the list was sorted and
checked) and `ident::Fingerprint` 24% (each compile encoded its 2,000
sorted candidate keys again, BLAKE3 compressing one 64-byte block per
9-byte tag); in instantiation, the staged-file maps' inserts and
comparisons about 34% and `AppendKeepLast` 22%; at the end, 1.5 s of
single-threaded `free`.

### What changed (no requirement changed)

1. **Exit** (`cmd/jolt/main.cpp`, `cli`, `Session::Finish`): jolt build's
   session isn't destroyed before the process exits
   (`SessionOptions::exits_after`): it saves the workspace index and
   writes the local cache's relinked records as the destructors would,
   and leaves its memory to the exit (-1.5 s). mimalloc's
   `allow_thp` is set to 0 from a constructor of priority 102, after
   mimalloc's own initialization (101), so that no arena is madvised for
   huge pages and the process isn't told to refuse them (its children
   aren't affected: `THP_enabled: 1`, no `hg` mapping in smaps; the base
   has one). The profile's compaction frames went from 5,164 samples to 0.
2. **Hashing** (`ident/hash.cpp`, `fingerprint.cpp`): `Hasher` buffers
   small updates and hands BLAKE3 16 KiB at a time (its SIMD `hash_many`
   then runs over many chunks); `EncodedStrings` encodes a task's sorted
   candidate keys once, and `Fingerprint` writes those bytes: the same
   bytes and digests.
3. **Candidate lists** (`execute.cpp`): made once per shared storage
   without hashing every candidate first, and made ahead of the lookups
   on a fiber per instance as its jobs are declared
   (`Executor::PrepareCandidates`), in instantiation's idle CPU;
   `WorkspaceIndex::SnapshotFile` doesn't copy the path.
4. **Instantiation** (`session.cpp`, `dsl/value.cpp`): an instance waits
   for its dependency on that dependency's own condition; the staged-file
   map is merged in key order (`SortedAdder`, the first dependency's file
   kept for a key, a dependency's own before what it passes up, as before);
   `KeepLast`/`AppendKeepLast` use one open-addressing array of value
   pointers with their hashes, and a list appended to one whose values it
   all holds is shared, not copied; the jobs declared per instance are
   indexed, so that placing a requested instance and finding its scans no
   longer walk every declared job under the session's mutex.
5. **Scheduling and lookups** (`build.cpp`, `session.cpp`): `Build` starts
   the jobs made ready since it last started jobs, in id order, rather
   than scanning all 20,000 jobs at each finish; a lookup fingerprints
   the jobs it reads on a few fibers in dependency order
   (`prefetchFingerprints`), not below a job whose fingerprint is known;
   include records' hex parsed by table; a job's toolchain moved, not
   copied.

### Results

Wall time is very sensitive to this machine's temperature: under
sustained load the package reaches 90 °C and the clock drops (a run's
user time grows about 20% over a series, for both binaries alike), so
both binaries were run alternately, round after round (`abab.sh`, after
one warm-up each), and the full scale also from a cool machine (package
under 60 °C before each series).

| Workspace (cached) | base 6728856 | O1 | |
| --- | --- | --- | --- |
| full, alternating, 8 rounds (warm to 90 °C) | 12.42 s mean (11.48-13.05), 3,526 MiB | 5.45 s mean (5.11-6.53), 3,658 MiB | -56% |
| full, from cool (hyperfine, 1 warm-up; O1 5 runs, base 3) | 10.92 s mean (10.27-11.95), 3,496 MiB | **4.46 s mean (4.10-4.63)**, 3,664 MiB | -59% |
| full, stamped `-v` run | 11.86 s, user 46.1 s, sys 19.4 s | 4.21 s, user 18.6 s, sys 3.3 s | |
| s25, alternating, 8 rounds | 1.26 s mean (1.22-1.35), 647 MiB | 0.64 s (0.60-0.68), 551 MiB | -49% |
| s10, alternating, 8 rounds | 0.46 s mean (0.44-0.48), 410 MiB | 0.28 s (0.26-0.33), 207 MiB | -39% |

Peak RSS at full scale is about 130 MiB higher (the encoded candidate
lists, 2,200 of up to 2,000 keys, kept for the build); at s10 and s25 it
is lower, mostly the freed memory not touched again and no huge pages.

### Fingerprint identity

Each scale's cache was filled by the base binary; then for each binary
two cached builds and `jolt inspect -vv` of the last top-level
executable, compared byte for byte:

| Scale | lookup lines of jolt.log, sorted | hits | include records matched (id, header count) | `inspect -vv` |
| --- | --- | --- | --- | --- |
| s05 (`gen.py --scale 0.05`, `l0099`) | 2,100, identical | 1,100 | 1,000 | 1,602,014 bytes, identical |
| s10 (`l0199`) | 4,200, identical | 2,200 | 2,000 | 1,960,294 bytes, identical |
| full (`l1999`) | 39,354, identical | 20,614 | 18,740 | 7,516,422 bytes, identical |

Tests: the full suite (`jolt.tests`, inside nix-shell) after the merge
with master: 2,790 tests, 2,789 passed, 1 skipped (ENGINE004_S15, no
reflink file system). New: `ENGINE003.JobsMadeReadyTogetherStartInTheOrderTheyWereAdded`,
`ENGINE003.JobsWaitingWhenTheBuildStopsNeverStart`,
`BLAKE3.AnySplitOfUpdatesGivesTheSameDigest`, the encoded case of
`IDENT002.SortedSharedCandidateHeadersGiveTheSameBaseFingerprint`,
`DSL009.AppendKeepLastOfASupersetSharesIt`,
`WorkspaceIndexTest.DIST001_ABuildThatExitsAfterwardsKeepsItsIndex`.

### What is left, if more margin is wanted

All of it implementation; none needs a requirement change.

- The lookups can't start before the top-level executables are
  evaluated (1.0-2.6 s), so about 1 s of fingerprinting (6-7 CPUs) follows
  instantiation, while CPUs idle during it (5-6 of 8 busy from 1.0 to
  2.5 s). Computing the side-effect-free part of a compile's lookup ahead
  (its base fingerprint and its include records' file), as the candidate
  lists are now, would move most of that second into the idle time; the
  log lines, the records' use and the hit check would stay in the lookup.
- Instantiation copies each task's transitive headers several times
  (merged artifacts, `CandidateHeaders`, compile arguments): Value copies
  and their allocations are the largest part of what is left of it.
- Candidate lists check each of a task's candidates against the index's
  snapshot (`SnapshotFile`, 1.3 CPU-s, memory latency in a hash table of
  80,000 paths).

## A build that changes nothing: kept lists and maps by their pieces (2026-12-24)

Since O1 a build keeps each task instance's evaluation (ENGINE-020) and
each compile's fingerprint (IDENT-004) in the local cache. This section
measures a build of the full reference workspace that changes nothing and
uses both, before and after the branch `list-pieces`. Before: master
125e0e33 (`jolt-125e0e33`). After: the branch's head (`jolt-pieces7`).
CPUs 0-7 (`taskset`), under the build lock in a 10 GB scope, the
workspace and cache of `~/.cache/jolt-refws/o1/full`. Kept evaluations
belong to one client build, so each binary's first build evaluates
(7-8 s): two warm-up builds before each series, the binaries alternating.
In the series that alternated the branch's binaries about one build in
five took 0.5 to 1 s longer with no more CPU time of its own; 40 builds in
a row with one binary show none. Not looked into: probably the kept
records that the binary's first, evaluating build is still writing in the
background.

| | master 125e0e33 | list-pieces | |
| --- | --- | --- | --- |
| wall | 2.35-2.90 s (16 runs, median 2.63) | 1.18-1.50 s (40 runs in a row, median 1.30) | -51% |
| user + sys CPU | 9.4-10.5 s + 2.8-3.1 s | 4.2-4.7 s + 2.1-2.5 s | -47% |
| peak RSS | 3,390 MiB | 1,710 MiB | -50% |

### What changed (no requirement changed)

A task instance's kept record holds its long lists (candidate headers,
include directories, arguments) and maps (where its dependencies' files
are staged) as what each adds to another's (ADR-0025). Reading a record
used to make every one of them a vector or a map again: 6.46 million
values in 13,600 lists at full scale, of which 0.79 million are a list's
own and the rest runs of another list's (42,265 runs, 895 of them a whole
list). Now:

1. A list read from kept data stays its pieces (`dsl::LazyVector`,
   `keep::KeptList`) until something reads it as a vector, and a map
   (`engine::LazyMap`, `keep::KeptMap`) until something reads it as a map.
   A record that holds one writes it again by its hash.
2. The hash of a list of candidate headers (IDENT-004 rule 2) is computed
   from the pieces: every candidate of the build gets a number once
   (`Executor::CandidateElements`), a list's numbers are its base's ranges
   and its own values', and the list's hash covers each header's producer,
   path and content in order, as before. The hash is the one a made list
   gives (`JOLT_CHECK_KEPT=1` compares fingerprints).
3. What a job's declaration looks for in its inputs, the generated files
   among thousands of workspace headers, comes from a summary each list
   makes once from its pieces (`LazyVector::Others`).
4. Whether a kept map has files of a producer, and whether it has a key,
   is answered from the maps of its chain (`KeptMap::MayHaveGroup`,
   `KeptMap::Has`) without making it.
5. A lookup's walk over the jobs it depends on, which fetches their
   fingerprints ahead, leaves the jobs that another lookup's walk has
   claimed (`Session::prefetching_`): each of 166 lookups used to walk
   every job below it under the session's lock.
6. An Encoder's tags and strings of up to 32 bytes go into the hasher's
   buffer with moves of fixed sizes instead of a call of memcpy each
   (`Hasher::UpdateTag`): a compile's key encodes some 800 short values.
7. go++ keeps a semaphore's waiters by address (go++ 2a002f7): closing a
   file, which releases a semaphore nothing waits for, walked past every
   fiber waiting for a mutex of the same bucket of the semaphore table.

By step, typical wall and peak RSS: master 2.6 s, 3,390 MiB; 1 to 3 and 5,
1.4 s, 2,220 MiB; with 4 and 6, 1.35 s, 1,710 MiB; with 7, 1.2 to 1.3 s.

### Faults of go++ found by the repeated builds

Repeating the build hundreds of times showed two faults of go++, both
fixed there with tests (go++ 1802e59 and d6d6275, in master 125e0e33):
about 1 build in 18 panicked with `std::system_error: No such file or
directory` (a fiber resumed by another thread wrote its errno into the
errno of the thread it had left, under a futex wait that had just
returned EAGAIN), and about 1 in 50 to 100 hung (more io_uring calls
completed on a ring than its completion queue holds; the kernel keeps the
rest aside until asked for them, and nothing asked). After the fixes, 200
builds in a row succeeded.

### What is left

`perf record -F 1999 -g` of one build of the branch before steps 4's
`Has`, 6 and 7: 8.2 CPU-s in 1.2 s, 5 to 8 of 8 CPUs busy throughout, so
less work is the only way down.

| Share of CPU | |
| --- | --- |
| 39% | instantiation: reading the kept records (17%, of which 11% the declared jobs and 10% reading 15,000 small files of lists and maps), declaring the jobs (10%), checking globs (3%) |
| 27% | the compiles' kept fingerprint keys, job by job (IDENT-004 rule 2): encoding each compile's influences (8%), its toolchain, inputs and cache checks |
| 5% | the candidate lists' hashes |
| 4% | closing files: go++'s semaphore table walked past the fibers waiting for one mutex (step 7) |
| 6% | listing directories and lstat of each entry, for the workspace's files |
| 34% | of all samples are in the kernel: page faults on fresh memory (6%), stat (5%), io_uring submissions (3%) |

musl's memcpy and memcmp take 14% and 6% of that CPU time between them
(a byte loop up to alignment and rep movsq; a byte loop): a client linked
with an experimental memcpy, memmove and memcmp of fixed-size moves and
SSE2 (branch `exp-memfast`, not merged, no decision recorded) took 1.05
to 1.19 s with 3.4-3.7 s of user CPU against 4.2-4.7 s.

The next step of size is to keep the fingerprints of a whole task instance
under one key, so that a task instance nothing of which changed declares
no job and looks none up: that takes most of the first two rows. It needs
IDENT-004 reworded, and every machine read of the fingerprint code
recorded and replayed (about 12 kinds, some of them made inline).

## A build that changes nothing: a task instance's kept fingerprints (IDENT-005, 2026-12-24)

The step the section above ends with, as the requirement IDENT-005: a
task instance whose jobs are all C++ compiles, archives and links keeps
its jobs' fingerprints together, with a record of what their lookups read
(the kept evaluation, `--salt`, the variables, the toolchain, the system
libraries, the input files, one hash for each compile's candidate headers,
and the fingerprints of the jobs of other task instances that its jobs
read). The next build checks the record when it instantiates the task
instance and gives its jobs their fingerprints without a lookup.

Same workspace and command as above (`taskset -c 0-7`, 8 P-threads, two
warm-up builds after switching binaries):

| | wall | user | sys | peak RSS |
| --- | --- | --- | --- | --- |
| master 8703d00a | 1.09 to 1.15 s | 3.7 to 3.9 s | 2.0 to 2.2 s | 1.75 to 1.80 GB |
| with IDENT-005 | 0.88 to 0.91 s | 2.45 to 2.55 s | 1.8 to 2.0 s | 1.72 to 1.74 GB |

1,874 of the 1,875 task instances use their record (the last is the task
`default`, which has no job). The jobs are still declared, and each needed
job still has a lookup job in the build, which finds its fingerprint
known.

### What is left

`perf record -F 1999 -g` of one such build: 4.6 CPU-s in 0.75 s. By time:
the first 0.2 s list the workspace and parse the recipes, 0.45 s
instantiate the task instances with all 8 CPUs busy, and the last 0.1 s
marked the artifacts and include records used (now done by the check
itself, beside the instantiation).

| Share of CPU | |
| --- | --- |
| 20% | reading the kept evaluations: the declared jobs (12%), the kept maps (5%) |
| 17% | checking the records: the hashes of the candidate lists (11%, of which 6% is finding each of a list's own values among the build's candidates), the toolchain and the files (2%), the artifacts (2%) |
| 8% | declaring the jobs |
| 5% | marking artifacts and include records used |
| 5% | listing directories and lstat of each entry |
| 3% | parsing the recipes |
| 44% | of all samples are in the kernel: reading the kept files, stat, io_uring submissions, page faults, starting threads |

No row is large any more. What would still take a share:

- Not declaring the jobs of a task instance that uses its record until
  one is needed, and not reading them from the kept evaluation until then
  (the first and third rows, about 20% together). The check then needs
  the candidate lists from the record, not from the declared jobs.
- A record of which files changed since a record was written, kept with
  the workspace index, so that a list of candidate headers is unchanged
  when none of the changed files is in it, without hashing it (the 11%).
- Past that, the cost is one check for each task instance, 1,875 of them
  here. Only a record for the whole build, checked against the set of
  changed files, would make an unchanged build cost less than its task
  instances: a requirement of its own.
