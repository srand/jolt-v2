# jolt.workspace

A workspace is a directory tree that holds the recipes (`jolt.build`
files) of one build. The file `jolt.workspace` at its top marks the
workspace root: `jolt` looks for it in the current directory and then in
each directory above. The file also holds the settings of the workspace as
a whole and its configurations. This page describes everything that may be
in it, and `client.conf`, the per-user file that can replace some of its
settings. [Getting started](../getting-started.md) shows a first
`jolt.workspace`, and
[Configurations and toolchains](../guide/configurations.md) explains
configurations.

`jolt.workspace` holds exactly one `workspace` block and any number of
`config` blocks:

- The [`workspace` block](#the-workspace-block) holds the settings: the
  default configuration, where the workspace's own rules are, which
  directories to skip, other workspaces to include, and the addresses of a
  shared cache and a build cluster.
- Each [`config` block](#config-blocks) defines a configuration: a named
  set of attributes that says what a task is built for (the target's
  operating system and architecture) and with which toolchain (the
  compiler suite).

```jolt
workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
  exclude        = [
    "third_party/vendor-checkout",
    "build",
  ]
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
```

Here the workspace builds for `linux-amd64-gcc` unless a build request
names another configuration, reads its rules from `build/rules`, and
doesn't look for recipes in the two excluded directories.

A file with no `workspace` block, or more than one, is an error naming
the file.

A configuration's name is one or more parts joined by `.`, each starting
with an ASCII letter or `_` and holding only ASCII letters, digits, `_`
and `-`, as `linux-amd64-gcc`. Any other name, such as `64bit-gcc`, is an
error naming it and its `config` line, and no build starts.

Every error in a `jolt.workspace` is found before the build starts,
wherever it is: in the workspace block, a config block, any setting or an
include entry, of the workspace root's file or of an
[included workspace's](#including-another-workspace). `jolt build` prints
it, naming the file and line, and exits with code 2. So does every other
command that reads `jolt.workspace`: `jolt list`, `jolt inspect`,
`jolt clean <task>`, and `jolt fmt` for a rules directory that doesn't
exist.

## The workspace block

Every setting is optional. The sections after the table explain the
settings that need more than a line.

| Setting | Type | Meaning |
| --- | --- | --- |
| `default_config` | a configuration name | The configuration of build requests without `@<config>`. Without it, the builtin configuration `host` is used. |
| `host_toolchain` | a toolchain name | The C/C++ toolchain (of kind gcc, clang or msvc, builtin or defined in the rules directory) of the builtin configuration `host`, instead of the one `cc` on `PATH` belongs to; for example a toolchain for `rustc`'s host triple, which links Rust build scripts when a Rust job cross-compiles. Naming no toolchain, or a go or rust one, is an error. |
| `audit` | `true` or `false` | Whether the workspace's builds [audit](../rules/sandbox.md#audits): check every job that runs for sandbox violations, and fail a job that reaches for something it didn't declare, naming it. Without the setting they don't. `jolt build --audit` and `--no-audit` override it for one build. Any other value is an error. |
| `rules` | string, or list of strings | The workspace's rules directories, relative to the workspace root, that hold its `*.rules` and `*.classes` files: one, as `rules = "rules"`, or several, as `rules = ["rules", "build/rules"]`. See [Rules directories](#rules-directories). |
| `exclude` | list of strings | Directories, relative to the workspace root, that recipe discovery doesn't walk. |
| `include` | list | Directories, relative to the workspace root, each holding another project's `jolt.workspace`, whose recipes are part of the build, and remote includes `{ url = "https://...", sha256 = "..." }`, archives of recipes pinned by their hash; `{ dir = "..." }` and a remote include may add `namespace` and `tasks`. See [Including another workspace](#including-another-workspace), [Remote includes](#remote-includes) and [Namespaces and the tasks you see](#namespaces-and-the-tasks-you-see). |
| `cache { url = ... }` | block | The address of the shared cache. Must be `https://`. |
| `scheduler { url = ... }` | block | The address of the build cluster's scheduler. Must be `https://`. |
| `ca` | string | A PEM file, relative to the workspace root, with certificates to trust in addition to the OS's root certificates. |
| `nix { shell = ... }` | block | The Nix shell of the build's Nix environment, a file relative to the workspace root, such as `shell.nix`. See [Building in a Nix shell](../remote-builds.md#building-in-a-nix-shell). |
| `email { ... }` | block | The recipients of the [email report](#email-reports) of each build, `to`, `cc` and `bcc` (lists of addresses), and `when` it is sent: `"always"` (the default), `"failure"` or `"never"`. Only the mail server in your `client.conf` turns reports on. |

A `url` that isn't `https://` is an error: Jolt never talks to a cache or
scheduler in clear text. A `url` without a port means port 443.

With `nix { shell = "shell.nix" }`, every build has a Nix environment,
whether or not you run `jolt` inside `nix-shell`. A Nix shell is a file
that describes a set of programs and libraries for the Nix package
manager to provide. Jolt uses it like this:

- It dumps the shell's environment with
  `nix-shell --pure shell.nix --run 'env -0'`.
- It keeps the dump in the local cache (the cache on your machine, see
  [Caching and fingerprints](../caching.md)) under the shell's derivation
  path. On Linux it also keeps that path, with what its evaluation read,
  so that an unchanged shell isn't evaluated again.
- It resolves host programs (programs installed on the machine that rules
  run), system libraries and the toolchain through the shell's variables,
  such as its `PATH`.

A `nix` block without `shell`, or a `shell` that is absolute or points
outside the workspace root, is an error naming the setting `nix.shell` and
its line. Only the `jolt.workspace` at the root of the build counts; an
included workspace's `nix` block is checked but has no effect.

With `cache { url = ... }`, `jolt build` looks up, downloads and uploads
artifacts (the cached outputs of jobs) in that shared cache, the cache
that all builds share over the network. It connects over TLS 1.3 and
verifies the server's certificate against the OS's root certificates plus
those in `ca`; see [The shared cache](../shared-cache.md).

With `scheduler { url = ... }`, `jolt build --remote` runs the build's
jobs on a build cluster: the scheduler assigns them to workers, the
processes that run jobs on other machines; see
[Remote builds](../remote-builds.md).

### Rules directories

A rules directory holds the workspace's own rules and classes: `*.rules`
files, which define rules, host programs, system libraries and toolchains
([Rules and jobs](../rules/writing-rules.md)), and `*.classes` files,
which define classes ([Classes and components](../language/classes.md)).
A workspace that uses only the builtin rules needs none. `rules` names one
rules directory or a list of them:

```jolt
workspace {
  rules = [
    "rules",
    "tools/rules",
  ]
}
```

Of each directory, Jolt reads the `*.rules` and `*.classes` files directly
in it, not those of its subdirectories. Wherever this documentation says
the workspace's rules directory, it means each of them: the rules,
classes, host programs, system libraries and toolchains of every listed
directory are the workspace's, and `jolt fmt` formats the files of each.
`rules = []`, like a `workspace` block without `rules`, gives the
workspace no rules directory.

The order of the list doesn't matter. These are errors, and no build
starts:

- a rule, class, host program, system library or toolchain defined in two
  files, of one rules directory or of two; the error names it and both
  files and lines;
- a listed directory that doesn't exist, or isn't a directory; the error
  names it and the line of its entry in `jolt.workspace`;
- a directory listed twice, also as another spelling of the same path
  (`rules` and `./rules/`); the error names it and the lines of both
  entries.

## client.conf: your own cluster

`jolt.workspace` is committed with the project, so its `cache` and
`scheduler` are the same for everyone who builds it. `client.conf` is your
own file, on your machine, for what differs per user or per machine. Its
first use is to point every checkout at your own cluster, such as a test
scheduler and shared cache, without editing any `jolt.workspace`. It also
holds settings that only make sense per machine: your default build mode,
a mail server, a package feed and download credentials.

The file is next to your token file (the token is the credential the
client presents to the shared cache and the scheduler, stored by
[`jolt login`](cli.md#jolt-login)): `~/.config/jolt/client.conf` on Linux
and macOS (`$XDG_CONFIG_HOME/jolt/client.conf` if set), and
`%APPDATA%\jolt\client.conf` on Windows. A build only reads it. You write
it yourself, or [`jolt cluster join`](cli.md#jolt-cluster) writes it when
the machine joins a cluster.

```text
ca = "certs/jolt-test-ca.pem"
cache     { url = "https://10.200.0.100:9190" }
scheduler { url = "https://10.200.0.100:9191" }
```

| Setting | Meaning |
| --- | --- |
| `ca` | A PEM file with certificates to trust in addition to the OS's root certificates. A relative path is relative to the directory of `client.conf`. |
| `cache { url = ... }` | The address of the shared cache. Must be `https://`. |
| `scheduler { url = ... }` | The address of the scheduler. Must be `https://`. |
| `mode = "..."` | Your default [build mode](cli.md#build-modes): `"local"`, `"local-only"`, `"remote"` or `"remote-only"`. A mode option of `jolt build` (`-l`, `-ll`, `-r`, `-rr`) replaces it; without either the mode is local. Another value is an error naming `client.conf`, the line and the value. `jolt.workspace` sets no mode. |
| `email { ... }` | The mail server, sender and recipients of the [email report](#email-reports) of every `jolt build` on this machine. |
| `nuget { source = ... }` | The NuGet v3 feed every dotnet toolchain's packages come from, in place of the definitions' `source` ([C# and NuGet packages](../guide/dotnet.md#another-feed-in-clientconf)). Must be `https://`. |
| `running_interval = ...` | How long a running job writes nothing before `jolt build` prints `running <job> (<time>)` for it when stdout isn't a terminal, and again after each further interval: a duration such as `running_interval = 30 s`, `60 s` by default; `0 s` turns the lines off. Anything that isn't a duration is an error naming `client.conf`, the line and the value. |
| `credentials { ... }` | The [credentials of the downloads](../guide/downloads.md#private-servers) Jolt performs on this machine: one entry per host, mapped to a secret. |

Each of `ca`, `cache` and `scheduler` that `client.conf` has replaces the
workspace block's, for every workspace you build; each one it leaves out
comes from `jolt.workspace`. Without the file, nothing changes.

Nothing but the settings of the table may be in the file: no workspace
block, and no token, which stays in the token file or the environment
variable `JOLT_TOKEN`. Any other statement, a `url` that isn't `https://`,
and a `ca` that doesn't exist or holds no PEM certificate are errors
naming `client.conf` and the line, and no build starts (exit code 2).

`client.conf` changes no fingerprint. A fingerprint is the hash of
everything that influences a job's result, and the key its output is
cached under, so the same build hits the same artifacts whichever cluster
it uses.

`jolt build -v` and `jolt inspect -v` show the scheduler, shared cache and
`ca` the build uses, each with the file that set it:

```text
Cluster
  scheduler  https://10.200.0.100:9191  from /home/me/.config/jolt/client.conf
  cache      https://cache.example:9190  from jolt.workspace
  ca         /home/me/.config/jolt/certs/jolt-test-ca.pem  from /home/me/.config/jolt/client.conf
```

## Email reports

Jolt can email a report of each build, so that a team hears of a failed
CI build without watching the pipeline. Two files take part:
`client.conf` names the mail server, which turns reports on for that
machine, and `jolt.workspace` may list the project's recipients.

A machine whose `client.conf` has an `email` block, such as a CI agent,
emails a report of every `jolt build` when the build has its result. The
report holds:

- whether the build succeeded, failed or was interrupted;
- its requests, build mode, start time, duration and job counts;
- each failed job, with the build's error for it and the last 100 lines of
  its output as it was shown (secrets masked);
- the failed tests of the JUnit reports of the requested task instances
  (at most 50 each);
- the coverage totals of the requested task instances that export a
  coverage artifact.

The message is plain text and HTML, with the subject
`Jolt build <succeeded|failed|interrupted>: <requests> on <host>`.

```text
# client.conf
email {
  server   = "smtps://mail.example.com"   # or smtp://<host>[:<port>]
  from     = "ci@example.com"
  to       = ["team@example.com"]
  cc       = ["lead@example.com"]
  bcc      = ["audit@example.com"]
  username = "ci"                         # AUTH PLAIN, with JOLT_SMTP_PASSWORD
  when     = "failure"                    # always (the default), failure or never
}
```

| Setting | Meaning |
| --- | --- |
| `server` | Required. `smtps://<host>[:<port>]`, TLS from the start, port 465 by default, or `smtp://<host>[:<port>]`, port 587 by default, which must switch to TLS with STARTTLS before anything else is sent, unless `<host>` is a loopback address (`127.0.0.0/8`, `::1` or `localhost`), where a relay on the same machine may be reached in clear text. The server's certificate is verified against the OS's root certificates plus `client.conf`'s `ca`. |
| `from` | Required. The sender's address. |
| `to`, `cc`, `bcc` | Lists of addresses, empty by default. The report goes to every address of all three. The `To` header lists `to`'s addresses, or is `undisclosed-recipients:;` when `to` is empty; the `Cc` header lists `cc`'s and is left out when `cc` is empty; `bcc`'s addresses appear in no header. |
| `username` | Authenticate with AUTH PLAIN, only over TLS, with the password in the environment variable `JOLT_SMTP_PASSWORD`, which no file holds. Without the variable, no report is sent and `jolt build` warns. |
| `when` | `"always"` (the default), `"failure"` (only a failed or interrupted build) or `"never"`. |

Each address is one `name@domain`, without a display name.

The workspace block of `jolt.workspace` may hold the same `email` block
with only `to`, `cc`, `bcc` and `when`, so that a project commits its
team's addresses. `server`, `from`, `username` or any other setting there
is an error naming `jolt.workspace`, the line and the setting. The
workspace's block never turns reports on: a machine without the `email`
block in `client.conf` sends nothing.

When both files set recipients or `when`, they combine like this:

- Each of `to`, `cc`, `bcc` and `when` that `client.conf` sets replaces
  the workspace's, list by list.
- `jolt build --email-when=<when>` replaces `when` for one build, and
  `--no-email` sends no report (see [jolt build](cli.md#jolt-build)).
- Only the root's `jolt.workspace` counts: an included workspace's `email`
  block is checked and otherwise ignored.

`jolt build -v` names where each came from, such as
`email to team@example.com from /home/ci/.config/jolt/client.conf line 5`,
`email cc lead@example.com from jolt.workspace line 6` or
`email when always by default`.

An invalid setting, in either file, is an error naming the file, the line
and the value, and no build starts (exit code 2). So is an `email` block
in `client.conf` that, with `jolt.workspace`'s, gives no recipient while
`when` isn't `"never"`.

A report that can't be sent is a warning naming the server and the error,
and the exit code stays the build's. That covers a server that can't be
reached, a TLS or STARTTLS failure, a certificate that isn't trusted,
authentication or a recipient that is refused, and an exchange that takes
longer than 30 s. A recipient the server refuses while it accepts another
is named in the warning; the others get the report.

Only `jolt build` sends reports: never a build that ends before it starts
(exit code 2), and never `jolt generate compdb`, `jolt inspect` or the
other commands. The settings change no fingerprint.

### In CI

Put the `email` block in the CI agent's `client.conf`, the password in the
CI system's secret store as `JOLT_SMTP_PASSWORD`, and the team's addresses
in `jolt.workspace`:

```text
workspace {
  default_config = linux-amd64-gcc
  email {
    to   = ["dev-team@example.com"]
    when = "failure"
  }
}
```

Developers' machines, whose `client.conf` names no mail server, send
nothing. A pipeline step that shouldn't send runs `jolt build --no-email`;
one that should report every result runs `jolt build --email-when=always`.

## Including another workspace

A third-party project that is itself built with Jolt, such as a git
submodule in `third_party/lib` with its own `jolt.workspace` and
`jolt.build` files, is built from its own recipes by listing it in
`include`:

```jolt
workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
  include        = ["third_party/lib"]
}
```

`third_party/lib` is then an **included workspace**. The rules below keep
it building the way it builds on its own, so that you don't have to adapt
its recipes, while your workspace decides the configurations:

- Its recipes are part of the build. Jolt walks it from its root, with its
  own `exclude` list, and never walks its `.jolt`. An included workspace
  may include others in turn, relative to its own root.
- Its tasks are named, required and requested by their own names:
  `requires = [lib]`, `jolt build lib`. Task names are unique across the
  workspace and every included workspace, unless the include entry gives
  a namespace or lists the tasks you see
  ([Namespaces and the tasks you see](#namespaces-and-the-tasks-you-see)).
- Its tasks are built in the configuration of the task that requires
  them, or the one the command line requests, from the configurations of
  this `jolt.workspace`. Its own `config` blocks, `default_config`,
  `host_toolchain`, `audit`, `cache`, `scheduler` and `ca` are checked
  like any, and otherwise not used.
- Its recipes see the rules, classes, host programs and system libraries
  of its own rules directories, and the builtin ones, and no others; your
  recipes don't see its rules either. The same name in two workspaces'
  rules directories isn't an error. Presets are also each workspace's
  own, and so are toolchain definitions: its own `config` blocks name its
  toolchains, and the configurations its tasks are built in name yours.
- Its jobs' fingerprints (the hashes their outputs are cached under) have
  their paths relative to its root, so they are the same as when the
  project is built on its own, in a configuration with the same attributes
  and the same toolchain, and share its cache entries.
- Its artifacts go to `.jolt/out` of the workspace root; its own `.jolt`
  is neither read nor written.
- Your recipes can amend its tasks with `override task <task> { ... }`,
  for example to download another version of a package, without changing
  its recipes ([Overriding included tasks](../language/overrides.md)).

An include entry is an error, naming its file and line, if the directory
doesn't exist, holds no `jolt.workspace`, lies outside the workspace root
(also through a symbolic link), is excluded by `exclude`, is the workspace
root itself, or is already included by another entry.

## Remote includes

An include entry may instead name an archive of recipes on a web server,
so that the recipes of a set of third-party packages need not be checked
out in your repository. The entry gives the archive's URL and its SHA-256:
the hash pins the exact content, the way a nixpkgs revision is pinned, so
the build can't change unless you change the entry.

```jolt
workspace {
  default_config = linux-amd64-gcc
  include        = [{ url = "https://example.com/pkgs/rev1.tar.gz", sha256 = "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08" }]
}
```

| Key | Meaning |
| --- | --- |
| `url` | An absolute `https://` URL of a tar or zip archive: `.tar`, `.tar.gz`, `.tgz`, `.tar.xz`, `.txz`, `.tar.bz2`, `.tbz2`, `.tbz`, `.tar.zst`, `.tzst`, `.tar.lz4` or `.zip`. |
| `sha256` | The SHA-256 of the archive's bytes, as 64 lower-case hexadecimal characters. |

Both keys are required. A `url` that isn't `https://`, a missing or
malformed `sha256`, or another archive extension is an error naming the
include entry's file and line.

Before it looks for recipes, Jolt fetches the archive over HTTPS, as
[rule.http.get](../guide/downloads.md) fetches a file, unless the local
cache already holds it under that `sha256`, and keeps it in the local
cache. A build with the archive in the local cache fetches nothing and
works without network access. The archive is unpacked into
`.jolt/remote/<sha256>` of the workspace root, once per checkout, and used
from there.

- An archive whose SHA-256 differs from `sha256` is an error naming the
  url, the expected and the actual hash; nothing of it is kept, and no
  build starts. So is a url that can't be fetched, naming the reason.
- The archive is unpacked with the checks of
  [rule.http.get](../guide/downloads.md#what-is-checked): an entry with an
  absolute path or a `..` part, a link leading outside the tree, or a
  device or FIFO is an error naming the url and the entry. Symbolic links
  stay links; an absolute target is rewritten relative to the archive's
  root.
- If every entry lies below one top-level directory, as in a source
  archive of a git hosting service, that directory is the included
  workspace's root; otherwise the archive's root is. A root without a
  `jolt.workspace` is an error naming the url.

Each of these errors is found before the build starts: `jolt build` exits
with code 2.

The root is then an included workspace, with every rule of
[Including another workspace](#including-another-workspace): its tasks
are required by their own names (`requires = [zlib]`), its recipes see
only its own rules, and its own include entries, directories relative to
its root or other remote includes, are followed. Its jobs' fingerprints
have their paths relative to its root; the url and `sha256` aren't part of
any fingerprint, so a new archive rebuilds only the jobs whose inputs
changed. Jolt never writes into the unpacked archive; its tasks' artifacts
go to `.jolt/out` of the workspace root.

A task of the workspace root, or of a directory it includes, replaces a
remote include's task of the same name, also for the remote include's own
tasks that require it, and Jolt prints a note naming both definitions:

```
note: the task "zlib" at zlib/jolt.build line 1 replaces the task "zlib" of a remote include at zlib/jolt.build line 1 of https://example.com/pkgs/rev1.tar.gz
```

Two remote includes that define the same task name are an error naming
both, as are the workspace root and one of its directory includes.

## Namespaces and the tasks you see

By default every task of an included workspace is visible in yours under
its own name, and a name that two workspaces both define is an error. Two
optional fields of an include entry change that: `namespace` puts a prefix
before the included tasks' names, and `tasks` limits which of them your
workspace sees. To take them, a directory entry is written as an object,
`{ dir = "third_party/protobuf" }`, which is the same as
`"third_party/protobuf"`; a remote include is an object already:

```jolt
workspace {
  default_config = linux-amd64-gcc
  include        = [
    { dir = "third_party/protobuf", namespace = "third_party.protobuf", tasks = ["protoc", "protobuf"] },
    { url = "https://example.com/pkgs/rev1.tar.gz", sha256 = "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08", namespace = "pkgs" },
  ]
}
```

- `namespace` puts the included workspace's tasks under it, everywhere in
  the build: its task `protoc` is `third_party.protobuf.protoc` in your
  `requires`, on the command line, in `jolt list`, `jolt inspect`,
  completion, job lines and `.jolt/out`. The same task name in two
  namespaced workspaces is no clash. A namespace is parts joined by `.`,
  each following the rule for a part of a task name; any other is an
  error naming the part and the entry's file and line.
- The included recipes keep their own names: `requires = [protobuf]` in
  its recipes names `third_party.protobuf.protobuf`. A name it doesn't
  define is looked up as your workspace names its tasks, so it can require
  a `zlib` you provide.
- Namespaces nest: a workspace included as `third_party.protobuf` that
  includes `absl` with `namespace = "absl"` puts its tasks under
  `third_party.protobuf.absl`.
- `tasks` lists the tasks your workspace sees, by their names in the
  included workspace: only they can be required, requested, listed and
  completed.
    - The others are still built when a listed task requires them, and
      never clash with a task of another workspace. One whose full name
      another workspace's task also has is shown as `<name> in <dir>` in
      job lines and `jolt inspect`, such as
      `utf8_range in third_party/protobuf` (a remote include's url in
      place of `<dir>`).
    - Requiring an unlisted task is an error saying that the entry doesn't
      list it.
    - A name in `tasks` that the included workspace doesn't define, or
      defines as an abstract task (a task that is only a base for others),
      is an error naming the entry's file and line.
    - The lists apply to the included workspace's own includes too: a name
      in its recipes that names a task its own include entries' lists hide
      from it is an error saying that the entry doesn't list it. The
      lookup doesn't go on to your workspace's task of that name.
- Neither changes fingerprints: a job's task name is its name in its own
  workspace, so a namespaced build shares the cache entries of the
  workspace built on its own.
- A task of the workspace root replaces a remote include's by its full
  name: a root task `zlib` doesn't replace `pkgs.zlib`. Nor does it
  replace a task that the entry's `tasks` hides: a remote include that
  lists only `protobuf` keeps building its own `zlib` for `protobuf`,
  shown as `zlib in https://example.com/proto.tar.gz`, while your `zlib`
  is built for your tasks.

## config blocks

A `config` block defines a configuration. A task is always built in one:
the one after `@` in a build request, or else `default_config`. Its
attributes say what to build for and with which toolchain, and a recipe
can read them as `config.<name>`, for example in a
[`switch`](../language/switch.md).
[Configurations and toolchains](../guide/configurations.md) is the guide.

This one builds for a bare-metal ARM microcontroller (`os = "none"`) with
gcc. The compiler can't run on such a target, so the `exec` block names
the execution platform, the OS and architecture that the configuration's
jobs run on. `board` is an attribute of the workspace's
own:

```jolt
config cortex-m4-gcc {
  os        = "none"
  arch      = "armv7em"
  toolchain = "gcc"
  board     = "stm32f4"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
```

| Attribute | Required | Values |
| --- | --- | --- |
| `os` | yes | `linux`, `macos`, `windows`, `none` |
| `arch` | yes | `amd64`, `arm64`, `armv6m`, `armv7m`, `armv7em`, `armv8m.main`, `riscv32`, `riscv64`, `xtensa` |
| `toolchain` | yes | A builtin toolchain (`gcc`, `clang`, `msvc`, `go`) or one the rules directory defines, or a list of them with at most one C/C++ toolchain and one go toolchain. |
| `sysroot` | no | The sysroot passed to every compile and link. |
| `root` | no | `task <task>[@<config>]`: the task whose image's root file system the configuration's jobs run in, built in host or the configuration after `@`. See [Running jobs inside an image](../guide/containers.md#running-jobs-inside-an-image). |
| `exec { os, arch }` | when `os = "none"` | The execution platform; defaults to `os` and `arch`. It may hold `use preset.<name>` lines for the tasks built in it. |
| any other name | no | Your own attribute, read as `config.<name>`. |

A `config` block (and its `exec` block) may also hold `use preset.<name>`
lines, any number. They aren't attributes: every task instance built in
the configuration gets the presets' values, before everything else it
gets, and the execution platform `<name>.exec` gets those of the `exec`
block instead. The presets are those of the workspace's own `jolt.build`
files. The `use preset` lines of every configuration are checked in every
build, whichever configuration it uses: an unknown preset, or an address
no rule declares and no use block reads, fails the build. See
[Build variants](../guide/configurations.md#build-variants-presets-for-a-configuration).

`config <name> : <base> { ... }` defines a configuration from another of
the same `jolt.workspace`: it gets the base's attributes, `use preset`
lines and `exec` block, then its own, which replace the base's attributes
and apply after its presets; its `exec` block amends the base's field by
field. See
[Configurations derived from another](../guide/configurations.md#configurations-derived-from-another).

A toolchain's version, its drivers (its compiler programs, such as `gcc`
and `g++`) and the task that provides it are set in its definition, `toolchain <name> : <base> { ... }` in a `*.rules` file
(see [Named toolchains](../guide/configurations.md#named-toolchains));
`toolchain.version` and `toolchain.task` in a `config` block are errors.

The builtin configuration `host` describes the client's machine; see
[Configurations and toolchains](../guide/configurations.md#choosing-a-configuration).
