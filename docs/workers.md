# Running workers

Workers run the jobs of remote builds. Each one registers with the
scheduler, says which toolchains it has, takes the jobs the scheduler
assigns it, fetches their inputs from the shared cache, runs them in the
sandbox, and uploads their artifacts back to the shared cache. A worker
never parses recipes: it gets each job fully described, computes the job's
fingerprint again from what it fetched, and refuses to run a job whose
fingerprint differs from the client's, naming what differs.

You need a running scheduler (`jolt scheduler`) and shared cache
(`jolt cache serve`).

## A worker token

On the scheduler's host, create a token with the `worker` role and import
the same token into the shared cache's token store, so that the worker
uses one token for both:

```sh
jolt token create --role worker --config /etc/jolt/scheduler.conf > worker.token
jolt token import --role worker --config /etc/jolt/cache.conf < worker.token
```

Copy `worker.token` to the worker's machine, readable only by the user that
runs the worker (`chmod 600`): a token file others can read is refused.

## The configuration

`/etc/jolt/worker.conf`:

```text
worker {
  scheduler  = "https://sched.example:9091"
  cache      = "https://cache.example:9092"
  ca         = "/etc/jolt/ca.pem"        # if your servers' certificates come from your own CA
  token_file = "/etc/jolt/worker.token"
  cache_dir  = "/var/cache/jolt"
  cpus       = 16
}
```

Clients find the same scheduler and shared cache in `jolt.workspace`, or
each developer's own
[`client.conf`](reference/workspace.md#clientconf-your-own-cluster), which
points every checkout at a cluster, such as a test cluster, without editing
any workspace:

```text
ca = "certs/jolt-test-ca.pem"                  # relative to ~/.config/jolt
cache     { url = "https://cache.example:9092" }
scheduler { url = "https://sched.example:9091" }
```

Every setting is listed under
[`jolt worker`](reference/cli.md#jolt-worker); any of them can also be
given on the command line, such as `jolt worker --cache-dir /scratch/jolt`.

## Starting it

```sh
jolt worker
```

It first checks that it can set up the sandbox, by trying what the sandbox
does in a short-lived process; on a machine with user namespaces disabled
it stops, without registering, and says which step failed and how to enable
them. On Ubuntu 23.10 and newer, AppArmor allows user namespaces only to
programs whose profile says so: install Jolt's AppArmor profile,
`packaging/apparmor/jolt` in Jolt's sources, for the worker's `jolt` once,
with the path in it changed to the binary's real path (`readlink -f`):

```sh
sed "s|^profile [^ ]*|profile $(readlink -f "$(command -v jolt)")|" packaging/apparmor/jolt > jolt
sudo install -m 644 jolt /etc/apparmor.d/jolt
sudo apparmor_parser -r /etc/apparmor.d/jolt
```

See [What the machine needs](rules/sandbox.md#what-the-machine-needs).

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

It detects each gcc and g++ pair and clang and clang++ pair on its `PATH`
(also with a version suffix, as `gcc-14`), the `go` on its `PATH`, and
`rustc` with `cargo` on its `PATH`, the `python3` and the `perl` on its `PATH`, and
identifies each one as a client does: a go toolchain by its `GOROOT`, a
rust toolchain by its sysroot, a python or perl toolchain by its interpreter (see
[Go](guide/go.md), [Rust](guide/rust.md), [Python](guide/python.md) and [Perl](guide/perl.md)). It registers as the
machine's host name, or the `id` you set, with the kind, version, path and
identity of each toolchain. Builds whose configurations name a toolchain,
C/C++, go, rust, python or perl, get the identity of that kind that most
workers report, and their jobs go only to workers that report every
identity they use: a job that runs a python toolchain's interpreter, such
as `python.venv` or `pytest.test`, needs its identity, and so does a job that uses perl; a go job with cgo, or a rust job that links with the configuration's C/C++
toolchain, needs both. So keep the toolchains of your workers identical;
workers and clients of different Jolt versions aren't supported together.

For each gcc and clang toolchain, the worker also looks for the clang-tidy
that `rule.cxx.tidy` runs: the `clang-tidy` in the directory of the C
driver, and failing that the one on its `PATH`. It prints it after the
toolchain (`with clang-tidy ...`, as above) and reports its identity with
the toolchain. A build's `cxx.tidy` jobs get the clang-tidy identity that
most of the workers with the build's toolchain identity report, and go
only to those workers; a worker without a clang-tidy still gets the
build's compiles. Before each such job the worker checks that its
clang-tidy hasn't changed, as it checks its toolchains.

To offer only some toolchains, list them; the list replaces detection. A
rust toolchain's driver is its `rustc`, with `cargo` beside it (or else on
`PATH`); a python toolchain's is its `python3`, a perl toolchain's its `perl`:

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

If a toolchain changes while the worker runs, for example after a package
upgrade, the worker notices it before its next job that uses it,
registers again with the new identity, and hands the job back to the
scheduler.

## Devices, KVM and secrets

Jobs whose rules use `caps.kvm`, `caps.emulation`, `caps.device.<name>` or
`caps.secret.<name>` ([capabilities](rules/writing-rules.md#capabilities))
run only on workers that offer them. A worker offers `kvm` when `/dev/kvm`
exists and its user can read and write it, `emulation` when
`/proc/sys/fs/binfmt_misc` has an enabled registration (an emulator such as
qemu-user), and the devices and secrets you give it:

```text
worker {
  ...
  devices {
    board1 = "/dev/ttyUSB0"
  }
  secrets_dir = "/etc/jolt/secrets"   # chmod 700; each secret a file, chmod 600
}
```

A Windows worker offers no devices: a `devices` block in its `worker.conf`
is an error naming the file and its line, and the worker doesn't start.

A secret can also come from the worker's environment, as
`JOLT_SECRET_<NAME>`. The worker tells the scheduler the names of its
devices and secrets when it registers, never a secret's value.

The worker looks again with each heartbeat. When `/dev/kvm` appears or
becomes unusable, or you add a secret to the secrets directory or remove
one, it registers again with the new list, without reconnecting. The jobs
it is running carry on, and the scheduler places new jobs by the new list.
If a file in the secrets directory can be read by others, the worker logs
it and keeps offering what it offered until you fix it.

A worker that fetches from private servers has a `credentials` block in
its `worker` block, of the same form as
[client.conf's](guide/downloads.md#private-servers), whose secrets it
finds like any other:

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
exits with 0. Nobody's build fails. Send it a second time to stop at once:
its running jobs are killed, publish nothing and go back to the scheduler
to run elsewhere, and the worker exits with 1.

## When the scheduler goes away

A worker that loses its connection keeps running its jobs and reconnects
after 1, 4, 10, 15, 20, 25, 35 and then every 40 seconds, and reports their
results once it is back. A scheduler that restarts forgets every worker;
workers register again on their own. A worker whose Jolt uses another
fingerprint format version than the scheduler is refused and exits with an
error naming both versions.

## What a job finds on the worker

A host program of your workspace is found on the worker's `PATH`, and the
`dirs` of its definition, as your machine evaluated them, are resolved
beside the program the worker found: each must exist on the worker too, or
the job fails naming the directory and the worker. Jolt's own host programs
(`cmake`, `ninja`, `make`, `meson`) use Jolt's definitions.

A system library described by a pkg-config module is resolved on the
worker by Jolt's pkg-config, from the worker's `PKG_CONFIG_PATH` and its
toolchain's directories. Its version, flags and files must be those your
machine found, or the job fails with a fingerprint mismatch that names
them.

For a job of a build that exports a Nix environment, the worker uses the
environment's `PATH` and `PKG_CONFIG_PATH` instead of its own (see below).

A job whose rule grants it the
[network capability](rules/writing-rules.md#capabilities) runs like any
other job, with the worker's network: it resolves host names with the
worker's `/etc/resolv.conf` and trusts the worker's certificates. Give
workers the network access such jobs need.

## Nix

A worker with a store at `/nix/store` and `nix-store` on its `PATH` has Nix,
and takes the jobs of builds whose `jolt.workspace` names a Nix shell (see
[Building in a Nix shell](remote-builds.md#building-in-a-nix-shell)). The
first time it gets a job of such an environment, it realises the store
paths of the environment's closure that its store doesn't hold, with
`nix-store --realise`, and logs a line such as:

```text
worker w1 prepared the Nix environment 3f2a…: realised 12 store paths (845201408 bytes) of 214
```

It doesn't prepare that environment again while it keeps its store paths:
later jobs, of the same build or of later ones, start at once. A worker
without Nix, which includes every Windows worker, never gets such jobs.

A job whose description says its toolchain is the environment's Nix
toolchain (`nix_toolchain`) comes to a worker with Nix whether or not the
worker offers a toolchain of that identity: the worker finds the
environment's gcc or clang on the environment's `PATH`, identifies it from
the environment, and never uses one of its own. If its identity isn't the
job's, the job fails at staging, with an error naming the job, both
identities and the environment.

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
  system. They replace the substituters of the machine's Nix configuration. With a
  multi-user Nix, the daemon accepts them only from a trusted user or when
  they are among its `trusted-substituters`, and their signing keys must be
  among its `trusted-public-keys`: the worker passes the caches, not their
  keys, so list the keys in the Nix configuration (`nix.conf`, or
  `NIX_CONFIG` in the worker's environment). Without the setting, the
  substituters of the Nix configuration are used.
- `nix_store_size` is the most NAR size of store paths it keeps rooted: by
  default 10% of the file system that holds `/nix/store`, at most 100 GiB.

The worker keeps the store paths it prepared as garbage-collector roots of
its own, symbolic links in `<cache_dir>/worker/nix-roots`, so that Nix
doesn't collect them. Over `nix_store_size`, it removes the roots of the
least recently used store paths and has Nix delete those no other root
keeps, but never one that a job staging or running on it needs. It reports
what it roots to the scheduler, which prefers workers that already hold a
job's store paths.

A worker that can't realise a store path, because its binary caches don't
have it, logs the store path and Nix's error and hands the job back; the
scheduler sends it no more jobs of that environment until it registers
again. The job doesn't count as a return to ready.

### Store paths only the client's shell has

A store path that no Nix binary cache has, such as a toolchain the
workspace's `shell.nix` builds from source, comes with the build (see
[Building in a Nix shell](remote-builds.md#building-in-a-nix-shell)). A
worker that prepares an environment takes each store path it lacks:

1. from the shared cache, if a `ci` build uploaded it there: it reads the
   NAR, checks it against the NAR hash and size of the cache's record, and
   imports it with `nix-store --import`. A NAR that doesn't match isn't
   imported, and counts as a store path the worker can't realise;
2. otherwise from its Nix binary caches, as above;
3. otherwise, for a store path that a developer's build sent with its
   derivation, by building it: it first imports each input source of the
   derivations that its store lacks (such as the store path of
   `src = ./tools`), from the shared cache or else from the NAR the
   client pushed to the object store under the build's id, after checking
   the NAR against its record; one that doesn't match isn't imported, and
   the store path the derivation produces counts as one the worker can't
   realise. It then adds the derivations with `nix-store --import`, after
   realising the other sources they name from its caches, and runs
   `nix-store --realise` on the derivation, its caches substituting the
   inputs. A derivation is built once while the worker keeps the store
   path rooted.

Derivations and input sources too large to go with the job's assignment
below the 16 MiB message limit reach the worker in batches just before it.

The log line then says so, such as `..., imported 2 from the shared cache`
or `..., built 1 from their derivations`. Importing and building need a
single-user Nix, or a user the Nix daemon trusts (`trusted-users` in
`nix.conf`). A worker that `nix store info` says isn't trusted logs, when it
starts:

```text
worker w1: its user isn't among the Nix daemon's trusted-users, so it can only prepare Nix environments whose store paths all come from its Nix configuration's caches
```

It still takes jobs that need a Nix environment; one with a store path it
can't import or build is handed back as above.
