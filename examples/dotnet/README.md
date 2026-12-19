# dotnet: a C# library with a NuGet package, and a program that uses it

The configuration names two toolchains, `["gcc", "net8"]` (DSL-005).
`rules/dotnet.rules` defines `net8`, the builtin `dotnet` (the .NET SDK of
the `dotnet` on `PATH`) of any version 8, for the target framework
`net8.0`, with the NuGet package Humanizer.Core 2.14.1 (DOTNET-001).
`rules/nuget.lock` pins it by the sha512 of its `.nupkg`; write it once,
and again after you change the toolchain's packages, with `jolt nuget
lock` (DOTNET-002), which reads nuget.org:

```sh
cd examples/dotnet
jolt generate nuget.lock net8
```

```text
net8: added Humanizer.Core 2.14.1
net8: wrote rules/nuget.lock: 1 packages
```

Check the lock in. Before a build, Jolt runs one job for the
configuration, `net8@linux-amd64 dotnet.packages`, which fetches the
package from nuget.org, checks its hash and extracts it; while the lock
doesn't change, it is found in the cache and nothing is fetched again.

- `text` is a library (`rule.dotnet.library`, DOTNET-003) whose
  `Words.Name` and `Words.Count` call Humanizer. It names the package in
  `nuget`; its `dotnet` artifact holds `text.dll` and `text.pdb`, and
  passes the package on to the tasks that require it.
- `greeter` is a program (`rule.dotnet.executable`) that requires `text`.
  Its compile job references `text.dll` and Humanizer's assembly; its
  `bin` artifact holds the launcher `greeter`, and its `lib` artifact
  `greeter/` with `greeter.dll`, its `greeter.runtimeconfig.json`,
  `text.dll` and `Humanizer.dll`, which the launcher finds as
  `../lib/greeter/`.

```sh
jolt build
DOTNET_ROOT=$(dirname "$(readlink -f "$(command -v dotnet)")") .jolt/out/linux-amd64/greeter/bin/greeter ada_lovelace alan_turing
```

```text
$ jolt build
succeeded toolchain.discover linux-amd64 dotnet (0.2 s)
succeeded index . (0.0 s)
succeeded net8@linux-amd64 dotnet.packages (0.3 s)
succeeded text@linux-amd64 dotnet.compile text.dll (1.7 s)
warning CS1701: Assuming assembly reference 'System.Runtime, Version=6.0.0.0, Culture=neutral, PublicKeyToken=b03f5f7f11d50a3a' used by 'Humanizer' matches identity 'System.Runtime, Version=8.0.0.0, Culture=neutral, PublicKeyToken=b03f5f7f11d50a3a' of 'System.Runtime', you may need to supply runtime policy
succeeded greeter@linux-amd64 dotnet.compile greeter.dll (2.3 s)
succeeded greeter@linux-amd64 dotnet.bin greeter (0.0 s)
build succeeded in 4.5 s
$ DOTNET_ROOT=... .jolt/out/linux-amd64/greeter/bin/greeter ada_lovelace alan_turing
Hello, Ada lovelace!
Hello, Alan turing!
Greeted two.
```

csc's warning CS1701 says that Humanizer's `net6.0` assembly was built
against .NET 6's `System.Runtime`; the .NET 8 runtime runs it.

After changing the version of a package in `rules/dotnet.rules`, run
`jolt generate nuget.lock net8` again: it prints each package it added,
removed or changed (`changed Humanizer.Core 2.14.1 -> <new version>`) and rewrites
the lock.

The launcher runs `$DOTNET_ROOT/dotnet`, or the `dotnet` on `PATH` when
`DOTNET_ROOT` is unset. The compile jobs run csc without network and
without the machine's NuGet cache, and the same sources give the same
`text.dll` and `greeter.dll` on every machine.
