# Running the shared cache

The **shared cache** is the server that holds artifacts, the cached
outputs of jobs, for a whole team. It is one process, `jolt cache serve`.
This page is for the person who runs it by hand; it is the second step of
[Setting up a cluster by hand](index.md#the-steps). What a build does with
a shared cache, and how a workspace and a client are pointed at one, is
in [The shared cache](../shared-cache.md).

A shared cache is useful on its own: developers and CI then reuse each
other's artifacts, and every build still runs its jobs on its own
machine. A [remote build](../remote-builds.md) needs it too, because
artifacts move between clients and workers only through it.

## What you need

- **A Linux machine** that every client and worker can reach on the
  server's port.
- **A directory for its storage,** on a file system with room for the
  artifacts. How much it uses is up to you; see
  [How much disk it uses](#how-much-disk-it-uses).
- **A TLS certificate and its private key,** valid for the host name that
  clients will write in the server's url; see
  [Certificates](index.md#certificates).

## The configuration

On the server's machine, write the configuration in
`/etc/jolt/cache.conf`:

```text
cache {
  listen      = ":9090"
  storage     = "/var/lib/jolt/cache"
  certificate = "/etc/jolt/tls/cache.pem"
  key         = "/etc/jolt/tls/cache.key"
}
```

- `listen` is the address and port the server listens on; `:9090` is every
  address of the machine, port 9090.
- `storage` is the directory where it keeps the artifacts. The server
  creates it, readable only by its user. Its token store is the file
  `token-store` in it, unless `token_store` names another file.
- `certificate` and `key` are the certificate chain and its private key,
  as PEM files.

A relative path is relative to the configuration file's directory. Every
setting can also be given on the command line, where it overrides the
file's, as `jolt cache serve --listen :9443`. See
[`jolt cache serve`](../reference/cli.md#jolt-cache-serve) for all of
them.

## Starting it

```sh
jolt cache serve
```

`--config <file>` names another configuration file than
`/etc/jolt/cache.conf`. Once the server listens, it logs:

```text
ready on :9090 with storage /var/lib/jolt/cache
```

A setting it doesn't know, a missing certificate or key, or a storage
directory it can't write stops it before it listens.

Its log goes to standard error. It has each published artifact, each
eviction, each refused call (with the method, the status, the token's id
and the peer's address) and each reload of the certificate or the token
store. It never has a token or a key.

## Stopping it, and running it as a service

The first SIGTERM or SIGINT (Ctrl-C) stops the server gracefully: calls in
progress may finish for up to 30 s, and it exits with 0. A second signal
stops it at once, with 1.

Under a service manager, run `jolt cache serve` as the service's command
and let it stop the server with SIGTERM. For its health check, run
[`jolt cache check`](../reference/cli.md#jolt-cache-check) on the same
machine: it exits with 0 when the server answers with the certificate of
its configuration, and with 1 otherwise.

Stopping the server costs builds speed and nothing else: while it is
away, their lookups count as misses and they build locally (see
[When the shared cache can't be reached](../shared-cache.md#when-the-shared-cache-cant-be-reached)).
The artifacts in its storage are there again when it starts. Only
[session artifacts](../shared-cache.md#session-artifacts), which belong
to one running build, are kept in memory and gone after a restart.

## How much disk it uses

The cache stays within two limits, and you can set both in `cache.conf`:

```text
cache {
  ...
  size_limit = 2 TiB
  min_free   = 50 GiB
}
```

- `size_limit` is the most its storage may hold: 80% of the file system
  that holds the storage unless you set it.
- `min_free` is the free space it keeps on that file system, whatever
  else uses the file system: 10% of it unless you set it.

Past either, it evicts the least recently used artifacts that no build
holds. (A build **holds** the artifacts it is counting on, so that they
aren't evicted before it has downloaded them.) The server checks before it
stores each upload and at least once a minute.

An upload that would leave less than the minimum free, with nothing left
to evict, is refused as out of space, and the client or worker that sent
it prints a warning; lookups and downloads keep working.

Nothing needs to be cleaned by hand: an artifact that was evicted is
built again by the next build that needs it, and uploaded again.

## Tokens

The server accepts only requests that carry a token of its token store.
Create one for each person and CI pipeline, on the server's machine:

```sh
jolt token create --role ci          # for CI: read and add artifacts
jolt token create --role developer   # for a developer: read only
```

Each prints the token once: copy it then, and give it to its user over a
channel you trust, as you would a password. `jolt token` finds the token
store through the server's configuration file, which is why you run it on
the server's machine.

`jolt token list` shows the tokens' ids and roles, and
`jolt token revoke t-3` revokes the token with the id `t-3`; a revoked
token is refused on its next request.

In a cluster with a scheduler, each token must also be valid on the
scheduler, and workers need tokens too:
[Tokens](index.md#tokens) explains the roles and how one token is made
valid on both servers.

## Trying it with two workspaces

You can see the shared cache work on one machine before you set it up for
a team. You need:

- a test CA (`ca.pem`) and a server certificate it issued for `localhost`;
- a `cache.conf` in the current directory that names that certificate, its
  key and a storage directory;
- two checkouts of the same workspace, `ws-ci` and `ws-dev`, whose
  `jolt.workspace` names `https://localhost:<port>` as the cache and
  `ca.pem` as the `ca`.

The two checkouts stand for a CI machine and a developer's machine. They
share the server, but each gets a local cache of its own
(`XDG_CACHE_HOME`), as two machines would have: otherwise the second build
would hit the first one's local cache and never ask the server.

```sh
# The server, with its certificate issued by ca.pem for localhost.
jolt cache serve --config cache.conf &

# Tokens.
CI_TOKEN=$(jolt token create --role ci --config cache.conf)
DEV_TOKEN=$(jolt token create --role developer --config cache.conf)

# CI builds and uploads (its own local cache).
cd ws-ci && JOLT_TOKEN=$CI_TOKEN XDG_CACHE_HOME=/tmp/ci-cache jolt build app

# A developer's build of the same sources downloads everything.
cd ../ws-dev && JOLT_TOKEN=$DEV_TOKEN XDG_CACHE_HOME=/tmp/dev-cache jolt build -v app
```

Step by step:

1. `jolt cache serve --config cache.conf` starts the server with the
   configuration in the current directory instead of
   `/etc/jolt/cache.conf`.
2. The two `jolt token create` commands, with the same `--config`, add a
   `ci` token and a `developer` token to that server's token store and
   print them.
3. The first build runs with the `ci` token. Its local cache is empty, so
   every job runs, and each job's artifact is uploaded.
4. The second build runs with the `developer` token and another empty
   local cache. Its sources are the same, so its jobs have the same
   fingerprints, and every lookup hits in the shared cache.

The second build runs no command: every lookup ends in `: hit`.
