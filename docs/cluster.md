# Setting up a cluster

`jolt cluster` sets up a build cluster with no certificate or token work
by hand: one Linux machine runs the scheduler and the shared cache in one
process, and every other machine joins it with a **join string** it reads
from standard input. To run the servers yourself, with your own CA and
tokens, see [the shared cache](shared-cache.md), [remote
builds](remote-builds.md) and [running workers](workers.md).

## On the server

```sh
jolt cluster init
```

`init` creates the cluster in `/var/lib/jolt/cluster` (`--dir` for another
directory), prints one join string per role, and then serves. It picks the
machine's address to advertise when it has exactly one that isn't loopback
or link-local; otherwise it lists them and asks for `--advertise-addr`.
The scheduler listens on port 9091 and the shared cache on 9090
(`--scheduler-port`, `--cache-port`).

```text
developer:
jolt_join_AQAU...
ci:
jolt_join_AQEU...
worker:
jolt_join_AQIU...
A machine joins with jolt cluster join, which reads the join string of its role from standard input.
```

A join string is a credential: anyone who has one can enroll a machine with
its role. Keep it as you would keep a token. Jolt prints it nowhere but
here and in `jolt cluster join-string`, and never logs it.

After a restart, start the same cluster with:

```sh
jolt cluster serve
```

`init` on a directory that already holds a cluster refuses, and says to use
`serve`, unless `--advertise-addr` names a new address: then it issues a
new server certificate for that address from the same CA and keeps
everything else, the tokens and join strings included. Machines that
joined at the old address join again with `--force` to point at the new one.

Both commands are Linux only (exit code 2 elsewhere). They log what the
scheduler and the shared cache log, each line prefixed with `scheduler:`,
`cache:` or `cluster:`, and once both listen:

```text
cluster: 2026-12-13T10:00:00Z ready at 10.0.0.5: the scheduler on port 9091, the shared cache on port 9090
```

The first SIGTERM or SIGINT stops both servers gracefully, the second at
once; the process exits with 0, or 1 if a second signal was needed. With
systemd, run `jolt cluster serve` as a service with `KillSignal=SIGTERM`.

### What the directory holds

| File | What it is |
| --- | --- |
| `ca.pem`, `ca.key` | The cluster's CA: ECDSA P-256, valid 10 years. The key never leaves the directory. |
| `server.pem`, `server.key` | The servers' certificate (with the CA after it), for the advertise address and the host name, valid 1 year. |
| `scheduler.conf`, `cache.conf` | The servers' configuration, as `jolt scheduler` and `jolt cache serve` read it. |
| `scheduler.tokens`, `cache.tokens` | The token stores: every enrolled token is in both, with the same id. |
| `cache/` | The shared cache's storage. |
| `join-secret-developer`, `join-secret-ci`, `join-secret-worker` | The secret of each role's join string. |
| `advertise-addr` | The address the join strings name. |
| `serve.secret` | While it serves: the secret `jolt cluster ls` asks with. |

The directory and every key, secret and token store are readable only by
their user. The server certificate is renewed from the CA, with the same
key and names, when fewer than 30 days of it remain; both servers then
reload it without a restart, and machines that joined notice nothing.

## Joining a machine

On a developer's or a CI machine, with the join string of its role:

```sh
jolt cluster join < developer.join
```

It connects to the scheduler the join string names and checks, before it
sends anything, that the server's certificate chain ends at the CA the join
string names (by its SHA-256) and is for the url's host; the operating
system's CA certificates play no part. Then it enrolls: the cluster creates
a token for this machine, valid on both servers, and Jolt writes it to the
token file (as `jolt login` does), the cluster's CA certificate to
`ca.pem` beside it, and `ca`, `cache` and `scheduler` to your
[`client.conf`](reference/workspace.md#clientconf-your-own-cluster),
keeping its other settings. `jolt build --remote` then uses the cluster.
The join string is never accepted as an argument.

On a worker machine:

```sh
jolt cluster join < worker.join
```

It first checks that the sandbox can be set up, as `jolt worker` does, and
enrolls nothing if it can't. It writes `/etc/jolt/worker.conf` (`--config`
for another file), with `ca.pem` and `token` beside it, and starts the
worker. Later starts use `jolt worker`.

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
jolt cluster ls                   # the servers, workers and clients of the running cluster
```

Rotating a join string doesn't affect the machines that joined with the old
one: their tokens stay valid. `jolt cluster ls` shows each server's
address and state (with the shared cache's used size and limit), each
worker's id, machine, token, platform, CPUs, running jobs and connection,
and each client's machine, token, role and open builds. Every command takes
`--dir`. The tokens of `jolt token` and those enrolled with `jolt cluster
join` live side by side; `jolt cluster revoke` revokes only enrolled ones.

The scheduler logs every enrollment with the token's id, role, machine and
the peer's address, and every refused one with the reason, never a join string, join secret or token.

## The join string

A join string is `jolt_join_` followed by unpadded base64url of:

| Bytes | Field |
| --- | --- |
| 1 | format version: 1 |
| 1 | role: 0 developer, 1 ci, 2 worker |
| varint + n | the scheduler's url, `https://<host>:<port>` |
| varint + n | the shared cache's url |
| 32 | SHA-256 of the cluster's CA certificate (DER) |
| 32 | the role's join secret |

The lengths are unsigned LEB128 varints. A string that isn't of this form
is refused before anything is contacted, without repeating it.
