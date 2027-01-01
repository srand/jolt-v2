# Running workers

A **worker** is a `jolt worker` process on a machine that runs the jobs of
[remote builds](../remote-builds.md) (`jolt build --remote`). This page is
for the person who operates those machines. Starting workers is the fifth
step of [Setting up a cluster by hand](index.md#the-steps); what the page
says about toolchains, devices, secrets and Nix holds for the workers of
every cluster, also of one made with `jolt cluster init`.

A build cluster has three parts: a **scheduler**, which hands out jobs;
the **shared cache**, a server that holds the inputs and outputs of jobs;
and the workers. Each worker:

1. registers with the scheduler, and says which toolchains (compilers and
   the like) it has;
2. takes the jobs the scheduler assigns it;
3. fetches their inputs from the shared cache;
4. runs them in the [sandbox](../rules/sandbox.md), the confinement in which
   a job sees only the files it declares;
5. uploads their artifacts, the outputs of the jobs, back to the shared
   cache.

A worker never parses recipes: it gets each job fully described. It
computes the job's fingerprint (the hash of everything that influences the
job's result, see [Caching and fingerprints](../caching.md)) again from what
it fetched, and refuses to run a job whose fingerprint differs from the
client's, naming what differs. A worker therefore can't silently build
something other than what the client asked for.

## What you need

- A running shared cache (`jolt cache serve`) and scheduler
  (`jolt scheduler`); see [Running the shared cache](shared-cache.md) and
  [Running the scheduler](scheduler.md).
- On each worker machine, the `jolt` binary, of the same Jolt version as
  the clients: workers and clients of different Jolt versions aren't
  supported together.
- The toolchains the builds use, installed on the machine, and the same on
  every worker (see [Starting it](#starting-it) for why).
- On Linux, unprivileged user namespaces, which the sandbox is made of
  (see [What the machine needs](../rules/sandbox.md#what-the-machine-needs)).

[`jolt cluster join`](../cluster.md#joining-a-machine) does the next two
steps, the token and the configuration, for you when the cluster was set
up with `jolt cluster init`.

## A worker token

A worker authenticates to both servers with a token of the role `worker`,
which may register workers on the scheduler and read and write the shared
cache. Each server has a token store of its own, so create the token on
one and import the same token into the other. Then the worker uses one
token for both. [Tokens](index.md#tokens) explains roles and token
stores. Give each worker a token of its own, so that you can revoke one
worker's without stopping the others.

On the scheduler's host:

```sh
jolt token create --role worker --config /etc/jolt/scheduler.conf > worker.token
```

On the shared cache's host (the same host in this example):

```sh
jolt token import --role worker --config /etc/jolt/cache.conf < worker.token
```

`--config` names the configuration file of the server whose token store
the command changes.

Copy `worker.token` to the worker's machine, readable only by the user that
runs the worker (`chmod 600`): a token file others can read is refused.

## The configuration

The worker reads `/etc/jolt/worker.conf`, or, if you aren't root and have
one, your own `~/.config/jolt/worker/worker.conf`:

```text
worker {
  scheduler  = "https://sched.example:9091"
  cache      = "https://cache.example:9090"
  ca         = "/etc/jolt/ca.pem"        # if your servers' certificates come from your own CA
  token_file = "/etc/jolt/worker.token"
  cache_dir  = "/var/cache/jolt"
  cpus       = 16
}
```

- `scheduler` and `cache` are the urls of the two servers. Both must be
  `https://`.
- `ca` is a PEM file with the CA that issued the servers' certificates,
  trusted besides the operating system's. Leave it out when the
  certificates come from a public CA.
- `token_file` is the token file from the step above.
- `cache_dir` is the worker's local cache: the directory where it keeps
  the artifacts it fetched and built, and where its jobs run.
- `cpus` is the most CPUs its jobs use together; the default is the
  machine's logical CPUs.

Every setting is listed under
[`jolt worker`](../reference/cli.md#jolt-worker); any of them can also be
given on the command line, such as `jolt worker --cache-dir /scratch/jolt`.

Clients find the same scheduler and shared cache in `jolt.workspace`, or
each developer's own
[`client.conf`](../reference/workspace.md#clientconf-your-own-cluster), which
points every checkout at a cluster, such as a test cluster, without editing
any workspace:

```text
ca = "certs/jolt-test-ca.pem"                  # relative to ~/.config/jolt
cache     { url = "https://cache.example:9090" }
scheduler { url = "https://sched.example:9091" }
```

## Starting it

```sh
jolt worker
```

### The sandbox check

It first checks that it can set up the sandbox, by trying what the sandbox
does in a short-lived process. On a machine with user namespaces disabled
it stops, without registering, and says which step failed and how to enable
them.

On Ubuntu 23.10 and newer, AppArmor allows user namespaces only to
programs whose profile says so. Install Jolt's AppArmor profile,
`packaging/apparmor/jolt` in Jolt's sources, for the worker's `jolt` once,
with the path in it changed to the binary's real path (`readlink -f`):

```sh
sed "s|^profile [^ ]*|profile $(readlink -f "$(command -v jolt)")|" packaging/apparmor/jolt > jolt
sudo install -m 644 jolt /etc/apparmor.d/jolt
sudo apparmor_parser -r /etc/apparmor.d/jolt
```

The first line writes a copy of the profile with your binary's path in it,
the second installs it, and the third loads it. See
[What the machine needs](../rules/sandbox.md#what-the-machine-needs).

### The toolchains it offers

Once the sandbox works, the worker prints
the toolchains it offers, for example:

```text
toolchain gcc 13.2.0 /usr/bin/gcc
toolchain gcc 14.1.0 /usr/bin/gcc-14
toolchain clang 18.1.8 /usr/bin/clang with clang-tidy /usr/bin/clang-tidy
toolchain go 1.23.4 /usr/local/go/bin/go
toolchain rust 1.83.0 /usr/bin/rustc
toolchain python 3.12.4 /usr/bin/python3
toolchain perl 5.38.2 /usr/bin/perl
```

Each line is one toolchain: its kind, its version and the path of its
driver, the program that is run to use it.

The worker detects, on its `PATH`:

- each gcc and g++ pair and clang and clang++ pair (also with a version
  suffix, as `gcc-14`);
- the `go`;
- `rustc` with `cargo`;
- the `python3` and the `perl`.

It identifies each one as a client does: a go toolchain by its `GOROOT`, a
rust toolchain by its sysroot, a python or perl toolchain by its
interpreter (see [Go](../guide/go.md), [Rust](../guide/rust.md),
[Python](../guide/python.md) and [Perl](../guide/perl.md)). The **identity** of
a toolchain covers its version and its files, so two machines report the
same identity only when the toolchain is the same on both.

The worker registers as the machine's host name, or the `id` you set, with
the kind, version, path and identity of each toolchain.

### Why the workers' toolchains should be identical

The identities decide which worker gets which job:

- Builds whose configurations name a toolchain (C/C++, go, rust, python or
  perl) get the identity of that kind that most workers report. (A
  configuration is a named target in `jolt.workspace`, such as
  `linux-amd64-gcc`.)
- A build's jobs go only to workers that report every identity they use.
  A job that runs a python toolchain's interpreter, such as `python.venv`
  or `pytest.test`, needs its identity, and so does a job that uses perl.
  A go job with cgo, or a rust job that links with the configuration's
  C/C++ toolchain, needs both.

A worker whose toolchain differs from the majority's, even by a patch
release, reports another identity and gets none of those jobs. So keep the
toolchains of your workers identical; workers and clients of different
Jolt versions aren't supported together.

### clang-tidy

For each gcc and clang toolchain, the worker also looks for the clang-tidy
that `rule.cxx.tidy` runs: the `clang-tidy` in the directory of the C
driver, and failing that the one on its `PATH`. It prints it after the
toolchain (`with clang-tidy ...`, as above) and reports its identity with
the toolchain.

A build's `cxx.tidy` jobs get the clang-tidy identity that most of the
workers with the build's toolchain identity report, and go only to those
workers; a worker without a clang-tidy still gets the build's compiles.
Before each such job the worker checks that its clang-tidy hasn't changed,
as it checks its toolchains.

### Offering only some toolchains

To offer only some toolchains, list them in `worker.conf`; the list
replaces detection. Each entry names a kind and a driver. A rust
toolchain's driver is its `rustc`, with `cargo` beside it (or else on
`PATH`); a python toolchain's is its `python3`, a perl toolchain's its
`perl`:

```text
worker {
  ...
  toolchain {
    kind   = "gcc"
    driver = "/opt/gcc-14/bin/gcc"
  }
  toolchain {
    kind   = "go"
    driver = "/usr/local/go/bin/go"
  }
  toolchain {
    kind   = "rust"
    driver = "/opt/rust/bin/rustc"
  }
  toolchain {
    kind   = "python"
    driver = "/usr/bin/python3"
  }
}
```

### When a toolchain changes

If a toolchain changes while the worker runs, for example after a package
upgrade, the worker notices it before its next job that uses it,
registers again with the new identity, and hands the job back to the
scheduler.

## Devices, KVM and secrets

A rule can grant its jobs a
[capability](../rules/writing-rules.md#capabilities): something beyond what
the sandbox normally allows, such as a device or a secret. Jobs whose
rules use `caps.kvm`, `caps.emulation`, `caps.device.<name>` or
`caps.secret.<name>` run only on workers that offer them. A worker offers:

- `kvm` when `/dev/kvm` exists and its user can read and write it;
- `emulation` when `/proc/sys/fs/binfmt_misc` has an enabled registration
  (an emulator such as qemu-user);
- the devices and secrets you give it:

```text
worker {
  ...
  devices {
    board1 = "/dev/ttyUSB0"
  }
  secrets_dir = "/etc/jolt/secrets"   # chmod 700; each secret a file, chmod 600
}
```

Here the worker offers the device `board1`, which is the machine's
`/dev/ttyUSB0`, to jobs whose rule uses `caps.device.board1`, and one
secret for each file of `/etc/jolt/secrets`, named after the file.

A Windows worker offers no devices: a `devices` block in its `worker.conf`
is an error naming the file and its line, and the worker doesn't start.

A secret can also come from the worker's environment, as
`JOLT_SECRET_<NAME>`. The worker tells the scheduler the names of its
devices and secrets when it registers, never a secret's value.

The worker looks again with each heartbeat, the message it sends the
scheduler at a regular interval. When `/dev/kvm` appears or becomes
unusable, or you add a secret to the secrets directory or remove one, it
registers again with the new list, without reconnecting. The jobs it is
running carry on, and the scheduler places new jobs by the new list. If a
file in the secrets directory can be read by others, the worker logs it
and keeps offering what it offered until you fix it.

### Credentials for private servers

Some jobs download from servers that need a login, such as a private npm
registry. A worker that fetches from private servers has a `credentials`
block in its `worker` block, of the same form as
[client.conf's](../guide/downloads.md#private-servers). Each entry maps a
host to a kind of credential and the name of a secret, which the worker
finds like any other secret:

```text
worker {
  ...
  credentials {
    "npm.example.com" {
      kind   = "bearer"
      secret = "npm_token"
    }
  }
}
```

It offers `credential.<host>` for each entry whose secret it has, never
the value, and is given only the download jobs whose hosts it offers. An
entry that can't be read stops the worker with an error naming the file,
the line and the entry.

## Stopping it

Send SIGTERM (or press Ctrl-C) once: the worker takes no new jobs, lets
the ones it is running finish and upload their artifacts, deregisters and
exits with 0. Nobody's build fails. This is the way to stop a worker for
maintenance.

Send it a second time to stop at once: its running jobs are killed,
publish nothing and go back to the scheduler to run elsewhere, and the
worker exits with 1.

## When the scheduler goes away

A worker that loses its connection keeps running its jobs and reconnects
after 1, 4, 10, 15, 20, 25, 35 and then every 40 seconds, and reports their
results once it is back. A scheduler that restarts forgets every worker;
workers register again on their own. You don't have to restart workers
after restarting the scheduler.

A worker whose Jolt uses another fingerprint format version than the
scheduler is refused and exits with an error naming both versions.

## What a job finds on the worker

A job's sandbox holds the files the job declares, but some of what a job
uses is installed on the machine that runs it. On a worker, that is the
worker's machine, so it must have what the workspaces' jobs use.

**Host programs.** A [host program](../rules/tools-and-hosts.md#host-programs)
is a program installed on the machine that a workspace's rules run, such
as `python3`. A host program of your workspace is found on the worker's
`PATH`. Its definition may list `dirs`, directories that jobs using the
program may also read. They are evaluated on the client's machine, and
resolved on the worker beside the program the worker found: each must exist on the worker
too, or the job fails naming the directory and the worker. Jolt's own host
programs (`cmake`, `ninja`, `make`, `meson`) use Jolt's definitions.

**System libraries.** A
[system library](../guide/system-libraries.md#libraries-described-by-pkg-config)
described by a pkg-config module is resolved on the worker by Jolt's
pkg-config, from the worker's `PKG_CONFIG_PATH` and its toolchain's
directories. Its version, flags and files must be those the client's
machine found, or the job fails with a fingerprint mismatch that names
them.

**Nix.** For a job of a build that exports a Nix environment, the worker
uses the environment's `PATH` and `PKG_CONFIG_PATH` instead of its own
(see [Nix](#nix) below).

**Network.** A job whose rule grants it the
[network capability](../rules/writing-rules.md#capabilities) runs like any
other job, with the worker's network: it resolves host names with the
worker's `/etc/resolv.conf` and trusts the worker's certificates. Give
workers the network access such jobs need.

## Nix

A workspace can take its compiler, programs and libraries from a Nix shell
instead of from what is installed on each machine
([Building in a Nix shell](../remote-builds.md#building-in-a-nix-shell)
explains this, and the Nix words used here). Its builds have a *Nix
environment*: the shell's variables and the store paths they need. For
such builds, a worker doesn't need the toolchain installed, but it needs
Nix.

A worker with a store at `/nix/store` and `nix-store` on its `PATH` has Nix,
and takes the jobs of builds whose `jolt.workspace` names a Nix shell. The
first time it gets a job of such an environment, it realises the store
paths of the environment's closure that its store doesn't hold, with
`nix-store --realise`, and logs a line such as:

```text
worker w1 prepared the Nix environment 3f2a…: realised 12 store paths (845201408 bytes) of 214
```

Here the worker `w1` realised 12 of the 214 store paths of the
environment's closure: the ones its store didn't hold.

It doesn't prepare that environment again while it keeps its store paths:
later jobs, of the same build or of later ones, start at once. A worker
without Nix, which includes every Windows worker, never gets such jobs.

### The environment's toolchain

A job whose description says its toolchain is the environment's Nix
toolchain (`nix_toolchain`) comes to a worker with Nix whether or not the
worker offers a toolchain of that identity: the worker finds the
environment's gcc or clang on the environment's `PATH`, identifies it from
the environment, and never uses one of its own. If its identity isn't the
job's, the job fails at staging (while the worker prepares the job), with
an error naming the job, both identities and the environment.

### Settings

Two settings of `worker.conf` are about Nix:

```text
worker {
  ...
  nix_caches     = ["https://nixcache.example"]
  nix_store_size = 50 GiB
}
```

- `nix_caches` are the Nix binary caches it realises store paths from:
  `https://` urls, or `file:///<dir>` for a cache on the worker's own file
  system. They replace the substituters of the machine's Nix
  configuration. Without the setting, the substituters of the Nix
  configuration are used.

  With a multi-user Nix, the daemon accepts them only from a trusted user
  or when they are among its `trusted-substituters`, and their signing
  keys must be among its `trusted-public-keys`: the worker passes the
  caches, not their keys, so list the keys in the Nix configuration
  (`nix.conf`, or `NIX_CONFIG` in the worker's environment).
- `nix_store_size` is the most NAR size of store paths it keeps rooted: by
  default 10% of the file system that holds `/nix/store`, at most 100 GiB.

### What it keeps in the store

Nix's garbage collector deletes store paths that nothing refers to. The
worker keeps the store paths it prepared as garbage-collector roots of its
own, symbolic links in `<cache_dir>/worker/nix-roots`, so that Nix doesn't
collect them.

Over `nix_store_size`, it removes the roots of the least recently used
store paths and has Nix delete those no other root keeps, but never one
that a job staging or running on it needs. It reports what it roots to the
scheduler, which prefers workers that already hold a job's store paths.

### When a store path can't be realised

A worker that can't realise a store path, because its binary caches don't
have it, logs the store path and Nix's error and hands the job back; the
scheduler sends it no more jobs of that environment until it registers
again.

The scheduler limits how many times a job may go back to it to run
elsewhere (`max_returns`, see
[`jolt scheduler`](../reference/cli.md#jolt-scheduler)). A job handed back
for this reason doesn't count toward that limit.

### Store paths only the client's shell has

A store path that no Nix binary cache has, such as a toolchain the
workspace's `shell.nix` builds from source, comes with the build (see
[Building in a Nix shell](../remote-builds.md#building-in-a-nix-shell)). A
worker that prepares an environment takes each store path it lacks from
the first of these that has it:

1. **The shared cache,** if a `ci` build uploaded it there. The worker
   reads the NAR, checks it against the NAR hash and size of the cache's
   record, and imports it with `nix-store --import`. A NAR that doesn't
   match isn't imported, and counts as a store path the worker can't
   realise.
2. **Its Nix binary caches,** as above.
3. **Its derivation,** for a store path that a developer's build sent with
   its derivation: the worker builds it.
    - It first imports each input source of the derivations that its store
      lacks (such as the store path of `src = ./tools`), from the shared
      cache or else from the NAR the client pushed to the object store
      under the build's id, after checking the NAR against its record. One
      that doesn't match isn't imported, and the store path the derivation
      produces counts as one the worker can't realise.
    - It then adds the derivations with `nix-store --import`, after
      realising the other sources they name from its caches.
    - It runs `nix-store --realise` on the derivation, its caches
      substituting the inputs.

    A derivation is built once while the worker keeps the store path
    rooted.

Derivations and input sources too large to go with the job's assignment
below the 16 MiB message limit reach the worker in batches just before it.

The log line then says so, such as `..., imported 2 from the shared cache`
or `..., built 1 from their derivations`.

Importing and building need a single-user Nix, or a user the Nix daemon
trusts (`trusted-users` in `nix.conf`). A worker that `nix store info`
says isn't trusted logs, when it starts:

```text
worker w1: its user isn't among the Nix daemon's trusted-users, so it can only prepare Nix environments whose store paths all come from its Nix configuration's caches
```

It still takes jobs that need a Nix environment; one with a store path it
can't import or build is handed back as described under
[When a store path can't be realised](#when-a-store-path-cant-be-realised).
