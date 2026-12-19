# C# and NuGet packages

A configuration can name a dotnet toolchain: a .NET SDK, and the NuGet
packages your C# code uses, pinned by a lock file. `rule.dotnet.library`
and `rule.dotnet.executable` compile C# sources with the SDK's C#
compiler against other tasks' assemblies and those packages. Jolt fetches
the packages itself and checks them against their hashes; no job gets
network access, and no project file is read: `dotnet build` and MSBuild
never run.

## A dotnet toolchain in the configuration

The builtin toolchain `dotnet` is the .NET SDK of the `dotnet` on `PATH`
(in a workspace with a [Nix shell](configurations.md), the shell's
`PATH`), with its symbolic links followed: the directory that holds it is
the dotnet root. The machine's `DOTNET_ROOT` isn't used to find it. Define
one with a version, a target framework and packages in a `*.rules` file of
the rules directory, and name it in the configuration's toolchain list
next to the others:

```jolt
# rules/dotnet.rules
toolchain net8 : dotnet {
  version          = "8"
  target_framework = "net8.0"
  packages         = ["Humanizer.Core/2.14.1"]
  lock             = "nuget.lock"
}
```

```jolt
# jolt.workspace
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "net8"]
}
```

`version` matches the SDK's version, as `dotnet --version` prints it, run
outside the workspace so that no `global.json` chooses it: `"8"` matches
8.0.404 but not 80.0.1. A machine without a matching SDK fails the build
before it starts. `target_framework` is `net<major>.<minor>`, .NET 5 or
later; without it, the SDK's (`net8.0` for 8.0.404). The dotnet root must
hold the targeting pack `Microsoft.NETCore.App.Ref` and the shared runtime
`Microsoft.NETCore.App` of that framework, or the build fails before it
starts, naming the toolchain, the framework and what is missing.

The settings:

| Setting | Meaning |
| --- | --- |
| `version` | The SDK version to match. |
| `target_framework` | `net<major>.<minor>`; the SDK's by default. Needed with `packages`. |
| `packages` | The NuGet packages the C# code uses directly, each `"<id>/<version>"` with an exact version: no `13.*` and no ranges. IDs are compared without regard to case. |
| `lock` | The lock file, relative to the `*.rules` file, inside the workspace. Needed with `packages`, and only with them. |
| `source` | The service index of the NuGet v3 feed, `https://` only; `https://api.nuget.org/v3/index.json` by default. |

The SDK's identity, which the fingerprint of every job that uses it
covers, is its version, its target framework and the content of the files
below the dotnet root; for an SDK in the Nix store, the names of its store
paths. With packages, the lock file's content too. A job that uses the
toolchain runs with `DOTNET_ROOT` set to the root as the job sees it,
`DOTNET_CLI_TELEMETRY_OPTOUT=1` and `DOTNET_NOLOGO=1`, and none of the
machine's variables whose names start with `DOTNET_`, `NUGET_` or
`MSBUILD`.

## The lock file

`jolt generate nuget.lock` resolves the packages and writes the lock
file, which you check in:

```console
$ jolt generate nuget.lock net8
net8: added Humanizer.Core 2.14.1
net8: wrote rules/nuget.lock: 1 packages
```

It reads the feed's `.nuspec` files and version lists and chooses one
version of each package as NuGet does: the version the definition writes,
if it lists the package; otherwise the highest of the lowest versions the
requested ranges allow. Of a `.nuspec`'s dependency groups it applies the
one of the nearest framework compatible with the toolchain's target
framework. A version written in the definition above a range another
package requests is a warning (NuGet's NU1608); any other conflict is an
error naming each range and the package that requests it. Every package
must have assets for the target framework, or none in `lib/` and `ref/`.
The lock is written only when everything resolved, in one step, and is
canonical: locking the same definition against the same feed gives the
same file. Without a name it locks every dotnet toolchain of the
workspace's rules that sets packages. The [CLI reference](../reference/cli.md#jolt-generate-nugetlock)
has the details.

The lock holds, for each package of the graph, its ID as its `.nuspec`
spells it, its normalized version, the sha512 of its `.nupkg` and the
packages it depends on; and the target framework and a hash of the
definition's packages. Before a build that names the configuration, the
client checks it: a missing lock, one that is stale because the
definition's packages or target framework changed, and one that isn't
valid are errors that say to run `jolt generate nuget.lock net8`.

For each configuration whose dotnet toolchain sets packages, Jolt runs one
job, `net8@linux-amd64 dotnet.packages`, which fetches each `.nupkg` from
the feed's package base address, checks its sha512 against the lock and
extracts it. A package whose hash differs, a feed that answers 404, a
`.nupkg` that isn't a valid zip or holds a path that is absolute, contains
`..` or is a link fail the job. Its fingerprint is the lock file's
content alone, so it is found in the cache, local or shared, while the
lock is unchanged, whichever feed it came from.

## Another feed in client.conf

The user's `client.conf` can name the feed every dotnet toolchain fetches
from, such as a company mirror, in place of the definitions' sources:

```jolt
nuget {
  source = "https://nuget.example.com/v3/index.json"
}
```

It must be `https://`; anything else is an error naming `client.conf`, its
line and the value, and no build starts. It changes no fingerprint: every
package is checked against the lock's hash wherever it comes from.
`jolt build -v` prints the source each toolchain uses and where it is set.

A private feed needs a credential: an entry for its host in the
`credentials` block of `client.conf`, or of `worker.conf` on the workers
that run the `dotnet.packages` job, sends it with the requests to the
source and to the package base address, from `jolt generate nuget.lock`
and the job alike. A feed that answers 401 or 403 fails them, naming the
host; the value is never printed, logged or cached. See
[Downloads](downloads.md) for the entries.

## An SDK from a task

A task can provide the SDK instead of the machine, as for C/C++
toolchains: the definition sets `task` (and not `version`), and the task
exports the dotnet root, relative to its jobs' outputs:

```jolt
# rules/dotnet.rules
toolchain net8 : dotnet {
  task             = dotnet_sdk
  target_framework = "net8.0"
}
```

```jolt
# sdk/jolt.build
task dotnet_sdk {
  use rule.tree {
    files = { "." = "files" }
  }

  export toolchain {
    kind = "dotnet"
    root = "tree"
  }
}
```

The root must hold the `dotnet` program and one SDK, whose version is the
toolchain's, and the targeting pack and the shared runtime of the target
framework; otherwise the jobs that use the toolchain fail, naming the task
and what is missing. Its identity is its kind, its target framework and
the fingerprint of the task's job that produces it, with the lock file's
content when it sets packages.

## C# libraries and programs

```jolt
# text/jolt.build
task text {
  use rule.dotnet.library {
    sources = ["src/Words.cs"]
    nuget   = ["Humanizer.Core"]
  }
}
```

```jolt
# greeter/jolt.build
task greeter {
  requires = [text]
  use rule.dotnet.executable {
    sources = ["src/Program.cs"]
  }
}
```

The params, in the family `dotnet` (`dotnet.sources` and so on in a task
body):

| Param | Type | Default | Meaning |
| --- | --- | --- | --- |
| `sources` | `list<path>` | `[]` | The `.cs` files; at least one. |
| `resources` | `list<path>` | `[]` | Files embedded in the assembly, each named `<name>.` and its path below `resource_root` with `/` replaced by `.`. |
| `resource_root` | `path?` | the recipe's directory | |
| `nuget` | `list<string>` | `[]` | Package IDs of the toolchain's lock. |
| `defines` | `list<string>` | `[]` | `-define:` |
| `nullable` | `string?` | none | `-nullable:`: `enable`, `disable`, `warnings` or `annotations`. |
| `cscopts` | `list<string>` | `[]` | More csc arguments. |
| `name` | `string` | the task's name | The assembly's name, without `.dll`. |
| `main` | `string?` | none | `rule.dotnet.executable` only: `-main:`, the type whose `Main` starts the program. |

The `dotnet.compile` job runs the SDK's `csc.dll` with the toolchain's
`dotnet`, with `-noconfig`, `-nostdlib`, `-deterministic`, a portable PDB
beside the assembly and `-pathmap` for the job's directories, so the same
inputs give a byte-identical assembly and PDB. Its references are the
targeting pack's reference assemblies, the assemblies of the dependencies'
`dotnet` artifacts, and the compile assets (`ref/`, else `lib/`, of the
nearest compatible framework) of the task's and its dependencies' NuGet
packages and everything they depend on in the lock. The targeting pack's
analyzers and source generators, such as `System.Text.Json`'s, run, and so
do the packages' (`analyzers/dotnet/cs/`). A compile error fails the job
with csc's output.

`rule.dotnet.executable` also lays out a framework-dependent program in
two artifacts: `lib`, whose directory `greeter/` holds the program's
assembly, PDB and `.runtimeconfig.json`, the dependencies' assemblies and
the packages' runtime assets, and `bin`, with a launcher `greeter`
(`greeter.cmd` for a configuration with `os = "windows"`) that runs
`../lib/greeter/greeter.dll`, relative to itself, with
`$DOTNET_ROOT/dotnet`, or `dotnet` on `PATH` without `DOTNET_ROOT`. They
are placed at `.jolt/out/<config>/greeter/bin/` and `lib/`, and the
launcher also runs when their contents are copied to two sibling
directories such as `/usr/bin` and `/usr/lib` (DSL-037):

```console
$ jolt build greeter
$ DOTNET_ROOT=$(dirname $(readlink -f $(command -v dotnet))) .jolt/out/linux-amd64/greeter/bin/greeter ada
Hello, Ada!
```

Another task's job can run the program as a tool (`tool greeter = task
greeter`); it then gets the dotnet toolchain of that configuration, with
`DOTNET_ROOT` set, and the program's `bin` and `lib` artifacts side by
side, and its identity in the job's fingerprint. The launcher
is a `/bin/sh` script, so such a job also runs the machine's `/bin/sh`,
which its fingerprint covers as for rule.cmake's jobs.

These are evaluation errors naming the task: a configuration without a
dotnet toolchain; empty `sources`; a `nuget` entry that isn't a package
of the lock (add it to the toolchain's packages and run `jolt nuget
lock`); a `nullable` that isn't one of its four values; a resource outside
`resource_root`; two tasks' assemblies that would get one file name in a
program's `lib/<name>/`.

The example `examples/dotnet` shows a library with a NuGet package and a
program that uses it.
