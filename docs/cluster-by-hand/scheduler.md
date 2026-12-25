# Running the scheduler

The **scheduler** is the server that a `jolt build --remote` sends its
jobs to. It knows which workers are connected and what each can run, and
assigns every job to a worker that can run it. It is one process,
`jolt scheduler`. This page is for the person who runs it by hand; it is
the third step of [Setting up a cluster by hand](index.md#the-steps).
[Remote builds](../remote-builds.md) describes what a build does with a
scheduler.

The scheduler handles no files. Clients and workers move sources and
artifacts through the [shared cache](shared-cache.md), which is why a
cluster with a scheduler always has one. The scheduler itself only
receives descriptions of jobs and hands them out, so it needs no storage
beyond its token store.

## What you need

- **A Linux machine** that every client and worker can reach on the
  scheduler's port. It can be the machine that runs the shared cache.
- **A running shared cache;** see
  [Running the shared cache](shared-cache.md).
- **A TLS certificate and its private key,** valid for the host name that
  clients and workers will write in the scheduler's url; see
  [Certificates](index.md#certificates). On the shared cache's machine,
  under the same host name, it can be the same certificate.

## The configuration

On the scheduler's machine, write the configuration in
`/etc/jolt/scheduler.conf`:

```text
scheduler {
  listen      = ":9091"
  certificate = "/etc/jolt/tls/sched.pem"
  key         = "/etc/jolt/tls/sched.key"
}
```

- `listen` is the address and port it listens on; `:9091` is every
  address of the machine, port 9091.
- `certificate` and `key` are the certificate chain and its private key,
  as PEM files.

Those are the settings every scheduler needs. Its token store is the file
`/var/lib/jolt/scheduler/token-store`, unless `token_store` names
another. A relative path is relative to the configuration file's
directory, and every setting can also be given on the command line, where
it overrides the file's.

## Starting it

```sh
jolt scheduler
```

`--config <file>` names another configuration file than
`/etc/jolt/scheduler.conf`. Once it listens, it logs a line that ends in
`ready`:

```text
Jolt <version> scheduler listening on :9091: ready
```

A setting it doesn't know, a value of the wrong type, a missing
certificate or key, or an address it can't bind stops it with an error
that names the file and the setting, or the address.

Its log goes to standard error, one line for each event, starting with
the time in UTC. It has the builds, the workers that register and leave,
each refused call (with the token's id, never the token) and each reload
of the certificate. `jolt scheduler -v` also logs every change of a job's
state, which is the way to see where a job went.

## Tokens

The scheduler accepts only calls that carry a token of its token store.
A client's or a worker's token must be valid on the scheduler and on the
shared cache, which has a token store of its own. You create each token
on one server and import it on the other:

```sh
jolt token create --role developer --config /etc/jolt/scheduler.conf > dev.token
jolt token import --role developer --config /etc/jolt/cache.conf < dev.token
```

[Tokens](index.md#tokens) explains the roles, these two commands and how
a token is revoked. On the scheduler, a token's role decides this:

- a `developer` token may submit builds, at priority 0 or lower;
- a `ci` token may submit builds at priorities up to 10, so that CI can go
  first when builds compete for workers;
- a `worker` token may register a worker.

## Settings that decide how it treats builds and workers

The scheduler works without any of these. Each has a default that suits
most clusters; change one when what it describes happens to you.

```text
scheduler {
  ...
  no_worker_wait = 60 s
  max_returns    = 3
  worker_timeout = 60 s
  heartbeat      = 10 s
  retention      = 180 s
}
```

Durations are written as in recipes: `180 s`, `3 min`, `1 h`.

- `no_worker_wait` is how long a job that no registered worker can run
  stays ready before it fails. A job can lack a worker because none is
  connected, or because none has its platform or toolchains. The wait
  gives a worker that is starting, or one that restarts, time to
  register. Raise it if your workers start on demand and take longer than
  a minute.
- `max_returns` is how many times a job may go back to the scheduler to
  run elsewhere, as when the worker that ran it was stopped or lost. The
  next such failure fails the job, with an error that names the job and
  the cause, so that a job that takes down every worker it reaches can't
  go around forever.
- `worker_timeout` is how long a worker may send nothing before the
  scheduler counts it as lost. The jobs it was running go back to be
  assigned to other workers.
- `heartbeat` is the interval at which workers are told to send their
  heartbeat, the message that says a worker is alive and what it offers.
  Keep it well below `worker_timeout`, so that a worker isn't counted as
  lost between two heartbeats.
- `retention` is how long the scheduler keeps a build whose client
  disconnected, so that a client that lost its connection for a moment
  attaches to its build again instead of starting over.

See [`jolt scheduler`](../reference/cli.md#jolt-scheduler) for the
command's options.

## Stopping and restarting it

SIGTERM or SIGINT (Ctrl-C) stops the scheduler at once: it ends every
open call and exits with 0. Under a service manager, run `jolt scheduler`
as the service's command, let it stop the scheduler with SIGTERM, and use
[`jolt scheduler check`](../reference/cli.md#jolt-scheduler-check) as its
health check: it exits with 0 when the scheduler answers with the
certificate of its configuration, and with 1 otherwise.

The scheduler keeps the builds and the workers it knows in memory, so a
restart forgets them. Nothing needs to be done about that by hand:

- **Workers** keep running the jobs they have, reconnect and register
  again on their own (see
  [When the scheduler goes away](workers.md#when-the-scheduler-goes-away)).
- **Builds** in progress notice that the scheduler no longer knows them
  and submit themselves again, with only the jobs that hadn't finished:
  the finished ones are in the shared cache. A client tries an
  unreachable scheduler for about two and a half minutes before its build
  fails (see [Losing the connection](../remote-builds.md#losing-the-connection)).

So a restart for an upgrade or a new configuration costs running builds
some time, and fails none that reach the new scheduler in time.

## What comes next

With both servers running, create the tokens and start the workers:
[Running workers](workers.md). A scheduler without workers accepts
builds, and each of their jobs then waits for `no_worker_wait` and fails,
unless the client's own machine can take it.
