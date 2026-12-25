# Caching and fingerprints

Jolt never runs a job whose result it already has. This page explains what
decides that, so you can predict what a change rebuilds, and how to find
out why something did.

It builds on [Getting started](getting-started.md), and uses these words
from it:

- A **task** is a named unit of work in a recipe (a `jolt.build` file),
  such as a library or a program. A task with all of its parameters bound
  is a **task instance**.
- A **job** is one step that Jolt schedules and runs for a task: one
  compile, one link, one download. The [rules](rules/writing-rules.md) a
  task uses decide which jobs it has.
- An **artifact** is the output of a job, kept in a cache.

You don't need this page to use Jolt: caching needs no setup. Read it when
a build rebuilds more, or less, than you expected, or when you write rules
of your own and want to know what makes their jobs run again.

## Fingerprints

Every job that produces an artifact has a **fingerprint**: a BLAKE3 hash
of everything that can influence its result. Its artifact is stored and
looked up under that fingerprint. If nothing that influences a job has
changed, its fingerprint is the same as last time, and the artifact stored
under it is the job's result: the job doesn't have to run.

A job's influences are:

- the fingerprint format version (changes only when a Jolt release changes
  how fingerprints are computed) and the job's kind, which says what the
  job does, such as `cxx.compile` for a C++ compile;
- its task, parameters, and the configuration attributes the task read,
  plus the target OS and architecture. A **configuration** is a named set
  of attributes in `jolt.workspace`, such as `linux-amd64-gcc`: the target
  OS, the architecture, the toolchain and any attributes of your own;
- the toolchain's identity. A **toolchain** is a compiler suite such as
  gcc, or a go or rust toolchain, and its identity covers its version and
  its files (see
  [Configurations and toolchains](guide/configurations.md#toolchains-installed-on-the-machine));
- each workspace input, by path and content hash, and whether it is
  executable; a symbolic link by its path and target, never followed;
- each input produced by another job, by that job's fingerprint;
- its command, with placeholders such as `${out}` left symbolic, and its
  outputs. `${out}` stands for the job's output directory, whose real path
  differs from machine to machine, so the fingerprint uses the placeholder
  and not the path;
- the environment variables its task passes in, with their values;
- [host programs](rules/tools-and-hosts.md#host-programs) (programs
  installed on the machine that a job runs, such as `python3`) and
  [system libraries](guide/system-libraries.md) (libraries installed on
  the machine that a job links), by the hash of their files;
- its [tools](rules/tools-and-hosts.md#tools) (programs that another task
  built), by the fingerprints of the jobs that built them;
- the names of the [capabilities](rules/writing-rules.md#capabilities) its
  rule grants it, such as `network`, which lets the job reach the network
  (what the network serves isn't an influence);
- the salt of the build, if any (see
  [Forcing and salting](#forcing-and-salting)).

Not influences: timestamps, file owners and permissions other than the
executable bit, your checkout path, your user name, the machine's name,
and a job's [resources](rules/resources.md) (the CPUs, memory and time
limit it declares). Two machines with the same inputs and toolchain
compute the same fingerprints, on any OS. That is what lets one machine
use an artifact another machine built.

## How a build uses the cache

Jolt has two caches:

- the **local cache**, a directory on your machine, which every build
  uses;
- the **shared cache**, a server that a team and CI share over the
  network, which a build uses only when `jolt.workspace` names one.

For every job a build needs, Jolt looks up its fingerprint, first in your
local cache and then, when one is configured, in the shared cache.

- A hit on an artifact you asked for is fetched into `.jolt/out`, the
  directory at the workspace root where Jolt puts the results of the tasks
  you requested. A hit on any other artifact costs nothing; it isn't even
  downloaded unless a job that runs needs it.
- A miss runs the job. When it succeeds, its artifact is stored in the
  local cache.

A build where everything hits runs no command at all, and prints nothing
at the default level.

### The local cache

The local cache is per user and machine (`~/.cache/jolt` on Linux, or
`$XDG_CACHE_HOME/jolt`) and is shared by all your workspaces and
checkouts: a branch you built in one checkout is a hit in another.

It evicts the least recently used artifacts when it grows past its limit
(by default 10% of its file system, at most 100 GiB), and drops corrupt
artifacts. A configuration can run its jobs inside a container image
(`root = task <image>`, see
[Running jobs inside an image](guide/containers.md#running-jobs-inside-an-image)).
The local cache also holds those images, unpacked. They count toward the
limit and are evicted the same way, except while a job runs in one.

### Staging directories

Each job that runs has a staging directory in the local cache's `jobs/`
(a worker's in `worker/jobs/`): the directory where its sandbox, inputs
and outputs are set up. The job removes it when it ends.

A build that is killed (`kill -9`, the out-of-memory killer, a CI job's
time limit) can't remove its staging directories. Jolt cleans them up
later, like this:

- Every job holds a lock on its staging directory, which the system
  releases when the process ends, however it ends.
- Opening the local cache, which every `jolt` command and worker does,
  removes the staging directories that no process holds. So does making
  room in the cache.
- The staging directories of jobs running in other builds are held, so
  they stay.

### How the cache notices a changed file

A cached file must still have the content it was stored with. Hashing
every file each time it is used would be slow, so Jolt does this instead:

1. Each file's content hash is checked once, when it is stored. A file
   from the shared cache is also checked as it arrives.
2. The result is recorded with the file's inode number, size, modification
   time and change time.
3. Whenever the file is read again, staged into a job or copied to
   `.jolt/out`, only those four are compared. The file is hashed again
   only if one of them changed.

Staging an unchanged 40,000-file toolchain therefore reads none of its
files.

Any write to a file changes its times, so a file changed in place, by a
job or anyone else, is found the next time it is read, and the artifact is
removed with a warning naming its fingerprint. What isn't found is a
change that leaves all four as recorded, such as silent corruption of the
disk itself; `jolt clean` removes the cache's artifacts if you suspect
that.

### Files in `.jolt/out`

The files of the local cache's artifacts have no write permission. A
requested artifact's files aren't copied into `.jolt/out` where they don't
have to be. Jolt places each file in the first of these ways that works:

1. On a file system that can clone files (Btrfs, XFS), the file is a clone
   that shares the cache file's blocks until either is written.
2. Otherwise, if `.jolt/out` and the local cache are on the same file
   system, the file is a hard link to the cache's own file, read-only like
   it.
3. Otherwise it is a copy.

A large program in `.jolt/out` then costs no time or space to place.

A hard-linked file is the cache's file: if you give it write permission
and change it, the next build finds the artifact corrupt, warns, and
builds or fetches it again. Copy a file out of `.jolt/out` before you edit
it.

### What Jolt remembers about toolchains

To identify a toolchain, Jolt runs its drivers (the programs you call to
compile, such as `gcc`) and asks them about themselves. It keeps what it
learns, so that a build starts without running them again:

- for a C/C++ toolchain: its version, search directories, `as`, `ld` and
  `ar`, and runtime files;
- for a go toolchain: its `GOROOT` and version;
- for a rust toolchain: its version, host and sysroot. The exception is a
  `rustc` or `cargo` that is rustup's proxy, which picks the toolchain by
  rustup's settings: that one is discovered on every build.

What Jolt kept is checked before each build against the drivers, the
programs they run, the directories they search and the environment
variables they read, PATH included. Any change discovers the toolchain
again.

`jolt build --probe-toolchains` discovers every toolchain again
regardless, and evaluates the Nix shell the workspace names again (see
[Building in a Nix shell](remote-builds.md#building-in-a-nix-shell)).

### Symbolic links in artifacts

An artifact holds files and **symbolic links**. A link is stored by its
path and target string, with no content. A tree such as a root file system
with hundreds of links to one program therefore holds one copy of it, and
a link counts zero bytes toward the cache's limit.

- **Links stay links.** They are recreated as links wherever the artifact
  goes: in the local and shared caches, in `.jolt/out`, and in the sandbox
  of a job that reads it.
- **A changed target rebuilds the readers.** A job that reads an artifact
  depends on the fingerprint of the job that wrote it, so changing only a
  link's target rebuilds the jobs that read the artifact.
- **A named artifact may name just a link.** A task can publish several
  artifacts under names, such as `headers` or `bin`; these are its
  [named artifacts](language/artifacts.md). For example, `rule.cmake`'s
  `bin` artifact names `install/bin/protoc`, a link to `protoc-3.21.12.0`.
  Wherever such a link is placed by name, as a tool's program, a
  dependency's file or in `.jolt/out`, what it names in the same job's
  artifact is placed beside it too, with every link of a chain.
- **Windows.** A worker on Windows may not be allowed to create links.
  There a link is placed as a copy of what it names. Fingerprints stay the
  same on every OS.
- **Absolute targets.** Unpacking an archive (`http.extract`) or an image
  (`oci.extract`) rewrites a link's absolute target as the relative target
  that names the same path in the unpacked tree, so `bin/sh ->
  /bin/busybox` is kept as `bin/sh -> busybox`. An absolute link that a
  job writes fails the job. See [Writing rules](rules/writing-rules.md)
  for what a link's target may be.
- **Uploads are checked.** The shared cache's server checks every link of
  an upload: it must have a path and a target and nothing else, a path
  that no other file, link or directory of the upload has, and a target
  that names a file or directory of the same artifact. One bad link
  refuses the whole upload.

### Empty directories in artifacts

An artifact also keeps its **empty directories**, so that a root file
system keeps the `tmp/`, `proc/` or empty `usr/lib/` that programs expect,
and a link may name an empty directory.

- **What is stored.** An empty directory below a declared output
  directory, or a declared output directory that is empty itself, is
  stored by its path alone, with no content, and counts zero bytes toward
  the cache's limit. `${out}` itself never is. A directory that holds
  anything isn't stored on its own: it exists because of what it holds.
- **Unpacking keeps them.** Unpacking an archive (`http.extract`) or an
  image (`oci.extract`) keeps their empty directories in `tree/` or
  `rootfs/`.
- **They go where the artifact goes.** Empty directories are created in
  the local and shared caches, in `.jolt/out` and in the sandbox of a job
  that reads the artifact. A reader sees them by their paths, so adding or
  removing one rebuilds it.
- **Uploads are checked.** The shared cache's server checks every empty
  directory of an upload: a path and nothing else, a path no other entry
  has, and nothing of the upload below it. One bad entry refuses the whole
  upload.

### The shared cache

The **shared cache**, named in `jolt.workspace`, lets a team and CI share
artifacts: a hit there is downloaded into your local cache, and a client
whose token may write uploads the artifact of every job it runs. (The
**client** is the `jolt` you run; a **token** is the credential it
presents to the server.) If the shared cache is unreachable, a build only
loses speed. See [The shared cache](shared-cache.md).

## The workspace index

A fingerprint needs the content hash of every workspace file a job reads.
Those hashes come from the **workspace index**, which spares a build from
reading every file again.

When a build starts, Jolt walks the workspace to find your recipes. The
same walk lists every file, symbolic link and directory of the directories
it walks. It doesn't walk hidden or excluded directories, nor nested
workspaces you don't include; the files of included workspaces, local or
remote, are in the index. Then:

- a file whose size and modification time are those it had when it was
  last hashed keeps its hash;
- every other file is hashed again, in parallel;
- files that no longer exist leave the index.

### Editing during a build

The index is a snapshot, taken once at the start of a build: every
fingerprint of the build uses it. If you edit a file the build reads while
it runs, the job that reads it fails with an error naming the file and
saying it changed during the build, and stores no artifact. This way no
result is cached under a fingerprint of content it wasn't built from. The
next build indexes the new content.

### Where the index is kept

Each checkout or worktree has its own index, in the local cache:
`~/.cache/jolt/indexes/<hash of the workspace root's path>`, a binary
file that a build rewrites only when something changed. The workspace
itself holds none.

The same file keeps the hashes of files outside the workspace that
fingerprints read, such as the toolchain's programs, host programs and
system libraries, by absolute path, so that they are hashed again only
when their size or modification time changes.

Two special cases:

- A file modified less than 2 seconds before it was hashed is hashed again
  by the next build, as a change in the same tick of the clock wouldn't
  show in its time.
- A damaged or truncated index file is ignored and rebuilt: the first
  build after it hashes every file once.

`jolt inspect` reads the index but never writes it.

### How much CPU hashing takes

Jolt limits the CPUs its jobs use, with a limit for the machine and one
for the build (`jolt build -j <n>`). Hashing takes CPUs of both limits,
one per hashing thread, but never waits for them: it always hashes on at
least one thread, and adds one for each CPU that is free. Walking the tree
takes none.

`jolt build -vv` prints each file the build hashed and a summary line,
such as `index: 104211 entries, 3 hashed on at most 3 threads, in
0.31 s`.

## What rebuilds, and why

A job's influences include the fingerprints of the jobs it reads from. So
when a job's fingerprint changes, the fingerprints of the jobs that read
its artifact change too, and they run again; every other job keeps its
fingerprint and hits. A change ripples exactly as far as it matters:

- Change a `.cpp` file: its compile reruns, then the archive or link that
  uses the object. Other compiles hit.
- Change a define in a [file block](language/file-blocks.md), which sets
  values for some of a task's source files only: only the compiles of the
  matching files rerun.
- Change a configuration attribute: only tasks that
  [read it](language/switch.md#reads-decide-what-rebuilds) rebuild.
- Change a value of a [preset](language/presets.md), a named group of
  values that tasks apply: only the jobs whose rules read it.
- Upgrade the compiler: every compile and link rebuilds; a download
  doesn't.
- Change a job's `resources`: nothing rebuilds.

### Headers

A compile is fingerprinted by the headers it **actually read**, not by
every header it could have read. Otherwise, changing any header of a
library would recompile every source file that could see it.

Jolt can't know which headers a compile reads before the compile has run,
so it works like this:

1. A compile's **candidate headers** are the headers the task lists in
   `cxx.headers` and those in the `headers` artifacts of its dependencies:
   every header it is allowed to read.
2. Jolt computes a **base fingerprint** with the candidates' paths only,
   not their contents.
3. After the compile has run, Jolt records which candidates the compiler
   reported reading, with their content hashes. This is an **include
   record**, stored under the base fingerprint.
4. The next build computes the same base fingerprint and finds the include
   record whose headers still have the same contents. From it, it computes
   the compile's fingerprint, and looks that up.

So:

- Changing a header that a compile didn't include doesn't rerun it.
- Changing one it did include reruns it.
- Adding, removing or renaming a candidate header changes the base
  fingerprint, so every compile of the task is looked up afresh. This
  also catches a new header that shadows another one.

Headers in the toolchain's default include directories and sysroot are
covered by the toolchain's identity instead. This is also why every header
your code includes from the workspace must be listed in `cxx.headers` (or
exported by a dependency): a job runs in a
[sandbox](rules/sandbox.md), where it can read only what it declares, so
an unlisted header can't be read.

Any job of your own rules can work the same way: declare the files it may
read as `candidates` and have its command name the ones it read in a
`depfile` ([Candidates and depfile](rules/writing-rules.md#candidates-and-depfile)).

## Kept evaluations

Before a build can look anything up, each task is evaluated: its recipe
and rules are run to find its jobs. In a large workspace that takes time
even when nothing changed, so Jolt keeps what an evaluation gave in the
local cache, with a record of what it read:

- the task's recipe file;
- the files of the rules, presets and host programs it uses;
- its parameters and configuration;
- the files its globs matched, and the files it read;
- the [checks](guide/checks.md) it read, such as
  `cc.has_header("sys/epoll.h")`, each with its answer;
- what each task it requires gives it.

The next build uses the kept evaluation while all of that is the same; for
a check, that means while its job's fingerprint is the recorded one, so a
changed toolchain evaluates the tasks that asked it something. It
evaluates only the tasks where something changed, and those above them if
what they get changed too. A task whose jobs create jobs is evaluated in
every build.

`jolt inspect`, `jolt list` and the editor always evaluate: they change
nothing in the local cache.

You can check or bypass kept evaluations:

- `jolt build --evaluate app` evaluates every task again and keeps the new
  evaluations. The build is the same either way: use it to rule kept
  evaluations out.
- `jolt build -vv app` says for each task whether its kept evaluation is
  used, and if not, what changed.
- With `JOLT_CHECK_KEPT=1` in the environment, every task whose kept
  evaluation could be used is evaluated too, and the command fails if the
  two differ, naming the task and the difference. If it ever does, that is
  a fault in Jolt: please report it.

Kept evaluations are only used by the build of Jolt that wrote them, stay
on your machine, count in the local cache's size, and go with
`jolt clean`. Up to 4 are kept for a task, for the branches you switch
between.

### Kept fingerprints

A compile's fingerprint depends on the headers it read, which Jolt finds
by matching the compile's include records against the content of its
candidate headers. A build keeps the fingerprint that gave in the local
cache, under a key made of everything the compile can depend on: its
command, its source, its toolchain, and one hash of all its candidate
headers and their contents. While that key is the same, the next build
takes the kept fingerprint and reads no include record. Change a source
and only its compile is looked up the long way; change a header and so is
every compile that could include it, with the result the include records
give.

`jolt build -vv` shows `kept fingerprint <fingerprint>: hit` for a compile
that used one. With `JOLT_CHECK_KEPT=1`, each kept fingerprint is also
computed from the include records, and the build fails if the two differ,
naming the job and both. Kept fingerprints stay on your machine, are never
sent to workers or the shared cache, and go with `jolt clean`.

#### A task's kept fingerprints

A key for each compile still means work for each compile, and a big
workspace has tens of thousands of them. So a build also keeps the
fingerprints of all the jobs of a task together, once it has found every
one of them, with a record of what finding them read on your machine:

- which kept evaluation the jobs came from,
- the content of each source and other input file,
- one hash for each compile's candidate headers,
- the toolchain and the system libraries,
- the environment variables the task passes to its jobs, and `--salt`,
- the fingerprints of the jobs of other tasks whose outputs its jobs read,
  such as the library an executable links.

The next build compares that record with the workspace and the machine
when it reaches the task. If nothing differs, and the local cache still
has the artifact of every job, each job gets its kept fingerprint and is a
hit, without being looked up. If anything differs, the jobs are looked up
one by one, as described above, and a new record is kept at the end of the
build. Either way the fingerprints, and so the build's result, are the
same: the record only says when computing them again would give the same
answer.

Two things keep that comparison short in a workspace with many tasks.

The candidate headers are the long part of a record: a compile of a
program may have thousands of them, from every library it depends on, and
making the hash means going through each one. So when a build has made
those hashes for a record and found them the same, it also notes which
directories of the workspace hold the headers, and what the workspace
index said of each directory then. The index has one digest for each
directory, which changes when any file below the directory changes. In
the next build, if those directories still have the same digests, no
header changed, and the build doesn't go through the headers again. Edit
a file in one of the directories, and the tasks whose headers are there
have their headers hashed again, once; the other tasks don't. A header
that another task's job generates isn't in the workspace but in that
job's artifact, so the build also notes what the artifact held, and
checks that the local cache's artifact still holds the same files.

A task that uses its record doesn't prepare its jobs for running either.
Preparing a job means working out what it reads, where each file goes in
its sandbox and what its command is, and none of that is needed for a job
that is a hit. If the local cache turns out to have lost or damaged the
artifact of one of the jobs, the task's jobs are prepared then, and that
job runs.

Neither changes a fingerprint or what a build prints. With
`JOLT_CHECK_KEPT=1` the headers are hashed anyway, and the build fails if
a hash isn't the one in the record.

A task whose jobs read another task's output uses its kept fingerprints
only if that other task uses its own in the same build: an executable's
record is used when its libraries' records are. Change one source of a
library, and the library and everything that links it are looked up job by
job, while the tasks that don't depend on it use their records.

Only a task whose jobs are all C++ compiles, archives and links has such a
record for now, and not one that is in an included workspace, builds for
an image, uses a host program or a tool, or has a system library found
with pkg-config. A build with `--force`, `--evaluate` or `--remote` uses
none. Up to 4 records are kept for a task, like kept evaluations.

A task that never has a record, such as the task that builds your
toolchain or one that generates a header, doesn't stop the tasks that read
its output from using theirs. Their check looks its jobs up, which a job
that needed their output would do anyway, and compares the fingerprints
with the ones in the record. Change an input of the generator, and the
tasks that read what it generates are looked up job by job.

`jolt build -vv` says for each such task whether its kept fingerprints are
used, and if not, the first thing that differs:

```console
$ jolt build -vv app
kept: lib@linux-amd64-gcc: its kept fingerprints are used
kept: app@linux-amd64-gcc: its kept fingerprints aren't used because the file app/main.cpp changed
...
```

With `JOLT_CHECK_KEPT=1`, a task whose record would be used is looked up
job by job anyway, and the build fails if a job's kept fingerprint isn't
the one its lookup gives, naming the job and both.

## Forcing and salting

Sometimes you want a job to run even though the cache holds its result,
for example because you suspect a cached artifact. There are two ways:

- `jolt build --force app` (`-f`) runs every job of the requested task
  instances again, whatever the cache holds. Their dependencies aren't
  forced, and the forced results are kept locally but never shared.
- `jolt build --salt <text>` (`-s`) mixes the text into every fingerprint
  of the build, dependencies and tools included. Builds with the same salt
  share artifacts; builds with different salts, or none, never do. Use it
  to quarantine a build, for example to rule out a bad cache entry or to
  check that a build is reproducible from scratch.

These are the only ways to bypass cache hits.

## Debugging a rebuild

When a job ran and you expected a hit, one of its influences changed. To
find out which, compare the influences before and after.

`jolt inspect -vv <request>` shows, for each job of a task instance, its
fingerprint, whether the local cache holds it, and every influence as it
is fingerprinted. (A request is what you give `jolt build`: a task name,
optionally with parameters and a configuration.) Save the output before
and after a change and compare them:

```console
$ jolt inspect -vv greet > before.txt
$ # ... change something ...
$ jolt inspect -vv greet > after.txt
$ diff before.txt after.txt
```

An excerpt, for the compile of one source file of the task `greet`:

```text
Jobs
  greet@linux-amd64-gcc cxx.compile src/greet.cpp.o
      fingerprint  df196171...29501a7 (in the local cache)
      inputs       greet/src/greet.cpp, greet/include/greet/greet.h
      outputs      src/greet.cpp.o
      command      ${toolchain.cxx} -x c++ -std=c++20 -Og -g -Wall -Wextra -Igreet/include ...
      influences
        format version  1
        kind            cxx.compile
        task            greet
        target          linux/amd64
        toolchain       eda7476d...85f3e7b8
        input           greet/src/greet.cpp 12305931...6d61c1cd
        candidate       greet/include/greet/greet.h
        argument        ...
        output          src/greet.cpp.o
        base            3b51848c...1d6e28d3
        read            greet/include/greet/greet.h d5b30190...efe3a0e8c6
```

Reading it from the top:

- The first line names the job: its task instance (`greet` in the
  configuration `linux-amd64-gcc`), its kind (`cxx.compile`) and its
  output.
- `fingerprint` is the job's fingerprint, and whether the local cache
  holds an artifact under it.
- `inputs`, `outputs` and `command` describe the job. The command keeps
  its placeholders, such as `${toolchain.cxx}`, as the fingerprint does.
- `influences` lists what the fingerprint is computed from, one line each,
  as the [list above](#fingerprints) describes: the format version, the
  job's kind, the task, the target, the toolchain's identity, each input
  with its content hash, each argument of the command and each output.
- `candidate`, `base` and `read` are the compile's
  [headers](#headers): each candidate header by its path, the base
  fingerprint computed from those paths, and each header the compile read,
  with its content hash.

A line that differs between `before.txt` and `after.txt` is the influence
that changed. A different hash on an `input` or `read` line means that
file's content changed; a different `toolchain` line means the compiler
did.

When the command line itself isn't what you expected, `jolt inspect
<request>` (without `-vv`) shows, under each rule, every param's value
and where it came from: the task, a preset, a class or component, a base
task, a use block, a rule that provided it, or the param's default, with
file and line. It also lists the per-file values of the sources that
`file` blocks change. `jolt inspect rule.<name>` shows a rule's params
and their defaults, and `jolt inspect preset.<name>` a preset's values.
[How values reach rules](language/data-flow.md) explains those sources.

`jolt inspect` never runs a job and never changes the cache. With
`--salt <text>` it shows the fingerprints that a salted build would
compute, and `--json` prints the same information as one JSON document.

`jolt build -vv` prints, for each lookup, the fingerprint and whether it
hit, and for a compile the include record that matched, or that a kept
fingerprint was used in place of matching one; the build's
`.jolt/log/<id>/jolt.log` always holds that level of detail.

## Removing results

`jolt clean` removes results, in two forms:

- `jolt clean <request>` removes the artifacts and include records of the
  requested task instances from the local cache, and their directories in
  `.jolt/out`; their dependencies stay.
- `jolt clean` alone removes `.jolt/out`, `.jolt/log`, `.jolt/compdb` and
  the whole local cache, including the unpacked images that jobs run in.
  All your workspaces share the local cache, so it first prints the
  cache's size and directory and asks (`--yes` skips the question).

Artifacts that a running build holds, and images that a running job uses,
are never removed. Either form also removes the staging directories that
killed builds left, and counts them in the space it says it freed.
