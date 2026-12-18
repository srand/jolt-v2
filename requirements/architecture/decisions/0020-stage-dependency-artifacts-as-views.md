# ADR-0020: Show dependency artifacts to jobs as read-only views of the local cache

- **Status:** accepted (2026-12-01)
- **Date:** 2026-12-01
- **Requirements:** DSL-037 (amendment 2026-12-18), SANDBOX-001 (rules 16-17, S15, S16), CACHE-001 (rules 11-12, S08, S09, S11, S12),
  ENGINE-006 (rules 23-25, S22-S25); affects CXX-001, DSL-008, DSL-016, CACHE-004,
  CACHE-005, DIST-001, DIST-003; ADR-0008

## Context

**What happens today.** Before a job's command runs, the executor
(`src/engine/execute.cpp`) places every dependency artifact the job reads in
the job's own staging directory, `~/.cache/jolt/jobs/<id>/deps/`: at
`deps/<fingerprint>/` and, where the job reads it by name,
`deps/<config>/<task>/<artifact>/` (CXX-001). Each file is a hard link to the
local cache's file (`LocalCache::Extract`, `Place::link`), and before each link
the file's content is hashed again (CACHE-001 rule 11 as it stood). The
sandbox (ADR-0008) bind-mounts `deps/` read-only at its real path, so the job
sees the files where its command and its compiler's prefix maps say they are.

**What it costs.** Measured in a monorepo whose C++ toolchain is a task
artifact (a Yocto SDK, 1.4 GB in 38,916 files), on a 20-core machine:
`jolt build px2.unittests` ran 0-1 jobs at a time while the client used 3-4
cores and read about 450 GB in under 3 minutes. A run stopped after 528 s
had about 250 jobs done and had used 3024 s of user and 2765 s of system
CPU. Every job that compiles re-hashed the whole SDK (1.4 GB of reads) and
made 38,916 hard links, which it removed again when it ended; link and
unlink each take the file system's journal (jbd2 waits), and each changes the
cache file's change time.

**Forces.**

- **Same paths.** Jobs see real paths (CXX-001 rule 1); commands, compiler
  prefix maps (`-ffile-prefix-map=<stage>/deps=/jolt/deps`), depfiles and
  include records name files under the job's `deps/`. Whatever replaces the
  links must show the artifact at exactly those paths.
- **Read-only.** A job must not change the local cache's copy: other jobs and
  builds use it, and it is the copy published and reused (CACHE-INV-003).
  Today the read-only bind mount of `deps/` prevents writes through the
  links.
- **Unprivileged.** Clients run as the user (ADR-0008). Linux user and mount
  namespaces allow bind mounts inside the sandbox; nothing allows them on the
  host.
- **Every OS.** The client and workers run on Linux, macOS and Windows
  (principles.md). Only Linux has mount namespaces (ADR-0008).
- **Remote workers** stage the same way the client does: a worker fetches an
  artifact from the shared cache into its local cache, checking each object's
  hash as it arrives (CACHE-002), and its executor stages from there.
- **Host-side readers.** Some of the client's own code reads a staged
  dependency's files before the command runs: the shared libraries of a task
  toolchain's or a tool's executables (the sandbox's closure, ADR-0008), a
  CMake or Meson project's `CMakeLists.txt` or `meson.build`, a tool's files
  assembled in one directory (DSL-008), and a C++ module's source after a
  failed scan.

## Decision

On Linux, a dependency artifact is not placed in the job's staging directory
at all. The sandbox shows the local cache's directory of the artifact's files
(`artifacts/<xx>/<fingerprint>/files/`) read-only at the path the job sees it
at: a bind mount with `MS_RDONLY` at `deps/<fingerprint>/`, and one at
`deps/<config>/<task>/<artifact>/` when the job reads it by name. The
staging directory holds only an empty directory as the mount point. The
same goes, with one bind mount per file, for the files of a tool's bin
artifact assembled in `tools/<name>/` (DSL-008) and for the files of a task
that exports environment variables, where their `${root}` is (DSL-016).

Before an artifact is shown, the local cache checks it (CACHE-001 rules
11-12): each file's inode number, size, modification time and change time are
compared with those recorded when its content hash was last checked, and
only a file whose metadata differs is hashed again. Without hard links,
staging no longer changes the cache files' change time, so an unchanged
artifact is never re-read.

Host-side readers read a staged dependency's file at the local cache's path
of that file (a map from each mount's path in the sandbox to its source),
never through the empty mount point.

Where an artifact can't be shown whole at one path, because two producers'
files are staged by name below the same directory (an artifact that DSL-021
adds a rule's outputs to), the files of that directory are hard-linked as
before, and the cache re-hashes those files the next time they are staged.

### What the job sees

| Where | Today | Now (Linux) |
| --- | --- | --- |
| `deps/<fingerprint>/<path>` | hard link in the job's staging directory | the cache's file, through a read-only bind mount |
| `deps/<config>/<task>/<artifact>/<path>` | hard link | the cache's file, through a read-only bind mount |
| `tools/<name>/<path>` | hard link | the cache's file, through a read-only bind mount of that file |
| writing any of them | `EROFS` (the read-only mount of `deps/`) | `EROFS` (each mount is read-only); a write outside what the job can write (SANDBOX-001) |

The paths are unchanged, so commands, prefix maps, depfiles, include records
and fingerprints are unchanged. The kernel enforces the read-only view; the
seccomp supervisor reports the attempt as before.

### Other operating systems

- **macOS** has no mount namespaces. A job gets its own copy of each
  dependency artifact at the same paths, made with `clonefile`, which on APFS
  shares the blocks and reads no content, and the job's Seatbelt profile
  allows it no writes there. A copy doesn't change the source's change time,
  so the cache's check stays metadata-only. Where cloning isn't possible
  (another volume, HFS+), it falls back to hard links (the cache re-hashes
  linked files the next time) and then to copies.
- **Windows** already stages copies (ADR-0008: block cloning where the
  volume supports it, otherwise copies), ACLed for the job's AppContainer
  with read access only.
- Neither has a sandbox implementation yet; until it has, this repository's
  code keeps the hard-link placement off Linux.

### Remote workers

A worker on Linux stages exactly as the client does, from its own local
cache. The scheduler and the wire protocol don't change: `staged_at` still
names `deps/<fingerprint>` or the by-name directory, and the worker turns
each into a bind mount instead of a tree of links.

## Alternatives considered

- **Per-job hard links (today):** rejected. Per job it costs one link and one
  unlink per file, both journalled, and, because each changes the file's
  change time, defeats any metadata check, so every staging re-hashes the
  whole artifact. For the 38,916-file SDK that is 78,000 metadata operations
  and 1.4 GB of reads per compile.
- **Per-job hard links with metadata checks that ignore the change time:**
  rejected. It removes the reads but keeps the 78,000 journalled operations
  per job, and without the change time a write that restores the
  modification time (`touch -d`) goes undetected. CACHE-001 now requires the
  change time.
- **One shared staged tree per build per artifact** (link the artifact once
  into `~/.cache/jolt/builds/<build>/deps/<fingerprint>` and bind-mount that
  directory into each job): rejected. It still costs one link per file per
  build, and per worker, and the tree must outlive every job of the build
  that reads it, which needs reference counting across crashes. The jobs
  would see a different path from `deps/<fingerprint>` inside their staging
  directory unless the tree is bind-mounted there anyway, which is the
  chosen design with an extra copy.
- **Show the artifact at the local cache's own path** (no mount point in the
  staging directory, the job reads `~/.cache/jolt/artifacts/...`): rejected.
  It changes the paths jobs see, so prefix maps would need one entry per
  dependency, and native CMake and Meson jobs, which see their dependencies
  at the fixed `/jolt/deps` (CMAKE-002), would need another layout.
- **overlayfs or a FUSE view:** rejected. Unprivileged overlayfs needs Linux
  5.11 and adds nothing a read-only bind mount doesn't give; FUSE needs a
  daemon and a device. Both are new mechanisms without a requirement.

## Consequences

- **Staging cost is per artifact, not per file:** one `mount` system call in
  the sandbox and, for the cache's check, one `lstat` per file. Staging a
  38,916-file artifact reads no file content when nothing changed.
- **Mount count.** A job gets one mount per dependency artifact, plus one per
  tool file and exported-environment file. Linux's limit per mount
  namespace (`fs.mount-max`, 100,000) is far above that.
- **Nested sandboxes** (the tests of `jolt.verify` start sandboxes inside
  one) bind directories of a cache inside the outer sandbox's writable
  temporary directory, which has no locked mounts below it, so the kernel
  allows the bind.
- **What the check no longer detects:** a change to a cache file's content
  that leaves its inode number, size, modification time and change time as
  recorded: silent corruption of the storage medium, or someone writing the
  block device directly. CACHE-001 rule 12 states this. A user who suspects
  such corruption runs `jolt clean`.
- **Host-side readers** must go through the mount map. A new reader that
  opens a path under `deps/` on the host will find an empty directory; the
  tests of CXX-008 (a tool's shared libraries), DSL-016 (task toolchains) and
  CMAKE-001 (a project in a dependency's artifact) cover the existing ones.
- **How we would know it is wrong:** a job that needs to write into a
  dependency (it can't today either), or a platform whose kernel refuses the
  binds (the sandbox's probe would then have to try one, and fall back to
  links).

## Amendment 2026-12-18: laid-out artifacts (DSL-037)

An artifact whose export block uses DSL-037's placement operators (`/`,
`as`, `outputs(..., strip)`) is laid out by an `artifact.layout` job,
which Jolt performs itself: it writes the artifact's tree into its own
output, each file placed from the local cache as ENGINE-004 rule 15 places a
file in `.jolt/out` (clone, else hard link to the cache's read-only file,
else copy). For such an artifact the view of this decision is the
`artifact.layout` job's output: a dependent job still gets the artifact as one
read-only directory, and no rename, strip or merge happens at staging. An
artifact without placement operators is staged as before.
