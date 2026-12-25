# Setting up a cluster by hand

[Setting up a cluster](../cluster.md) shows the short way to a build
cluster: `jolt cluster init` on one machine, `jolt cluster join` on the
others. Those two commands make a certificate authority (CA), a server
certificate and the tokens for you, and run the scheduler and the shared
cache together in one process.

This section shows the other way: you run each part yourself, with your
own certificates and tokens. The parts are the same ones, and so is what a
build does with them:

- the **shared cache**, `jolt cache serve`, which stores artifacts, the
  outputs of jobs, for every build to reuse;
- the **scheduler**, `jolt scheduler`, which takes the jobs of
  `jolt build --remote` builds and assigns them to workers;
- the **workers**, `jolt worker`, which run the jobs, one process on each
  machine you want to build on.

All three are commands of the same `jolt` binary you build with. There is
nothing else to install.

## When to set a cluster up by hand

`jolt cluster` is the right choice for most teams. Set the cluster up by
hand when one of these is true:

- **You want only a shared cache.** A shared cache alone lets developers
  and CI reuse each other's artifacts, with no scheduler and no workers.
  `jolt cluster` always runs both servers.
- **Your certificates come from somewhere else:** your company's CA, or a
  public one. `jolt cluster` makes a CA of its own for its servers.
- **The servers run on different machines,** or under a service manager
  that should start, stop and watch each of them separately. `jolt cluster
  serve` is one process for both.
- **Your tokens come from somewhere else,** such as a secret store that
  hands each CI pipeline its token. `jolt cluster` gives each machine its
  token when it joins.

On Kubernetes, use [Jolt's Helm chart](../deploy.md). It runs these same
three commands, and takes its certificates from cert-manager or from a
secret of yours.

## What you do yourself

This table compares the two ways, part by part. The right column is what
the pages of this section walk through.

| | With `jolt cluster` | By hand |
| --- | --- | --- |
| The CA and the servers' certificate | `init` makes them, and `serve` renews the certificate | You provide them, and replace the certificate before it expires |
| The servers | One process, `jolt cluster serve` | `jolt cache serve` and `jolt scheduler`, on one machine or two |
| Tokens | Each machine gets its own when it joins | You create each with `jolt token create` and import it on the other server |
| A client's settings | `join` writes them to `client.conf` | `jolt.workspace` names the servers, or each user's `client.conf` does |
| A worker's settings | `join` writes `worker.conf` and starts the worker | You write `worker.conf` |
| Listing the cluster | `jolt cluster ls` | Each server's log; a scheduler started with `jolt scheduler` has no listing |

`jolt cluster join` works only with a cluster that `jolt cluster init`
made: the join strings are that cluster's. With servers you started by
hand, every client and worker is set up by hand too, as this section
describes.

## The steps

1. Get a [certificate](#certificates) for each server.
2. Start the shared cache:
   [Running the shared cache](shared-cache.md).
3. Start the scheduler: [Running the scheduler](scheduler.md).
4. Create the [tokens](#tokens) of the workers, the developers and CI, so
   that each is valid on both servers.
5. Start a worker on each machine that should run jobs:
   [Running workers](workers.md).
6. Tell the clients where the servers are, in `jolt.workspace` or in each
   user's `client.conf`, and give each its token. This is the same for
   every cluster; see
   [Pointing a workspace at it](../shared-cache.md#pointing-a-workspace-at-it)
   and [The workspace](../remote-builds.md#the-workspace).

Then `jolt build --remote` builds on the cluster, as
[Remote builds](../remote-builds.md) describes.

For a shared cache alone, do steps 1, 2, 4 and 6, and leave out
everything about the scheduler: a token then needs to be valid on the
shared cache only, and `jolt.workspace` names only a `cache`.

Every machine needs the `jolt` binary, and must reach the servers on
their ports: 9090 for the shared cache and 9091 for the scheduler, unless
you choose others. Use the same Jolt version on the workers and the
clients: different versions aren't supported together.

## Certificates

Every connection in a cluster uses TLS 1.3: a client's and a worker's to
the shared cache and to the scheduler. No server has a clear-text port,
so each server needs a **certificate** and its **private key** before it
starts. The certificate is how a client knows that it talks to your
server, and not to another machine at that address, before it sends its
token.

Each server reads two PEM files, which its configuration names:

- `certificate` is the certificate chain: the server's own certificate
  first, then the certificates of the CAs between it and the root, if
  there are any.
- `key` is the certificate's private key. Keep it readable only by the
  user that runs the server.

The certificate must be valid for the host name that the clients and
workers write in the server's url. For `https://cache.example:9090`, it
must name `cache.example`. When both servers run on one machine under one
host name, one certificate serves both: the scheduler's and the shared
cache's configuration then name the same two files.

The certificate can come from two kinds of CA:

- **A public CA.** Every machine trusts it already, through its operating
  system's root certificates. There is nothing to distribute.
- **Your own CA,** such as your company's. Then every client and worker
  must be told to trust it, with the CA's certificate as a PEM file:
    - a workspace names it with `ca` in `jolt.workspace`, as a file of the
      workspace, so that everyone who checks the workspace out has it;
    - a user names it with `ca` in their own
      [`client.conf`](../reference/workspace.md#clientconf-your-own-cluster);
    - a worker names it with `ca` in its `worker.conf`.

  The CA's certificate is public: it can be committed. Its private key
  never leaves the machine that issues certificates.

**Renewing.** A certificate expires. Replace the two files before it
does; you don't restart anything. Both servers notice that the files
changed and use the new certificate for new connections. If the new
certificate and key don't belong together, as when one file was replaced
before the other, the server logs that and keeps using the last pair that
did.

**Checking.** `jolt cache check` and `jolt scheduler check`, run on the
server's machine, connect to the server and succeed only if it presents
the certificate its configuration names. They exit with 0 or 1, for a
service manager's or a container's health check; see
[`jolt cache check`](../reference/cli.md#jolt-cache-check) and
[`jolt scheduler check`](../reference/cli.md#jolt-scheduler-check).

## Tokens

A **token** is a secret string that a client or a worker presents with
every request, after it has verified the server's certificate. A server
accepts the tokens in its **token store**, a file beside its other state.
The store holds a hash of each token, never the token itself, so a token
can't be read back from it.

Each token has a **role**, which decides what it may do:

| Role | For | On the shared cache | On the scheduler |
| --- | --- | --- | --- |
| `developer` | a developer's machine | read artifacts | submit builds, at priority 0 or lower |
| `ci` | a CI pipeline | read and add artifacts | submit builds, at priority 10 or lower |
| `worker` | a worker | read and add artifacts | register as a worker |

A developer's token can't add artifacts, so one developer's machine can
never put a bad artifact in front of everyone. Jobs of a developer's
remote build still produce shared artifacts: the workers that run them
upload them, with their own tokens.

### One token, two servers

The shared cache and the scheduler each have a token store of their own.
A remote build talks to both servers with one token, and so does a
worker, so each of their tokens must be in both stores. You create the
token on one server and import the same token on the other:

```sh
# On the scheduler's machine: create the token. It is printed once.
jolt token create --role developer --config /etc/jolt/scheduler.conf > dev.token

# On the shared cache's machine: make the same token valid there too.
jolt token import --role developer --config /etc/jolt/cache.conf < dev.token
```

- `create` makes a new token, adds it to the store and prints it once,
  here into the file `dev.token`. Nobody can print it again.
- `import` reads a token and adds it to another store, with the role you
  name. Give it the same role on both servers.
- `--config` names the configuration file of the server whose token store
  the command changes. That is why the commands run on the servers'
  machines. Without `--config`, `jolt token` uses
  `/etc/jolt/scheduler.conf` if that file exists and `/etc/jolt/cache.conf`
  otherwise, so on a machine that runs both servers, name the file each
  time.

Create a token for each developer, each CI pipeline and each worker in
this way, with its role. Then hand each one over on a channel you trust,
as you would a password:

- a developer stores it with `jolt login`, and a CI pipeline gets it in
  the environment variable `JOLT_TOKEN` (see
  [Giving the client its token](../shared-cache.md#giving-the-client-its-token));
- a worker reads it from the file that `token_file` in its `worker.conf`
  names (see [A worker token](workers.md#a-worker-token)).

A token never appears in Jolt's output, logs, fingerprints or artifacts.

### Listing and revoking

```sh
jolt token list --config /etc/jolt/scheduler.conf
jolt token revoke t-3 --config /etc/jolt/scheduler.conf
```

`list` shows each token's id, role, creation time and last use, never the
token. `revoke` takes a token's id from that list; the server refuses the
token from its next request, without a restart.

Each store numbers its own tokens, so the same token can have another id
in the other store. To take a machine's token away, list both stores and
revoke the token in each. Give every person, pipeline and worker a token
of its own: then you can revoke one without affecting the others, and the
servers' logs, which name a token's id with each refused call, say whose
it was.

See [`jolt token`](../reference/cli.md#jolt-token) for every option.
