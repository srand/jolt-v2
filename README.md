# Jolt

**The build tool for large, multi-language codebases. Sandboxed, cached and distributed, in one static binary.**

[![Build](https://github.com/srand/jolt-v2/actions/workflows/build.yml/badge.svg?branch=master)](https://github.com/srand/jolt-v2/actions/workflows/build.yml)
[![License: GPL v3](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)

[Getting started](https://srand.github.io/jolt-v2/getting-started/) ·
[Documentation](https://srand.github.io/jolt-v2/) ·
[Examples](examples/README.md)

A workspace with 2,000 recipes, 20,000 C++ sources and 60,000 headers. Nothing
has changed. How long does your build tool take to tell you so?

**Jolt takes 0.9 seconds.**
<sub>(on 8 CPUs of a laptop; [how it was measured](scripts/bench/BASELINE.md))</sub>

## Say what you want built

```hcl
# greet/jolt.build
task greet {
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp")
  cxx.headers = glob("include/**/*.h")
  export headers { incpaths = ["include"] }
}
```

```hcl
# hello/jolt.build
task hello {
  use rule.cxx.executable
  requires    = [greet]
  cxx.sources = ["main.cpp"]
}
```

That is the whole build description. `hello` gets `greet`'s include path and
links its library because it requires it. You never write `-I` or `-l`.

```console
$ jolt build hello
succeeded greet@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.2 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.2 s)
succeeded greet@linux-amd64-gcc cxx.archive libgreet.a (0.0 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.9 s
```

Look at the order: `hello` compiled *before* `greet` was finished. Compiling
needs a library's headers, not the library, so Jolt doesn't wait for it.

## Why Jolt

**Nothing is built twice.** Every compile, link, download and test run is
cached under a hash of everything that influenced it: sources, flags,
toolchain, dependencies. Switch branches, open a second checkout or share a
cache with your team, and finished work stays finished.

**You can trust the cache.** Every command runs in a sandbox. It sees the
inputs it declared, writes to its own output directory and has no network.
`jolt build --audit` names anything a job reached for without declaring it.

**No waiting at task boundaries.** Jolt schedules individual jobs, not whole
libraries. Work starts the moment its own inputs exist, however deep the
dependency graph is.

**Your whole stack in one graph.** Generate code from a `.proto`, compile it
into C++, Go and Rust, test it, and pack the result into a container image,
in one build with one cache.

**Recipes that can't surprise you.** A small typed language with no clock, no
network, no environment and no unbounded loops. A recipe means the same thing
on every machine, and mistakes are reported with file, line and column.

**From laptop to cluster with one flag.** `jolt build --remote`. The client,
scheduler, shared cache and workers are all the same binary.

## Batteries included

| | |
| --- | --- |
| **Languages** | C and C++ (gcc, clang, msvc), Rust, Go, Zig, Java, C#, Python, Node.js, Perl |
| **Existing projects** | CMake, Meson, Ninja, Autotools. CMake, Meson and Ninja builds become one cached job per build edge |
| **Code generation** | Protocol Buffers with gRPC, FlatBuffers |
| **Testing** | googletest, pytest, JUnit, Vitest, `go test`, `cargo test`, with JUnit reports and coverage |
| **Code quality** | clang-tidy, and any linter or formatter as cached jobs |
| **Packaging** | Container images without a Docker daemon, Helm, Kustomize, archives, SBOMs |
| **Downloads** | HTTP, Git and GitHub releases, pinned by hash or commit |
| **Editors** | Language server, VS Code extension, `compile_commands.json` for clangd |

Something missing? [Write a rule](https://srand.github.io/jolt-v2/rules/writing-rules/)
in the same language. It gets the same sandbox, cache and cluster as the
builtin ones.

## A build cluster in two commands

On one Linux machine:

```sh
jolt cluster init      # prints a join string for each role
```

On every worker, developer and CI machine:

```sh
jolt cluster join      # paste the join string
```

Then add `--remote` to your builds. Every connection uses TLS and every machine
has a token of its own, with no certificates to make by hand. On Kubernetes,
there is a [Helm chart](docs/deploy.md).

## Try it

Install the newest release on Linux (x86-64) or macOS (Apple silicon):

```sh
curl -fsSL https://srand.github.io/jolt-v2/install.sh | sh
```

or on Windows (x86-64), in PowerShell:

```powershell
irm https://srand.github.io/jolt-v2/install.ps1 | iex
```

[Install Jolt](https://srand.github.io/jolt-v2/getting-started/#install-jolt)
says where it goes, how to choose a version and how to install by hand. Then
build your first workspace, for which you only need gcc, on Linux:

```sh
git clone https://github.com/srand/jolt-v2.git
cd jolt-v2/examples/tutorial/getting-started
jolt
.jolt/out/linux-amd64-gcc/hello/bin/hello Jolt
```

From there, the [tutorial](https://srand.github.io/jolt-v2/getting-started/)
grows that same example one feature at a time.

To build Jolt from source, you need x86-64 Linux and
[Nix](https://nixos.org/download/):

```sh
git submodule update --init
nix-shell --run 'cmake -S . -B build/cmake -G Ninja -DJOLT_BUILD_TESTS=OFF && cmake --build build/cmake --target jolt'
```

The first `nix-shell` compiles GCC 16, which takes an hour or more, once. The
result, `build/cmake/jolt`, is a single static binary.

## Status

| | |
| --- | --- |
| **Linux x86-64** | Works: client, workers, scheduler and shared cache. More than 5,000 tests run on every push |
| **Windows** | In progress: the client cross-compiles, but isn't ready for use ([details](docs/windows-port.md)) |
| **macOS** | Planned |

Jolt is the successor to the Python-based [Jolt](https://github.com/srand/jolt).
It is a redesign and doesn't run the old Python recipes.

## Contributing

Jolt is an AI-first project: people contribute
[requirements](requirements/README.md), and a coding agent writes the code from
them. Pull requests with code are not accepted;
[`CONTRIBUTING.md`](CONTRIBUTING.md) explains how to propose a requirement. Bug
reports and questions are welcome in the
[issues](https://github.com/srand/jolt-v2/issues). [`AGENTS.md`](AGENTS.md)
explains how to build and test Jolt.

## License

[GPL-3.0-or-later](LICENSE)
