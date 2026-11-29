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

Every setting is listed under
[`jolt worker`](reference/cli.md#jolt-worker); any of them can also be
given on the command line, such as `jolt worker --cache-dir /scratch/jolt`.

## Starting it

```sh
jolt worker
```

It first checks that it can set up the sandbox; on a machine with user
namespaces disabled it stops and says how to enable them. It then prints
the toolchains it offers, for example:

```text
toolchain gcc 13.2.0 /usr/bin/gcc
toolchain gcc 14.1.0 /usr/bin/gcc-14
toolchain clang 18.1.8 /usr/bin/clang
```

and registers as the machine's host name, or the `id` you set. Builds whose
configurations name a toolchain get the identity that most workers report,
so keep the toolchains of your workers identical.

To offer only some toolchains, list them; the list replaces detection:

```text
worker {
  ...
  toolchain {
    kind   = "gcc"
    driver = "/opt/gcc-14/bin/gcc"
  }
}
```

If a toolchain changes while the worker runs, for example after a package
upgrade, the worker notices it before its next job, registers again with
the new identity, and hands the job back to the scheduler.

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

## Not yet

Workers don't prepare Nix environments yet (exported Nix shells of remote
builds): such jobs are handed back to the scheduler.

Some jobs don't run on a worker as they do on your machine yet, until the
job description that the client sends can say more:

- A compile that reads a header another job generates, and the edge jobs of
  `rule.cmake` without `cmake.opaque`, fail on the worker: it can't tell
  which job produced the generated files they list.
- A host program of your workspace is found on the worker's `PATH` by name,
  without the `dirs` of its definition. Jolt's own host programs (`cmake`,
  `ninja`, `make`, `meson`) are complete.
- A library's headers that are files of the workspace are seen at their
  workspace paths rather than under `deps/`, so the debug information of
  objects built on a worker names other include directories.
