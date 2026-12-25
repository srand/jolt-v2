# Downloads

This page shows how a build gets files from outside the workspace: a
release tarball from a web server, a git repository, and either of them
from a server that needs a password. Use it when your project depends on
third-party sources that you don't want to copy into your repository.

The reason there are rules for this is that jobs have no network. Each
command of a build runs in a [sandbox](../rules/sandbox.md), which among
other things gives it no network access, so that a build can't depend on
what a server happens to return that day. A build therefore can't fetch
sources while it compiles (unless a rule grants its jobs the
[network capability](../rules/writing-rules.md#capabilities)). Instead,
Jolt itself downloads, in a job of its own, and only content that the
recipe pins by a hash:

- a file is pinned by its SHA-256;
- a git repository is pinned by a full commit id.

Because the pin says exactly what the content is, a download is cached
like anything else a build produces: it is fetched once, and later builds
work without the network.

The page builds on [tasks and `requires`](../language/tasks.md) and on
[named artifacts](../language/artifacts.md), the outputs a task publishes
for the tasks that require it.

## Downloading a file

To use a release tarball or any other file from the web, download it
with `rule.http.get` (or `rule.http.post`):

```jolt
task protobuf_src {
  use rule.http.get
  http.url    = "https://github.com/protocolbuffers/protobuf/releases/download/v21.12/protobuf-cpp-3.21.12.tar.gz"
  http.sha256 = "4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460"
  http.strip  = 1
}
```

- `use rule.http.get` makes this a task that downloads one file.
- `http.url` is the file's URL. `http.` is the prefix by which a task's
  body sets the params of the http rules.
- `http.sha256` is the SHA-256 the file must have. You compute it once,
  for example with `sha256sum` on a copy you trust.
- `http.strip = 1` drops the first directory of each path in the
  archive.

`jolt build protobuf_src` runs one job of the kind `http`. It sends a GET
request, checks the SHA-256 of the response, and unpacks the archive into
the directory `tree/` of the task's `download` artifact, whose field
`dir` names that directory. The tarball has everything below a directory
`protobuf-3.21.12/`. With `http.strip = 1` that leading part of each
entry is dropped, so `tree/CMakeLists.txt` is the project's top-level
file.

The unpacked tree keeps what the archive has, with these rules for
links:

- The archive's empty directories stay, empty, and its symbolic links
  stay links.
- A link with an absolute target is first rewritten as the relative
  target that names the same path counted from `tree/`:
  `bin/sh -> /bin/busybox` becomes `bin/sh -> busybox`, and
  `lib -> /usr/lib` becomes `lib -> usr/lib`.
- Every link's target must then name a file or directory of the tree. A
  link that leads outside the tree (such as `../../etc/passwd`, or
  `/../etc/passwd`, which climbs above `tree/`) or names nothing in it
  fails the job.
- Hard links become copies of what they name.

The download is cached like any artifact. Its
[fingerprint](../caching.md), the hash of everything that influences the
job's result, covers the request (url, headers, body, ...) and the
SHA-256, but not the [configuration](configurations.md), the named
target a task is built for. So one download serves every configuration,
and later builds send no request at all.

Example: `examples/downloads` in the Jolt repository downloads, patches and builds zlib, and checks out a git repository.

## Building a downloaded tree

A download by itself builds nothing. Another task requires it and reads
the unpacked tree, with
[`<task>.download.dir`](../language/artifacts.md#reading-one-dependency-in-a-task-taskartifactfield):

```jolt
task protobuf {
  use rule.cmake
  requires       = [protobuf_src]
  cmake.srcdir   = protobuf_src.download.dir
  cmake.options  = ["protobuf_BUILD_TESTS=OFF", "protobuf_WITH_ZLIB=OFF"]
  cmake.libs     = ["protobuf"]
  cmake.programs = ["protoc"]
}
```

- `use rule.cmake` builds a project with its own CMake build
  ([CMake projects](cmake.md)).
- `requires = [protobuf_src]` makes the download a dependency of this
  task.
- `cmake.srcdir = protobuf_src.download.dir` reads the field `dir` of
  the artifact `download` of the task `protobuf_src`: the unpacked tree.
  It is the source directory CMake configures.
- `cmake.libs` and `cmake.programs` name the libraries and programs of
  the CMake build that this task offers to others.

The configure job starts once the download has succeeded and configures
the staged tree. C/C++ tasks that require `protobuf` compile against its
installed headers and link `libprotobuf.a`; rules can run its `protoc` as
a tool.

The `download` artifact isn't transitive: only tasks that require
`protobuf_src` directly see it. A task that requires `protobuf` gets
protobuf's headers and library, not its sources. A rule reads the
artifact as `deps.download.dir`.

## Patching a downloaded tree

Third-party sources sometimes need a fix or an adaptation before they
build. Keep patch files in the workspace and apply them with
`rule.patch`. It copies a directory, here the download's, and applies
the patches to the copy in the order listed. Jolt applies them itself,
so no `patch` program is needed and every machine gets the same result:

```jolt
task zlib.patched {
  requires = [zlib_src]
  use rule.patch {
    dir     = zlib_src.download.dir
    patches = ["patches/0001-fix.patch", "patches/0002-add.patch"]
  }
}
```

Here the rule's params are set in a use block, the `{ ... }` after the
`use` line, by their short names ([How values reach rules](../language/data-flow.md)).
`dir` is the directory to patch, the tree that the task `zlib_src`
downloaded, and `patches` lists the patch files, relative to the recipe's
directory.

The patched copy is the `dir` of the task's `patched` artifact. Build it
as you would the download, with
`cmake.srcdir = zlib.patched.patched.dir`: the task `zlib.patched`, its
artifact `patched`, the field `dir`. The download itself stays unchanged.

A patch file is what `git diff`, `git format-patch` or `diff -u` writes:
changed lines, new and deleted files, renames and the executable flag.
`patch.strip` (default 1) drops the `a/` and `b/` of git's file names;
set it as you would `patch -p`.

### When a patch doesn't apply cleanly

A hunk must match the file exactly. Two things can happen when the
downloaded sources have changed since the patch was written:

- If the file has only moved the lines, the hunk applies at the nearest
  place it matches, and the build prints a note naming the patch, the
  hunk and the offset, so that you can refresh the patch.
- A hunk that matches nowhere fails the job. There is no fuzzy matching.

Binary patches also fail the job, as do file names that would leave the
copy (absolute, with `..`, or through a symbolic link that leads out).

Changing a patch, its order or the downloaded sources patches again;
anything else reuses the cached result. See
[rule.patch](../reference/builtin-rules.md#rulepatch).

### Download, patch and build in one task

The examples so far use one task per step, connected with `requires`.
One task can also do all three steps. Each rule then hands its tree to
the next as a [result](../language/data-flow.md#provides-one-rule-feeds-the-next):
a use line assigned to a name, whose fields the later use lines of the
task read. `rule.http.get` provides `dir`, the downloaded tree, and
`rule.patch` provides `dir`, the patched one:

```jolt
task zlib {
  src = use rule.http.get {
    url    = "https://zlib.net/zlib-1.3.1.tar.gz"
    sha256 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
    strip  = 1
  }
  p = use rule.patch {
    dir     = src.dir
    patches = ["patches/0001-fix.patch"]
  }
  use rule.cmake {
    srcdir = p.dir
    libs   = ["z"]
  }
}
```

`src.dir` is the tree the download unpacked, and `p.dir` the patched
copy. Each job waits for the one that writes its tree: the patch for the
download, the CMake build for the patch.

Use separate tasks when several tasks need the same download or the
unpatched sources; use one task when the download only serves this
build.

## A file kept as it is

Not every download is an archive to unpack: a license text, a firmware
blob or a data file is used as it is. With `http.extract = false` the
file isn't unpacked. The artifact's `dir` is `file/` and its `file` is
`file/<filename>`:

```jolt
task license {
  use rule.http.get
  http.url     = "https://files.example/LICENSE"
  http.sha256  = "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"
  http.extract = false
}
```

A task that requires `license` reads the file as `license.download.file`.

With `http.extract = true` (the default), the file name decides how it is
unpacked. Jolt unpacks it itself, without any host program such as `tar`
on the machine:

| Extension | Unpacked as |
| --- | --- |
| `.tar` | a tar archive, into `tree/` |
| `.tar.gz`, `.tgz` | a gzip-compressed tar archive |
| `.tar.xz`, `.txz` | an xz-compressed tar archive |
| `.tar.bz2`, `.tbz2`, `.tbz` | a bzip2-compressed tar archive |
| `.tar.zst`, `.tzst` | a zstd-compressed tar archive |
| `.tar.lz4` | an lz4-compressed tar archive (LZ4 frames) |
| `.zip` | a zip archive |
| `.gz`, `.xz`, `.bz2`, `.zst`, `.lz4` | a single compressed file, decompressed to `tree/<name without the extension>` |

- The longest matching extension decides: `a.tar.gz` is a compressed tar
  archive, not a single file.
- A single file is decompressed as it is, so `http.strip` doesn't apply
  to it.
- Any other name is an error that lists these extensions and says to set
  `http.extract = false`.
- A file that isn't in the format of its extension (a gzip file named
  `lib.tar.xz`) fails the job, naming the format.
- The file's name is the last segment of the URL's path, without its
  query. When that isn't its name, as for a URL that ends in
  `/download?id=42`, `http.filename` names the file.

## POST requests

Some servers hand out a file only in answer to a POST request, with a
body that says what is wanted. `rule.http.post` sends a POST with
`http.body` and `http.headers`, and otherwise works as `rule.http.get`:

```jolt
task report {
  use rule.http.post
  http.url     = "https://files.example/report.zip"
  http.headers = { "Accept" = "application/zip" }
  http.body    = "{\"week\": 47}"
  http.sha256  = "0000000000000000000000000000000000000000000000000000000000000000"
}
```

The response is pinned by its SHA-256 like any download, so this is for
servers that answer the same request with the same bytes.

The request may be sent on any machine that runs the job, more than once
(retries), or not at all (a cache hit), so don't use POST for anything
that should happen exactly once on the server.

## What is checked

Jolt checks a download at two times. Errors of the first kind show up
at once, before anything is built.

When the recipe is evaluated, before any job runs:

- `http.url` and `http.sha256` must be set; the URL must be an absolute
  `http://` or `https://` URL and the hash 64 lower-case hex characters;
- a credential header (`Authorization`, `Proxy-Authorization`, `Cookie`,
  in any letter case), and a URL with a user name or password
  (`https://user:password@host/...`), are errors that never show the
  value: recipes give no credentials, each machine's configuration does
  ([private servers](#private-servers));
- `http.strip` must not be negative, and only works with extraction;
- `http.filename` must be a plain file name.

When the job runs:

- The SHA-256 of the response body must match, for `http://` and
  `https://` alike: the hash, not the transport, guarantees the content. A
  mismatch fails the job, naming the expected and the actual hash.
- A status other than 2xx fails the job, naming it; 401 and 403 also
  name the host and the credential sent, or say to add one. Up to 10 redirects
  are followed (with `http.redirect = error`, a redirect fails the job).
- Connection and TLS failures, 60 s without data, and statuses 429 and
  5xx are retried up to 3 times, after 1, 4 and 10 s.
- Unpacking keeps only each entry's owner execute bit. An entry that would
  land outside `tree/` (an absolute path, a `..` part, a link leading out),
  a device or FIFO entry, or an archive that can't be read fails the job.

A failed download publishes nothing.

## Where the request is sent from

An `http` job is unlike a compile: it runs no command and no sandbox,
because Jolt performs the request itself. It and the `git` job
([below](#git-repositories)) are the only kinds of job that reach the
network, and an `http` job reaches only its URL and that URL's redirects.

It runs where the task's jobs run. For a local build that is your
machine; for a [remote build](../remote-builds.md), a worker of the
cluster. That machine needs outbound access to the URL.

It doesn't count toward the CPU limit, and is shown like other jobs, by
its file name:

```text
succeeded protobuf_src@linux-amd64-gcc http protobuf-cpp-3.21.12.tar.gz (3.1 s)
```

### Proxies

The job uses the proxies named in the environment of the client (the
`jolt` process you run), or of the worker that runs it:

- `HTTP_PROXY` for `http://` URLs;
- `HTTPS_PROXY` for `https://` URLs, tunnelled with `CONNECT`, with TLS
  end to end;
- `NO_PROXY` for the hosts that are reached directly.

These variables aren't part of the fingerprint: a download through
another proxy is the same download. Their lower-case forms
(`https_proxy`, ...) count too, and win when both are set.

A proxy is a URL or `host[:port]` (`http://` is then assumed). Its user
and password, if it has them (`http://user:password@proxy:3128`), are
sent to the proxy as a Basic `Proxy-Authorization` header.

`NO_PROXY` is a comma-separated list. An entry is:

- `example.com`: that host and its subdomains;
- `.example.com`: only the subdomains;
- an address, or a network (`10.0.0.0/8`);
- any of them with a `:port`;
- `*` for all hosts.

`localhost` and loopback addresses are never proxied.

## Git repositories

Sources that live in git, with submodules, come from `rule.git`. Where a
file is pinned by its SHA-256, a repository is pinned by a full commit
id, which names every file of the commit:

```jolt
task ryml_src {
  use rule.git
  git.url        = "https://github.com/biojppm/rapidyaml.git"
  git.rev        = "3f7a9c2e4b1d8a6f0c5e9b2d7a4f1c8e6b3d0a95"
  git.submodules = true
}
```

- `git.url` is the repository and `git.rev` the commit to check out. To
  pin a tag or a branch, look up its commit id, for example with
  `git ls-remote <url>`.
- `git.submodules = true` also checks out the submodules.

`jolt build ryml_src` runs one job of the kind `git`. It fetches
`git.rev` from `git.url` and checks it out. With `git.submodules = true`
it also checks out each submodule, recursively, at the commit the
superproject records, from the URL its `.gitmodules` gives (a relative
one, such as `../c4core.git`, is resolved against the superproject's
URL).

The checked-out tree is the `dir` of the task's `git` artifact, `tree/`.
It has no `.git` directory or file, and keeps its symbolic links, empty
directories and executable flags. Another task reads it as
`ryml_src.git.dir`, as with `download.dir` above; like a download, it
isn't transitive.

### Checking out and building in one task

The same task can also build the checkout. `rule.git` provides the tree
as `dir` to the use lines after its own: as the field of a result, or,
when the use line isn't assigned to a name, as `git.dir` in task scope
(the task's values outside use blocks):

```jolt
task ryml {
  src = use rule.git {
    url        = "https://github.com/biojppm/rapidyaml.git"
    rev        = "3f7a9c2e4b1d8a6f0c5e9b2d7a4f1c8e6b3d0a95"
    submodules = true
  }
  use rule.cmake { srcdir = src.dir }
}
```

The git job runs first, and the rule after it reads the checkout.

> TODO(docs): `rule.cmake` and `rule.meson` take a `srcdir` that a job of
> the same task produces only once CMAKE-001 S26 and MESON-001 S18 are
> implemented; until then, a rule whose job reads `src.dir` as an input
> works as shown.

### Caching

The commit id pins every file, so the checkout is cached like a
download. Its fingerprint covers `git.url`, `git.rev`, `git.submodules`,
`git.lfs` and `git.sparse`. It doesn't cover:

- the configuration;
- `git.depth` or `git.reference`, which only change how the commit is
  fetched;
- which `git` the machine has.

A later build, or another configuration, finds it in the cache and runs
no git at all.

### Options

- `git.depth` (default 1) is how much history to fetch; `0` fetches all
  of it. Servers such as GitHub and GitLab let a shallow fetch name any
  commit; a server that only allows its branches' tips refuses a commit
  that isn't one, and the job fails with git's message.
- `git.reference` names a local repository, such as a mirror, to borrow
  objects from; it is ignored if it doesn't exist.
- `git.sparse = ["src", "ext"]` checks out only those directories and
  what is below them; files at the top of the repository aren't
  included. Submodules outside them aren't checked out.
- `git.lfs = true` fetches Git LFS objects, with the machine's `git-lfs`;
  otherwise LFS files stay pointer files.

### What is checked

When the recipe is evaluated, before any job runs:

- `git.url` must be an absolute `https://` URL without a user name or
  password (an error never shows the password), or an ssh URL
  (`ssh://[user@]host[:port]/path` or `user@host:path`) without a
  password;
- `git.rev` must be a full lower-case commit id, so a branch, a tag or an
  abbreviated id is an error;
- `git.depth` can't be negative;
- a `git.sparse` entry can't be empty, absolute or have a `..` part.

### How git runs

Unlike a file download, a checkout uses a program of the machine: its
`git`, found on its `PATH`. So that the result doesn't depend on how git
is set up there, it runs with a configuration of Jolt's own:

- no system or user git configuration, no hooks, no credential helper
  and no prompts;
- `core.autocrlf` off;
- `https://` and ssh as the only transports;
- no filters but Git LFS's with `git.lfs = true`.

Of the environment of the client or worker, it gets the proxies
(`HTTPS_PROXY`, `NO_PROXY`, ...) and the TLS certificate settings
(`SSL_CERT_FILE`, `SSL_CERT_DIR`), and nothing else.

Each of these fails the job, naming the URL, the commit and git's
message or the submodule:

- a commit the repository doesn't have;
- a refused fetch;
- a checked-out commit other than `git.rev`;
- a submodule URL that isn't `https://` or ssh, or holds a password;
- an ssh URL whose host has no ssh entry in the machine's credentials;
- a submodule path that would leave the tree;
- any git failure.

Private repositories are fetched with the machine's credentials
([below](#private-servers)).

Like an `http` job, a `git` job runs no command of the recipe and no
sandbox, reaches only the repository, its submodules and their LFS
servers, and runs where the task's jobs run. It is shown by the
repository's name:

```text
succeeded ryml_src@linux-amd64-gcc git rapidyaml (2.4 s)
```

## Private servers

A download from a server that needs a password or a token raises the
question of where the secret lives. Not in the recipe: recipes are
checked in, and a recipe with a credential is an error. Instead, each
machine that downloads maps the hosts it fetches from to its own
secrets. A recipe stays the same for everyone, and each developer, CI
runner and worker authenticates as itself.

The mapping is the `credentials` block of the machine's
[client.conf](../reference/workspace.md#clientconf-your-own-cluster),
your personal configuration file. A worker's is in its
[worker.conf](../cluster-by-hand/workers.md#devices-kvm-and-secrets).

```text
credentials {
  "npm.example.com" {
    kind   = "bearer"
    secret = "npm_token"
  }
  "git.example.com" {
    kind     = "basic"
    secret   = "git_token"
    username = "ci"
  }
  "crates.example.com:8443" {
    kind   = "token"
    secret = "cargo_token"
  }
  "ssh.example.com" {
    kind     = "ssh"
    secret   = "deploy_key"
    host_key = "ssh-ed25519 AAAAC3Nz..."
  }
}
```

Each entry has three parts:

- **The key** is a host name, or `host:port`, in lower case. A host name
  alone is for the scheme's default port (443 for https, 22 for ssh).
- **`secret`** names a [secret](../rules/sandbox.md). The block holds
  only the name. The value comes from the environment variable
  `JOLT_SECRET_<NAME>` or from the file `<name>` of the machine's secrets
  directory, with the same permission checks as for any secret.
- **`kind`** says how the value is sent:

| `kind` | Sends |
| --- | --- |
| `bearer` | `Authorization: Bearer <value>` |
| `basic` | `Authorization: Basic` with `username` and the value |
| `token` | `Authorization: <value>`, as Cargo does for its registries |
| `ssh` | the value as git's ssh key, with `host_key` as the only known key of the host |

### Which downloads use an entry

An entry is used by the downloads Jolt performs itself:

- `rule.http.get` and `rule.http.post`;
- `rule.git`, with its submodules and LFS objects;
- `go.modules` (the proxy; private modules come through it like any
  other, checked against `go.sum`);
- `rust.crates` (crates.io, and alternative registries of the sparse
  protocol, `sparse+https://...` in Cargo.lock, found through their
  `config.json`);
- `python.wheels`;
- `npm.packages`;
- the Maven repository's requests of the java toolchain's jars and of
  `jolt generate maven.lock`;
- the NuGet feed's requests of the dotnet toolchain's packages and of
  `jolt generate nuget.lock` (to the source's host and to the host of
  the package base address its service index names).

A credential goes only where its entry says:

- An https entry is sent only to https URLs of its host and port, never
  over plain `http://`.
- A redirect to another host carries that host's credential, if it has
  one, and never the first's.
- `rule.git` gives git the header in its environment, never on a command
  line or in a file, and doesn't follow redirects with it.

### ssh

For ssh URLs, git runs the machine's `ssh` with two things from the
entry, and nothing else: no agent, and nothing of `~/.ssh`.

- The entry's private key is its only identity. It is an OpenSSH key
  without a passphrase: ed25519, ecdsa, or rsa of at least 3072 bits.
- `host_key` is the host's only known key. It is one line of
  `known_hosts` without the host name.

A host that presents another key fails the job, naming the host and both
keys' SHA256 fingerprints. So do an ssh URL whose host has no ssh entry,
a key with a passphrase or of another type, and a machine without `ssh`,
each naming the host and why.

### Errors

- A 401 or 403 fails the job naming the host, the status and the
  credential sent, or saying to add an entry for the host.
- A secret the machine doesn't have fails the job, naming the host, the
  secret and where it was looked for.
- An invalid entry (an unknown `kind`, a missing or unknown field, a
  key that isn't a host, two entries for one host) stops `jolt build`
  with exit code 2, naming the file, the line and the entry.

### Credentials and the cache

Credentials are not part of fingerprints. The pin, not the credential,
says what the content is, so an authenticated download is cached, locally
and in the [shared cache](../shared-cache.md), like any other, and the
same build with another token is a cache hit.

A value never appears in Jolt's output, logs, `jolt inspect`, artifacts
or messages to the cluster, and any occurrence in a job's output is
replaced by `****`.

With `--remote`, a download job goes only to workers that offer
`credential.<host>` for each of its hosts, that is, workers whose
`worker.conf` has an entry for the host and that have its secret, and to
your machine only if your `client.conf` has them.

Next: [Common recipes](recipes.md).
