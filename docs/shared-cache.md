# The shared cache

Every build keeps the results of its jobs in a **local cache** on the
machine it runs on, and reuses them instead of running the jobs again (see
[Caching and fingerprints](caching.md)). The **shared cache** is the same
thing for a whole team: a server that holds artifacts, the cached outputs
of jobs, so that developers and CI get each other's artifacts as cache
hits. CI builds a commit once and uploads its artifacts; a developer who
builds the same commit downloads them instead of compiling.

This page is for two readers:

- the person who runs the server: [Running the server](#running-the-server)
  and the tokens;
- everyone who builds with it:
  [Pointing a workspace at it](#pointing-a-workspace-at-it),
  [Giving the client its token](#giving-the-client-its-token) and what a
  build then does.

If you want a scheduler and workers as well, and no certificate or token
work by hand, [`jolt cluster`](cluster.md) sets up the shared cache with
them. The shared cache alone is enough to share artifacts; a
[remote build](remote-builds.md) needs it too.

## How it fits together

The shared cache is one server process, `jolt cache serve`. It is part of
the same `jolt` binary you build with: there is nothing else to install.

- **Clients** are the `jolt` processes that developers and CI run. Each
  reaches the server over TLS 1.3. There is no clear-text port.
- Each client presents a **token**, a secret string the server's operator
  creates. A token has a **role**, which decides what it may do:

  | Role | May | For |
  | --- | --- | --- |
  | `developer` | read artifacts | developers' machines |
  | `ci` | read and add artifacts | CI pipelines |
  | `worker` | read and add artifacts | the [workers](workers.md) of a build cluster |

Only tokens that may write (roles `ci` and `worker`) add artifacts;
developers' tokens (role `developer`) only read, so one developer's
machine can never put a bad artifact in front of everyone.

## Running the server

The server needs a Linux host that the clients can reach, a directory for
its storage, and a TLS certificate with its private key. The certificate
must be valid for the host name clients will use in the server's url. It
can come from a public CA or from your company's own CA; with your own CA,
each workspace names the CA's certificate (see
[Pointing a workspace at it](#pointing-a-workspace-at-it)).

On the server's host, write the configuration in `/etc/jolt/cache.conf`:

```text
cache {
  listen      = ":9090"
  storage     = "/var/lib/jolt/cache"
  certificate = "/etc/jolt/tls/cache.pem"
  key         = "/etc/jolt/tls/cache.key"
}
```

- `listen` is the address and port the server listens on; `:9090` is every
  address of the host, port 9090.
- `storage` is the directory where it keeps the artifacts.
- `certificate` and `key` are the certificate chain and its private key,
  as PEM files.

Then start it:

```sh
jolt cache serve
```

It logs `ready on :9090 with storage /var/lib/jolt/cache` once it serves.
See [`jolt cache serve`](reference/cli.md#jolt-cache-serve) for every
setting, and for `--config`, which names another configuration file.

### How much disk it uses

The cache stays within two limits, and you can set both:

- its size limit, 80% of the file system that holds its storage unless
  `size_limit` says otherwise;
- a minimum of free space on that file system, 10% of it unless `min_free`
  says otherwise, whatever else uses the file system.

Past either, it evicts the least recently used artifacts that no build
holds. (A build **holds** the artifacts it is counting on, so that they
aren't evicted before it has downloaded them.) The server checks before it
stores each upload and at least once a minute.

An upload that would leave less than the minimum free, with nothing left
to evict, is refused as out of space, and the client or worker that sent
it prints a warning; lookups and downloads keep working.

### Creating tokens

Then create a token for each person and CI pipeline, on the same host:

```sh
jolt token create --role ci          # for CI: read and write
jolt token create --role developer   # for a developer: read only
```

Each prints the token once: copy it then, and give it to its user over a
channel you trust, as you would a password. The server keeps its tokens in
a token store beside its storage, which `jolt token` finds through the
server's configuration file; that is why you run it on the server's host.

`jolt token list` shows the tokens' ids and roles, and `jolt token revoke
t-3` revokes the token with the id `t-3`; a revoked token is refused on
its next request. See [`jolt token`](reference/cli.md#jolt-token).

## Pointing a workspace at it

A workspace says which shared cache its builds use in `jolt.workspace`,
the file at the workspace root, so that everyone who checks it out uses
the same one:

```text
workspace {
  ca = "certs/company-ca.pem"
  cache { url = "https://cache.example:9090" }
}
```

- `cache { url = ... }` is the server's address. It must be `https://`.
- `ca` names a PEM file, relative to the workspace root, with the CA that
  issued the server's certificate. Clients trust it in addition to the
  OS's root certificates; it isn't needed if the certificate comes from a
  public CA.

Before a client sends its token, it verifies the server's certificate. A
certificate that doesn't verify is never sent a token.

To use another shared cache, such as a test server, in every checkout
without editing `jolt.workspace`, set `cache` and `ca` in your own
[`client.conf`](reference/workspace.md#clientconf-your-own-cluster),
`~/.config/jolt/client.conf`; they replace the workspace's.
`jolt build -v` names the file each one came from.

## Giving the client its token

The token is a secret, so it isn't written in `jolt.workspace`. Each
client gets it in one of two ways.

A developer stores their token once:

```sh
jolt login        # paste the token; it isn't echoed
```

It goes to `~/.config/jolt/token` (or `$XDG_CONFIG_HOME/jolt/token`), with
mode 0600. A token file that others can read is refused, with a message
saying to run `chmod 600` on it.

CI sets the environment variable `JOLT_TOKEN` instead, from its secret
store. `JOLT_TOKEN` wins over the token file. A token never appears in
Jolt's output, logs, fingerprints or artifacts.

## What a build does with it

Once the workspace names a shared cache and the client has a token,
`jolt build` uses it without any option. (Only `jolt build --local-only`
never connects to it.) What follows is what happens during a build.

### Lookups and downloads

For each job, a lookup checks the local cache first, then the shared
cache. A hit there is downloaded into the local cache, every file checked
against its BLAKE3 hash, and used from there.

While the build counts on a hit, it holds it in the shared cache, so that
it isn't evicted, and renews the hold every 30 s. Holds are released once
the artifact is downloaded, and all of them when the build ends.

### Uploads

- With a `ci` or `worker` token, the artifact of every job the build ran
  is uploaded as soon as the job succeeds, in the background, without
  slowing the jobs that depend on it. Before it exits, the build waits for
  its uploads.
- A failed upload, such as the server being out of space, prints a warning
  naming the job and the reason, and changes neither the build's result
  nor its exit code.
- Artifacts of `jolt build --force`, which runs jobs again whatever the
  cache holds, are never uploaded.
- With a `developer` token, nothing is uploaded: artifacts stay in the
  local cache.

### Session artifacts

Most artifacts are stored under their job's fingerprint and can be reused
by any build. A **session artifact** (`export <name> session` in a rule)
belongs to one build instead: an example is the `junit` report of the test
rules, which describes one run of the tests. The shared cache treats
session artifacts differently:

- It stores them under the build's id, never under a fingerprint, and
  counts them against its size.
- It keeps them for one build only: it drops them when the build releases
  its holds, and at the latest 24 hours after their upload.
- It keeps them in memory only: a restart drops every build's.
- Only a `ci` or `worker` token may upload one.

In a [remote build](remote-builds.md) (`jolt build --remote`), where
workers run the jobs, a worker uploads the part of a session artifact a
job produced once the job ends, whether it succeeded or failed, before it
reports the result. The client downloads it and places it in `.jolt/out`.
A part that can't be uploaded or downloaded is a warning naming the job
and the artifact, and changes no result.

### Nix store paths

This applies only to a remote build (`--remote`) in a workspace that names
a Nix shell; see
[Building in a Nix shell](remote-builds.md#building-in-a-nix-shell) for
what that is.

A `ci` or `worker` token also uploads the shell's *local* store paths,
those no Nix binary cache has, before the build is submitted, for workers
to import. For each one it uploads its NAR (Nix's archive format) as an
object, and a record of its name, NAR hash, size and references.

- The server checks every NAR against its record's NAR hash (`sha256:` in
  Nix's base-32), size and digest, and refuses the whole upload if one
  differs.
- A `developer` token can read the records but not add them.
- Store paths count toward the size limit and are evicted least recently
  used, like artifacts; one is used when a client uploads or finds it, or
  a worker imports it.

### Symbolic links and empty directories

An artifact can hold symbolic links and empty directories besides files
(see [Caching and fingerprints](caching.md#symbolic-links-in-artifacts)).

An upload lists each symbolic link of the artifact with its path and
target, beside its files. The server checks the links as it checks files
and refuses the whole upload if one has an absolute target, leads outside
the artifact or names nothing in it. A download recreates them as links.

Each empty directory of the artifact is listed by its path alone. The
server refuses the whole upload if one has a size, hash, executable flag
or link target, shares its path with another entry, or has another entry
of the upload below it. A download creates them, empty.

## When the shared cache can't be reached

A shared cache only ever costs speed, never a build. It counts as
unreachable when any of these happens:

- a connection or TLS handshake fails;
- a request gets no answer within 10 s (for a download or upload, no data
  for 10 s);
- the server answers with a server error;
- it refuses the token.

Then:

- lookups count as misses, so the jobs run locally;
- nothing is uploaded or held;
- the build prints one warning naming the cache's url, for example
  `warning: the shared cache https://cache.example:9090 is unreachable (...)`,
  or `... refused the token (...)`;
- after 30 s it tries again, and prints
  `the shared cache https://cache.example:9090 is reachable again` if it is.

Without any token (no `JOLT_TOKEN` and no token file), the build prints a
warning that no token is configured and runs without the shared cache.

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
