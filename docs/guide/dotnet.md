# C# and NuGet packages

Jolt compiles C# with the builtin rules `rule.dotnet.library` and
`rule.dotnet.executable`. Read this page when your workspace holds C#
sources that you want compiled into assemblies and programs as part of
the Jolt build.

The rules don't run `dotnet build` or MSBuild, and read no project file
(`.csproj`). Instead:

- A configuration names a **dotnet toolchain**: a .NET SDK, and the NuGet
  packages your C# code uses, pinned by a lock file.
- The rules compile C# sources with the SDK's C# compiler, against other
  tasks' assemblies and those packages.
- Jolt fetches the packages itself and checks them against their hashes.
  No job gets network access.

The page uses these terms, which the tutorial introduces:

- A **task** is a named unit of work in a `jolt.build` file (a recipe). It
  applies a **rule**, reusable build logic such as `rule.dotnet.library`,
  with a `use` line, and lists the tasks it depends on in `requires`. See
  [Tasks, parameters and dependencies](../language/tasks.md) and
  [How values reach rules](../language/data-flow.md).
- A rule gives the task **jobs**: the units that Jolt schedules, runs and
  caches. Each job runs in a **sandbox**, where it can read only its
  declared inputs, its dependencies' results and its toolchain, and has
  no network ([The sandbox](../rules/sandbox.md)).
- A job's **fingerprint** is a hash of everything that influences its
  result. A job whose fingerprint is already in the cache isn't run: its
  cached result, its **artifact**, is used instead
  ([Caching and fingerprints](../caching.md)).
- A **configuration** is a named set of attributes in `jolt.workspace`
  that says what to build for: the OS, the architecture and the
  **toolchains** its jobs run
  ([Configurations and toolchains](configurations.md)).
- An **evaluation error** is an error Jolt finds when it evaluates the
  recipes, before any job runs.

The work has three steps, which the sections below follow: define the
toolchain, write its lock file with `jolt generate nuget.lock`, and write
the tasks.

## A dotnet toolchain in the configuration

The builtin toolchain `dotnet` is the .NET SDK installed on the machine:

- It is the SDK of the `dotnet` on `PATH`, with its symbolic links
  followed. In a workspace with a [Nix shell](configurations.md), it is
  the `dotnet` on the shell's `PATH`.
- The directory that holds that `dotnet` is the **dotnet root**. The
  machine's `DOTNET_ROOT` isn't used to find it.

To require a version, choose a target framework or use NuGet packages,
define a toolchain based on it, in a `*.rules` file of the workspace's
rules directory, the directory that `jolt.workspace` names with `rules`.
Then name it in the configuration's `toolchain` list, next to the others:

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

`net8` is the builtin `dotnet` with these additions: the SDK must be of
version 8, the code is compiled for the framework `net8.0`, and it may
use one NuGet package, Humanizer.Core 2.14.1. `lock` names the lock file,
`rules/nuget.lock`, which [the next section](#the-lock-file) writes.

How the settings are checked:

- **`version`** is compared with the SDK's version as `dotnet --version`
  prints it: `"8"` matches 8.0.404 but not 80.0.1. Jolt runs that command
  outside the workspace, so that no `global.json` chooses the SDK. A
  machine without a matching SDK fails the build before it starts.
- **`target_framework`** is `net<major>.<minor>`, .NET 5 or later.
  Without it, the framework is the SDK's own: `net8.0` for 8.0.404.
- The dotnet root must hold two things for that framework: the targeting
  pack `Microsoft.NETCore.App.Ref`, the reference assemblies that code is
  compiled against, and the shared runtime `Microsoft.NETCore.App`.
  Without them the build fails before it starts, with an error naming the
  toolchain, the framework and what is missing.

The settings:

| Setting | Meaning |
| --- | --- |
| `version` | The SDK version to match. |
| `target_framework` | `net<major>.<minor>`; the SDK's by default. Needed with `packages`. |
| `packages` | The NuGet packages the C# code uses directly, each `"<id>/<version>"` with an exact version: no `13.*` and no ranges. IDs are compared without regard to case. |
| `lock` | The lock file, relative to the `*.rules` file, inside the workspace. Needed with `packages`, and only with them. |
| `source` | The service index of the NuGet v3 feed, `https://` only; `https://api.nuget.org/v3/index.json` by default. |

The SDK has an **identity**, which the fingerprint of every job that uses
it covers, so that those jobs run again when the SDK changes. The
identity is its version, its target framework and the content of the
files below the dotnet root. For an SDK in the Nix store, it is the names
of its store paths in place of the files' content. With packages, the
lock file's content is part of it too.

A job that uses the toolchain runs with a fixed environment:

- `DOTNET_ROOT` is set to the root as the job sees it.
- `DOTNET_CLI_TELEMETRY_OPTOUT=1` and `DOTNET_NOLOGO=1` are set.
- None of the machine's variables whose names start with `DOTNET_`,
  `NUGET_` or `MSBUILD` are passed on, so they can't change a build's
  result.

## The lock file

The toolchain's definition lists only the packages you use directly.
Each of them depends on others, and a build must use the same versions of
all of them every time. The **lock file** records that: every package of
the resolved dependency graph, with its version and the sha512 of its
`.nupkg`. You don't write it by hand. `jolt generate nuget.lock` resolves
the packages and writes the file, and you check it in with the workspace:

```console
$ jolt generate nuget.lock net8
net8: added Humanizer.Core 2.14.1
net8: wrote rules/nuget.lock: 1 packages
```

Without a toolchain's name, the command locks every dotnet toolchain of
the workspace's rules that sets packages.

How it resolves:

- It reads the feed's `.nuspec` files and version lists, and chooses one
  version of each package as NuGet does. If the definition lists the
  package, it is the version written there. Otherwise it is the highest
  of the lowest versions that the requested ranges allow.
- Of a `.nuspec`'s dependency groups, it applies the one of the nearest
  framework that is compatible with the toolchain's target framework.
- A version written in the definition that is above a range another
  package requests is a warning (NuGet's NU1608). Any other conflict is
  an error naming each range and the package that requests it.
- Every package must have assets for the target framework, or none at all
  in `lib/` and `ref/`.

The lock is written only when everything resolved, and then in one step.
It is canonical: locking the same definition against the same feed gives
the same file. The
[CLI reference](../reference/cli.md#jolt-generate-nugetlock) has the
details.

The lock holds:

- for each package of the graph, its ID as its `.nuspec` spells it, its
  normalized version, the sha512 of its `.nupkg` and the packages it
  depends on;
- the target framework, and a hash of the definition's packages.

The last two let Jolt tell when the lock no longer fits the definition.
Before a build that names the configuration, the client, the `jolt`
process you run, checks the lock. Each of these is an error that says to
run `jolt generate nuget.lock net8`:

- the lock is missing;
- the lock is stale, because the definition's packages or target
  framework changed since it was written;
- the lock isn't valid.

So run the command again whenever you change the toolchain's packages or
its target framework.

### Fetching the packages

The lock file names the packages, and a job fetches them. For each
configuration whose dotnet toolchain sets packages, Jolt runs one job,
`net8@linux-amd64 dotnet.packages`. It belongs to the toolchain, not to a
task. It fetches each `.nupkg` from the feed's package base address,
checks its sha512 against the lock, and extracts it.

The job fails for:

- a package whose hash differs from the lock's;
- a feed that answers 404;
- a `.nupkg` that isn't a valid zip, or that holds a path that is
  absolute, contains `..` or is a link.

Its fingerprint is the lock file's content alone. It is therefore found
in the cache, local or shared, while the lock is unchanged, whichever
feed the packages came from, and the packages are normally fetched once.

## Another feed in client.conf

A company often serves NuGet packages from a mirror of its own. Your
`client.conf`, your own settings file for Jolt
(`~/.config/jolt/client.conf`), can name the feed that every dotnet
toolchain fetches from, in place of the definitions' sources:

```jolt
nuget {
  source = "https://nuget.example.com/v3/index.json"
}
```

- The source must be `https://`. Anything else is an error naming
  `client.conf`, its line and the value, and no build starts.
- It changes no fingerprint: every package is checked against the lock's
  hash wherever it comes from.
- `jolt build -v` prints the source each toolchain uses, and where it is
  set.

A private feed needs a credential. It is an entry for the feed's host in
the `credentials` block of `client.conf`, or of `worker.conf` on the
workers that run the `dotnet.packages` job. Jolt sends it with the
requests to the source and to the package base address, from
`jolt generate nuget.lock` and from the job alike. A feed that answers
401 or 403 fails them, with an error naming the host. The credential's
value is never printed, logged or cached. See [Downloads](downloads.md)
for the entries.

## An SDK from a task

The SDK doesn't have to be installed on the machine: a task of your
workspace can provide it, as for C/C++ toolchains
([A toolchain from a task](configurations.md#a-toolchain-from-a-task)).
The definition sets `task` (and not `version`), and the task exports the
dotnet root, relative to its jobs' outputs:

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

Here the task `dotnet_sdk` uses `rule.tree` to copy the directory
`sdk/files`, an unpacked SDK, into the directory `tree` of its output. Its
`export toolchain` block says that the task provides a toolchain of kind
`dotnet` whose root is that directory.

The root must hold the `dotnet` program, one SDK, whose version is then
the toolchain's, and the targeting pack and the shared runtime of the
target framework. Otherwise the jobs that use the toolchain fail, with an
error naming the task and what is missing.

The identity of such a toolchain is its kind, its target framework and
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

The task `text` is a library. It compiles one source file into the
assembly `text.dll`, and names the NuGet package its code uses,
Humanizer.Core. The name has no version: the version comes from the
toolchain's lock.

The task `greeter` is a program. `requires = [text]` makes `text` its
dependency, so `Program.cs` compiles against `text.dll` and against
Humanizer, which `text` passes on to the tasks that require it.

The params are in the family `dotnet`. You set one in the rule's use
block by its short name, as above, or in the task body as
`dotnet.<param>` (`dotnet.sources` and so on), where it applies to every
dotnet rule the task uses
([How values reach rules](../language/data-flow.md)):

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

### The compile job

Each task gets a `dotnet.compile` job. It runs the SDK's C# compiler,
`csc.dll`, with the toolchain's `dotnet`. The compiler runs with
`-noconfig`, `-nostdlib`, `-deterministic`, a portable PDB (the debug
information) beside the assembly, and `-pathmap` for the job's
directories. The same inputs therefore give a byte-identical assembly and
PDB.

The assemblies it compiles against, its references, are:

- the targeting pack's reference assemblies;
- the assemblies of the dependencies' `dotnet` artifacts, the artifact a
  `rule.dotnet.library` task publishes;
- the compile assets of the NuGet packages of the task and of its
  dependencies, and of everything those packages depend on in the lock. A
  package's compile assets are the assemblies of its `ref/` folder, or
  else of its `lib/` folder, for the nearest compatible framework.

Analyzers and source generators run as part of the compile: the targeting
pack's, such as `System.Text.Json`'s, and the packages'
(`analyzers/dotnet/cs/`).

A compile error fails the job with csc's output.

### What a program publishes

`rule.dotnet.executable` also lays out a framework-dependent program: one
that needs a .NET runtime on the machine that runs it. It publishes two
artifacts:

- `lib` has a directory `greeter/` that holds the program's assembly, its
  PDB and its `.runtimeconfig.json`, the dependencies' assemblies and the
  packages' runtime assets.
- `bin` has a launcher, `greeter` (`greeter.cmd` for a configuration with
  `os = "windows"`). It runs `../lib/greeter/greeter.dll`, relative to
  itself, with `$DOTNET_ROOT/dotnet`, or with `dotnet` on `PATH` when
  `DOTNET_ROOT` isn't set.

Jolt places them at `.jolt/out/<config>/greeter/bin/` and `lib/`. Because
the launcher finds the assemblies relative to itself, it also runs when
you copy the contents of `bin` and `lib` to two sibling directories such
as `/usr/bin` and `/usr/lib`.

```console
$ jolt build greeter
$ DOTNET_ROOT=$(dirname $(readlink -f $(command -v dotnet))) .jolt/out/linux-amd64/greeter/bin/greeter ada
Hello, Ada!
```

The second command sets `DOTNET_ROOT` to the directory of the real
`dotnet` program, the dotnet root, and runs the launcher.

### Running the program in another task's job

Another task's job can run the program as a tool
(`tool greeter = task greeter`,
[Tools and host programs](../rules/tools-and-hosts.md)). That job then
gets:

- the dotnet toolchain of that configuration, with `DOTNET_ROOT` set;
- the program's `bin` and `lib` artifacts, side by side;
- the toolchain's identity in its fingerprint.

The launcher is a `/bin/sh` script, so such a job also runs the machine's
`/bin/sh`, which its fingerprint covers, as for rule.cmake's jobs.

### Errors

These are evaluation errors naming the task:

- a configuration without a dotnet toolchain;
- empty `sources`;
- a `nuget` entry that isn't a package of the lock. Add it to the
  toolchain's `packages` and run `jolt generate nuget.lock`;
- a `nullable` that isn't one of its four values;
- a resource outside `resource_root`;
- two tasks' assemblies that would get one file name in a program's
  `lib/<name>/`.

The example `examples/dotnet` shows a library with a NuGet package and a
program that uses it.
