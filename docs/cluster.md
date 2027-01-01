# Setting up a cluster

A **build cluster** lets `jolt build --remote` run a build's jobs on other
machines, and lets everyone share the results. It has three parts:

- the **scheduler**, which takes the jobs of builds and assigns them to
  workers;
- the **shared cache**, which stores artifacts, the outputs of jobs, for
  every build to reuse;
- **workers**, the processes that run the jobs, one on each machine you
  want to build on.

Developers' and CI machines are the cluster's **clients**: they run
`jolt build`.

Every connection in a cluster uses TLS, and every machine presents a
token, so a cluster needs a certificate authority (CA), server
certificates and tokens. `jolt cluster` sets all of that up with no
certificate or token work by hand: one Linux machine runs the scheduler
and the shared cache in one process, and every other machine joins it with
a **join string** it reads from standard input.

This page is for the person who sets the cluster up. To run the servers
yourself instead, with your own CA and tokens, or to run a shared cache
without a scheduler, see
[Setting up a cluster by hand](cluster-by-hand/index.md). On Kubernetes,
see [Jolt's image and Helm chart](deploy.md).

The steps are:

1. On the server, run `jolt cluster init`. It prints a join string for
   each role.
2. On each worker machine, run `jolt cluster join` with the worker join
   string.
3. On each developer's and CI machine, run `jolt cluster join` with the
   developer or ci join string.
4. Build with `jolt build --remote`.

Every machine needs the `jolt` binary, and must be able to reach the
server on the scheduler's and the shared cache's ports. Use the same Jolt
version on the workers and the clients: different versions aren't
supported together.

## On the server

```sh
jolt cluster init
```

`init` does three things:

1. It creates the cluster in its directory (see
   [Where the cluster is kept](#where-the-cluster-is-kept)): a CA, a server certificate, the servers' configuration and
   token stores (see [What the directory holds](#what-the-directory-holds)).
2. It prints one join string per role.
3. It serves: it runs the scheduler and the shared cache until you stop
   it.

The join strings must name an address at which the other machines reach
this one. `init` picks the machine's address to advertise when it has
exactly one that isn't loopback or link-local; otherwise it lists them and
asks for `--advertise-addr`. The scheduler listens on port 9091 and the
shared cache on 9090 (`--scheduler-port`, `--cache-port`).

```text
developer:
jolt_join_AQAU...
ci:
jolt_join_AQEU...
worker:
jolt_join_AQIU...
inspect:
jolt_join_AQMU...
A machine joins with jolt cluster join, which reads the join string of its role from standard input.
```

Each join string is on the line after its role's name. The role decides
what a machine that joins with it may do:

| Role | For | May |
| --- | --- | --- |
| `developer` | developers' machines | submit builds, read the shared cache |
| `ci` | CI machines | submit builds, read and write the shared cache |
| `worker` | worker machines | register a worker, read and write the shared cache |
| `inspect` | an operator's machine | list the cluster with `jolt cluster ls`, nothing else |

A join string is a credential: anyone who has one can enroll a machine with
its role. Keep it as you would keep a token. Jolt prints it nowhere but
here and in `jolt cluster join-string`, and never logs it.

### Where the cluster is kept

You don't need to be root to run a cluster: its ports are above 1024, and
its servers need nothing of the machine but a directory to keep their files
in. Without `--dir`, that directory depends on who runs the command:

| User | Directory |
| --- | --- |
| root, and a user who can write it or create it, such as a service account that owns `/var/lib/jolt` | `/var/lib/jolt/cluster` |
| any other user | `~/.local/state/jolt/cluster` (`$XDG_STATE_HOME/jolt/cluster` if that variable is set) |

`init` prints the directory it used. Every other command that works on the
cluster, such as `jolt cluster serve` and `jolt cluster tokens`, chooses the
directory the same way, so run them as the user that ran `init`. With
`--dir`, give the same `--dir` to each of them.

The shared cache is in that directory too, and by default grows to at most
80% of its file system: if your home directory is small, choose a directory
on a larger disk with `--dir`.

### Restarting

After a restart, start the same cluster with:

```sh
jolt cluster serve
```

`serve` runs the scheduler and the shared cache of the cluster the
directory holds (`--dir` for another directory), with the CA, tokens and
join strings it had.

### Changing the address or a port

`init` on a directory that already holds a cluster refuses, and says to use
`serve`, unless `--advertise-addr` names a new address or `--scheduler-port`
or `--cache-port` a new port. Then it changes the cluster:

- A new address gets a new server certificate, with a new key, from the
  same CA.
- A new port is written to `scheduler.conf` or `cache.conf`.
- Any combination is allowed, and an option not given keeps the cluster's
  value.
- Everything else is kept, the CA, the tokens, the join secrets and the
  shared cache's storage included.

`init` then prints the join strings with the new urls and serves. Machines
that joined before join again with `--force` to point at the new address
or port.

### Logs and stopping

Both commands are Linux only (exit code 2 elsewhere). They log what the
scheduler and the shared cache log, each line prefixed with `scheduler:`,
`cache:` or `cluster:`, and once both listen:

```text
cluster: 2026-12-13T10:00:00Z ready at 10.0.0.5: the scheduler on port 9091, the shared cache on port 9090
```

When you see this line, machines can join.

The first SIGTERM or SIGINT (Ctrl-C) stops both servers gracefully, the
second at once; the process exits with 0, or 1 if a second signal was
needed. With systemd, run `jolt cluster serve` as a service with
`KillSignal=SIGTERM`.

A regular user can do that with a service of their own, which needs no
root. Stop the `jolt cluster init` that set the cluster up, as it holds the
ports, and write `~/.config/systemd/user/jolt-cluster.service`, with the
path of your `jolt` (`command -v jolt`; `%h` is your home directory):

```ini
[Unit]
Description=Jolt build cluster

[Service]
ExecStart=%h/.local/bin/jolt cluster serve
KillSignal=SIGTERM
Restart=on-failure

[Install]
WantedBy=default.target
```

Then start it, now and at every boot:

```sh
systemctl --user daemon-reload
systemctl --user enable --now jolt-cluster
loginctl enable-linger             # keep it running while you aren't logged in
journalctl --user -u jolt-cluster  # its log
```

Without `enable-linger`, systemd stops a user's services when the user's
last session ends, and the cluster with them.

### What the directory holds

| File | What it is |
| --- | --- |
| `ca.pem`, `ca.key` | The cluster's CA: ECDSA P-256, valid 10 years. The key never leaves the directory. |
| `server.pem`, `server.key` | The servers' certificate (with the CA after it), for the advertise address and the host name, valid 1 year. |
| `scheduler.conf`, `cache.conf` | The servers' configuration, as `jolt scheduler` and `jolt cache serve` read it. |
| `scheduler.tokens`, `cache.tokens` | The token stores: every enrolled token is in both, with the same id. |
| `cache/` | The shared cache's storage. |
| `join-secret-developer`, `join-secret-ci`, `join-secret-worker`, `join-secret-inspect` | The secret of each role's join string. A cluster made before the inspect role gets `join-secret-inspect` on its next `init` or `serve`. |
| `advertise-addr` | The address the join strings name. |

The directory and every key, secret and token store are readable only by
their user.

The certificates start 1 hour before they are made, so that a machine
whose clock is a little behind accepts them.

You don't renew the server certificate yourself. It is renewed from the
CA, for the same names and with a new key, when fewer than 30 days of it
remain; both servers then reload the new certificate and key together
without a restart, and machines that joined notice nothing.

## Joining a machine

A machine joins by running `jolt cluster join` with the join string of its
role on standard input. Put the join string in a file that only you can
read, or pipe it in. The join string is never accepted as an argument.

### A developer's, CI or operator's machine

On a developer's or a CI machine, or an operator's that only inspects the
cluster, with the join string of its role:

```sh
jolt cluster join < developer.join
```

This does the following:

1. It connects to the scheduler the join string names.
2. Before it sends anything, it checks that the server's certificate chain
   ends at the CA the join string names (by its SHA-256) and is for the
   url's host. The operating system's CA certificates play no part: the
   join string alone says which server to trust.
3. It enrolls: the cluster creates a token for this machine, valid on both
   servers.
4. Jolt writes the token to the token file (as `jolt login` does), the
   cluster's CA certificate to `ca.pem` beside it, and `ca`, `cache` and
   `scheduler` to your
   [`client.conf`](reference/workspace.md#clientconf-your-own-cluster),
   keeping its other settings.

`client.conf` is your own configuration file, `~/.config/jolt/client.conf`.
What it sets applies to every workspace you build, so `jolt build --remote`
then uses the cluster, in any checkout, without a change to any
`jolt.workspace`. See [Remote builds](remote-builds.md) for what such a
build does.

### A worker machine

On a worker machine:

```sh
jolt cluster join < worker.join
```

It first checks that the sandbox can be set up, as `jolt worker` does, and
enrolls nothing if it can't (see
[Starting it](cluster-by-hand/workers.md#starting-it) for what the sandbox needs). It
writes `worker.conf`, with `ca.pem` and `token` beside it, and starts the
worker. Later starts, by the same user, use `jolt worker`.

`worker.conf` is `/etc/jolt/worker.conf` for root and for a user who can
write that directory. For any other user it is
`~/.config/jolt/worker/worker.conf`, a directory apart from your
`client.conf` and token, so that one machine can be both your developer
machine and a worker. `--config` names another file, which `jolt worker`
then needs too.

A worker runs jobs with the toolchains installed on its machine.
[Running workers](cluster-by-hand/workers.md) explains which toolchains it
offers and what else its machine needs.

### Names, and joining again

`--name` sets the machine's name in the cluster's lists (its host name by
default). A machine that already has a token file, a `client.conf` that
names a cache or a scheduler, or a `worker.conf` keeps it: `join` refuses
before it connects, unless `--force` is given.

## Managing the cluster

On the server:

```sh
jolt cluster tokens               # the enrolled tokens: id, role, machine, created, last use
jolt cluster revoke t-4           # refused on both servers from the next request
jolt cluster join-string worker   # print a role's join string again
jolt cluster join-string worker --rotate   # a new one; the old one stops working
```

- `tokens` shows which machines have joined. Each machine has a token of
  its own, so you can remove one machine without affecting the others.
- `revoke` takes a token's id from that list. Use it when a machine is
  retired or its token may have leaked.
- `join-string` prints a role's join string again, for example to add
  another worker.
- `join-string --rotate` replaces a join string that may have leaked.
  Rotating doesn't affect the machines that joined with the old one: their
  tokens stay valid.

Each of these commands takes `--dir`. The tokens of `jolt token` and those
enrolled with `jolt cluster join` live side by side; `jolt cluster revoke`
revokes only enrolled ones.

### Listing the running cluster

On a machine joined with the inspect join string:

```sh
jolt cluster ls                   # the servers, workers and clients of the running cluster
```

`jolt cluster ls` reaches the scheduler as `jolt build --remote` does: at
the scheduler url of your `client.conf`, verified against its `ca`, with
your token (`JOLT_TOKEN` or the token file). It shows:

- each server's address and state (with the shared cache's used size and
  limit);
- each worker's id, machine, token, platform, CPUs, running jobs and
  connection;
- each client's machine, token, role and open builds.

Only an inspect token may list the cluster; any other is refused, naming
its role. An inspect token may do nothing else: the scheduler refuses its
builds and worker registrations, and the shared cache every call. It comes
only from the inspect join string; `jolt token create` and `import` refuse
`--role inspect`.

When the scheduler can't be reached, `ls` names its url and says the
cluster isn't running or can't be reached; a scheduler started with
`jolt scheduler` rather than `jolt cluster serve` has no listing.

### The enrollment log

The scheduler logs every enrollment with the token's id, role, machine and
the peer's address, and every refused one with the reason, never a join
string, join secret or token.

## The join string

You don't need this section to use a cluster. It documents the format, for
those who want to know what a join string carries.

A join string is `jolt_join_` followed by unpadded base64url of:

| Bytes | Field |
| --- | --- |
| 1 | format version: 1 |
| 1 | role: 0 developer, 1 ci, 2 worker, 3 inspect |
| varint + n | the scheduler's url, `https://<host>:<port>` |
| varint + n | the shared cache's url |
| 32 | SHA-256 of the cluster's CA certificate (DER) |
| 32 | the role's join secret |

The lengths are unsigned LEB128 varints. A string that isn't of this form
is refused before anything is contacted, without repeating it.

So a join string names the cluster's servers, pins its CA, and carries the
secret that proves the machine may enroll with the role. It isn't a token:
`jolt cluster join` trades it for a token of the machine's own.
