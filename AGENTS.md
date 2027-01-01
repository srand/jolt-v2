# Project instructions

These instructions apply to every coding agent working in this repository
(Codex, Claude Code, GitHub Copilot, and others). `CLAUDE.md` and
`.github/copilot-instructions.md` defer to this file.

## Project

**Jolt** is the successor that
replaces legacy Jolt, the Python build tool in `~/git/jolt`. Recipes are
written in a domain-specific language (`jolt.build` files, with
`jolt.workspace` marking the workspace root), and every step of a build,
from finding recipes to running compilers, is a job that can be distributed
to a build cluster. Jolt is C++26 on the go++ framework (`~/git/go++`),
compiled with GCC 16. The client and workers run on Linux, macOS and Windows;
the scheduler and shared cache run on Linux.

The go-jolt prototype (`~/git/go-jolt`) is only a prototype: do not infer
design, syntax or behavior from it. See `requirements/product/vision.md` for
scope and `requirements/architecture/` for constraints and decisions.

## Commands

<!-- Keep these in sync with requirements/verification/quality_gates.yaml. -->

Jolt is built with legacy Jolt (ADR-0002) through `build.jolt`, which
includes go++'s `build.jolt` from the submodule `third_party/go++` (run
`git submodule update --init` after cloning). Both builds run inside the Nix
shell of `shell.nix` and compile with its GCC 16 (ADR-0015); legacy Jolt
doesn't build GCC. That GCC targets musl, and both builds link the jolt
binary and the test program fully statically (`-static`, ADR-0016): one
executable with no dynamic dependencies. On x86-64 Linux both programs
define memcpy, memmove and memcmp themselves (`src/mem/fast.cpp`, ADR-0016),
in place of musl's; its tests are `MemFast.*`. The first `nix-shell` on a machine
builds GCC and the musl libraries from source (an hour or more, once per
nixpkgs pin). In the shell, legacy Jolt's compiles go through ccache
(build.jolt puts the shell's ccache masquerade directory `JOLT_CCACHE_BIN` first on PATH; one cache in `~/.cache/ccache` for every checkout and
worktree, ADR-0015), so a rebuild under another salt (`-s`) or in another
worktree mostly hits the cache; `ccache -s` shows the hit rate. Legacy Jolt is the Python package `python3 -m jolt`
(`jolt` on PATH may be the new Jolt). The C++ of
requirements/contracts/scheduler.proto and cache.proto is generated at build
time with the machine's `protoc` (3.15 or later, on PATH) and go++'s
protoc-gen-gopp (ADR-0010).

```sh
aint check                                                  # requirements workspace consistency (gate SPEC-CHECK)
nix-shell --run 'python3 -m jolt build jolt/tests'          # build the library and the test program (gate BUILD)
nix-shell --run 'python3 -m jolt build test'                # build and run the unit tests (gate UNIT-TESTS)
nix-shell --run "python3 -m jolt build test:filter='DSL001*'"  # run a subset (googletest filter)
# lint: compiler warnings are errors: -Wall -Wextra -pedantic -Werror (part of BUILD)
python3 scripts/check_gopp_only.py                          # the ADR-0021 check alone (part of BUILD)
```

The legacy `test` task runs the test program with the Nix shell's `PATH`,
`PKG_CONFIG_PATH`, `CMAKE_PREFIX_PATH` and `ACLOCAL_PATH` (build.jolt),
not with the directories legacy Jolt adds for the requirements' artifacts
(go++'s OpenSSL 4.1.0, zlib, CMake...): the tests find host programs,
pkg-config modules and CMake packages as the shell provides them. It also
sets `JOLT_TEST_GOPP` to its go++ artifact (`include/` and
`lib/libgopp.a`), the prebuilt go++ that the test of CXX-018 S01 builds a
go++ program with; that test skips without it. With the new Jolt,
`jolt.verify` gets it from the task `jolt.test_gopp` (`export env`); to run
it with the test program directly, build `jolt.test_gopp` too and set
`JOLT_TEST_GOPP=$PWD/.jolt/out/linux-amd64-gcc/jolt.test_gopp/tree`.

The ADR-0021 check (`scripts/check_gopp_only.py`) fails the build when a
C++ file of `src/`, `tests/` or `cmd/` reaches the OS other than through go++ or
blocks its thread: `<filesystem>`, `<fstream>`, `<thread>` and the like,
`std::filesystem`, iostreams on files and the terminal, `std::thread` and
`std::mutex`, C stdio and direct libc and POSIX calls (`::open(`,
`::stat(`, `fork(`, ...), and `std::chrono::steady_clock`, which is the wall
clock with Homebrew's GCC (`util::SteadyClock` replaces it). Comments and string literals don't count. It
checks the sources the builds compile and the headers they include, and
skips the files on `scripts/gopp_only_allowlist.txt`, those not yet
migrated. That list only shrinks: a new file is never added to it, and the
check fails when a listed file no longer has a violation, until its line is
removed (`python3 scripts/check_gopp_only.py --shrink`). `--all` also
prints the violations of the listed files. The legacy build runs it in the
task `jolt/gopp-only`, which `jolt/tests` requires; the new Jolt in
`jolt.check`, `jolt.tests` and `jolt.verify` (`rule.gopp_only.check` in
`rules/jolt.rules`). Its own tests: `python3 -m unittest discover -s
scripts -p 'test_*.py'`.

The tutorial (docs/getting-started.md and the pages of the section
"Language tutorial" in mkdocs.yml) builds one example workspace page by
page, and `examples/tutorial/<page>/` holds the workspace as each page
leaves it (DOCS-003). `scripts/check_tutorial.py` fails the build, naming
the page and the line of the block, when a page and its directory
disagree. On a page, a line ``**`<path>`**`` before a fenced block says
that the block is that file of the workspace, whole; with ` (part)` after
it, a run of the file's lines; with ` (removed)`, and no block, that the
page removes the file. A `console` block is a session on the example:
`$ ` starts a command, the lines after it are what it prints, and a line
`...` stands for any lines. Recipe text without such a line before it
isn't part of the workspace. With `--jolt <program>` the check also
follows the tutorial with that jolt in a scratch workspace: it makes each
page's changes, runs its commands and compares what they print (apart
from durations, fingerprints, the workspace's path and the order of
concurrent jobs' lines), and builds each directory. The legacy build runs
that in the task `jolt/tutorial`, with the client it built (`jolt`), which
`jolt/tests` requires; the new Jolt runs the comparison of blocks and
files in `jolt.check`, `jolt.tests` and `jolt.verify`
(`rule.tutorial.check` in `rules/jolt.rules`). After changing a tutorial
page or the example, change the directories of that page and of every
later page that has the file, then run
`python3 scripts/check_tutorial.py --jolt artifacts/jolt/bin/jolt`; add
`--record` to rewrite the pages' sessions with what the commands print
now, and read the difference before committing it. Its tests are
`scripts/test_check_tutorial.py`.

Jolt is also built with the new Jolt, in parallel with the legacy build:
`jolt.workspace`, `jolt.build` and `third_party/jolt.build` describe the same
build. go++ is an included workspace (DSL-022) with its own `jolt.workspace`
and `jolt.build`, and its system libraries OpenSSL, zlib, liburing,
libstdc++exp and the codecs libzstd, liblz4, liblzma and libbz2 in its
`rules/system.rules`; googletest and mimalloc are
Jolt's (`rules/system.rules`, DSL-018). `shell.nix` provides GCC 16 for
musl and those libraries as static musl libraries (CXX-005), among them
mimalloc, which Jolt's programs link in place of musl's malloc (ADR-0016),
plus cmake, ninja, make and meson for the tests of rule.cmake and
rule.meson (CMAKE-001, MESON-001), autoconf, automake, libtool, m4 and
perl for the tests of rule.autotools (AUTOTOOLS-001) and of the perl
toolchain (PERL-001), git and git-lfs for the tests of
rule.git (DOWNLOAD-002), rustc (with the standard libraries of the gnu and
musl targets, and the llvm-profdata and llvm-cov of LLVM 23 in its
sysroot's `lib/rustlib/x86_64-unknown-linux-gnu/bin`, as rustup's
llvm-tools component puts them, for Rust coverage, COVERAGE-001) with its rustdoc, cargo and a glibc gcc as
`x86_64-unknown-linux-gnu-gcc` and `x86_64-unknown-linux-gnu-g++` for
the tests of the Rust rules (RUST-001; a workspace that builds for musl
names that gcc with `host_toolchain`, as rustc's host triple is gnu's, so
that it links build scripts and procedural macros, DSL-011), go for the
tests of the Go rules and the Go end-to-end tests of the protobuf and
FlatBuffers rules (GO-001, PROTO-002, FLATBUF-001), zig 0.14 for the tests of
the Zig rules (ZIG-001, ZIG-002), a JDK 21 (javac, java and jar) for the
tests of the java toolchain and the Java rules (JAVA-001, JAVA-003,
JAVA-004) and the JUnit console launcher's jar
(`JOLT_TEST_JAVA_JUNIT`), which the tests of rule.java.test serve from
their Maven repository, the .NET 8 SDK (`dotnet`) for the tests of the
dotnet toolchain, `jolt generate nuget.lock` and the .NET rules
(DOTNET-001 to DOTNET-003; the tests serve their own NuGet feed and
compile their packages' assemblies with it), Node.js 22 (`node` and
`npm`) for the tests of the node toolchain and the npm rules (NODE-001 to
NODE-003; the tests serve their own npm registry) and the tarballs that
`tests/node/vitest/package-lock.json` locks (`JOLT_TEST_NODE_VITEST`),
which the Vitest test serves from it, and protoc (the builtin host
program of rule.protobuf.cxx, which `rules/jolt.rules` uses too),
grpc_cpp_plugin, protoc-gen-go, protoc-gen-go-grpc, protoc-gen-prost,
protoc-gen-tonic and flatc (the builtin host program of the FlatBuffers
rules), which are glibc programs from the binary cache; for the
tests of the protobuf rules (PROTO-001, PROTO-002, PROTO-003) also static
musl protobuf and gRPC, on `PKG_CONFIG_PATH`, the Go protobuf runtime's
source (`JOLT_TEST_GO_PROTOBUF`) and the crates of the Rust protobuf runtime
prost that `tests/protobuf/prost/Cargo.lock` locks
(`JOLT_TEST_RUST_PROST`); for the tests of the FlatBuffers rules
(FLATBUF-001) the FlatBuffers headers (a pkg-config module `flatbuffers`),
the Go runtime's source (`JOLT_TEST_GO_FLATBUFFERS`) and the crates that
`tests/flatbuffers/crate/Cargo.lock` locks (`JOLT_TEST_RUST_FLATBUFFERS`);
for the tests of the python toolchain's packages and rule.pytest
(PYTHON-001, PYTHON-002) the wheels of pytest and the packages it
requires, fetched from PyPI by their hashes (`JOLT_TEST_PYTHON_PYTEST`),
which the tests serve from their package index; for the tests of
rule.mkdocs (DOCS-001) the wheels of MkDocs and the packages it requires,
MarkupSafe's and PyYAML's for CPython 3.12 to 3.14, fetched the same way
(`JOLT_TEST_PYTHON_MKDOCS`); for the tests of rule.doxygen (DOCS-002)
doxygen and graphviz's dot; for the tests of the Kubernetes rules
(K8S-002, K8S-003) helm and kustomize; for the tests of an msvc
toolchain from a task (DSL-016, CXX-004, CXX-017) LLVM's clang-cl,
lld-link, llvm-lib and llvm-rc (by those names only, so that no clang on PATH becomes the builtin
clang toolchain) and the msvc CRT and Windows SDK for x64 that xwin
downloads from Microsoft, pinned by `nix/vs17-channel.json`, the versions
and a fixed output hash, and trimmed to the headers and the import
libraries of the DLL runtime (`JOLT_TEST_XWIN`): building the shell accepts
Microsoft's license for them (development use only, not redistributed); for
the tests of rule.cxx.tidy (CXX-010) the clang-tidy of that same LLVM, which
they find on PATH as the gcc toolchain's; for the tests of rule.lint
(LINT-001) the clang-format of that same LLVM, ShellCheck, Ruff and
rustfmt (gofmt is go's); for the tests of rule.git over
ssh (DOWNLOAD-003) OpenSSH's ssh, sshd and ssh-keygen; the
legacy build stays the reference for the gates. `jolt.workspace` names
`shell.nix` (`nix { shell = "shell.nix" }`, DIST-005), so the new Jolt dumps
that shell itself (`nix-shell --pure`, kept in the local cache under the
shell's derivation path) and resolves gcc, protoc and the libraries through
it: `jolt build` works the same inside nix-shell and from a plain terminal
with Nix on PATH. The shell therefore provides every host program
`jolt.verify` grants with `use host.<name>`, nix-store included; its shellHook
appends python3 to the end of PATH, so that in nix-shell the machine's
python3, which legacy Jolt (`python3 -m jolt`) runs on, stays ahead of it.

```sh
nix-shell --run 'python3 -m jolt build jolt'       # legacy Jolt builds the new jolt: artifacts/jolt/bin/jolt
artifacts/jolt/bin/jolt build jolt.cli jolt.tests  # inside nix-shell or not
nix-shell --run .jolt/out/linux-amd64-gcc/jolt.tests/bin/jolt.tests
nix-shell --run 'artifacts/jolt/bin/jolt build jolt.verify'   # the unit tests as a sandboxed job
nix-shell --run "artifacts/jolt/bin/jolt build jolt.verify:filter='DSL001*'"
nix-shell --run "artifacts/jolt/bin/jolt build \"jolt.verify:filter='DSL001*:DSL004*'\""  # a value with ':' is quoted inside the request (DSL-004)
nix-shell --run 'artifacts/jolt/bin/jolt build -j 4 jolt.verify'   # at most 4 CPUs for this build (ENGINE-005)
```

`-j <n>` (`--jobs`) limits one build's jobs on this machine to n CPUs, on
top of the machine-wide CPU limit; use it to keep a build from taking the
whole machine when others share it.

A build keeps each task instance's evaluation in the local cache
(`kept/`, ENGINE-020, ADR-0025) and uses it while what the evaluation read
is unchanged (`jolt inspect`, `jolt list` and `jolt lsp` use none and
keep none). `--evaluate` (on `jolt build` and `jolt generate`) uses none; `-vv` says for each task instance whether its kept
evaluation is used, or what changed; `JOLT_CHECK_KEPT=1` evaluates anyway
and fails the command when a kept evaluation differs from evaluating. Run
the test suites of a change to evaluation with `JOLT_CHECK_KEPT=1` too.
A build also keeps each compile's fingerprint there (IDENT-004), under a
key of the compile's influences and one hash of its candidate headers'
contents, and uses it in place of matching include records; the same
variable computes the fingerprint anyway and fails the build when they
differ. A task instance whose jobs are all C++ compiles, archives and
links also keeps their fingerprints together (IDENT-005), with a record of
what their lookups read, and a later build gives its jobs those
fingerprints without a lookup while the record matches; `-vv` says whether
they are used, and the variable looks the jobs up anyway and fails the
build when a fingerprint differs. Run the suites of a change to
fingerprints or lookups with it too.

A build checks its jobs for sandbox violations only when it audits
(SANDBOX-011): `jolt build --audit` (and `jolt monitor --audit`), or
`audit = true` in the workspace block of `jolt.workspace`, which
`--no-audit` turns off for one build. Without, what a job reaches for
without declaring it is hidden or refused all the same, and not reported.
The test program's builds audit unless a test says (`tests/main.cpp`), so
that a builtin rule whose job reaches for something undeclared fails its
tests; with `JOLT_TEST_AUDIT=0` they run as jolt's do, without, and the
tests that expect a violation ask for an audit themselves. Run the suites
of a change to the sandbox or to what a rule's jobs read both ways.

The Windows port (docs/windows-port.md) cross-compiles with the new Jolt
for the configuration `windows-amd64-gcc` (go++'s MinGW-w64 GCC 16, which
shell.nix adds only with `JOLT_WINDOWS=1`) and runs the test program
under wine from go++'s `nix/windows.nix` shell (give the scope 12G):

```sh
JOLT_WINDOWS=1 artifacts/jolt/bin/jolt build -j 6 jolt.cli@windows-amd64-gcc jolt.tests@windows-amd64-gcc
nix-shell third_party/go++/nix/windows.nix --run 'wine .jolt/out/windows-amd64-gcc/jolt.tests/bin/jolt.tests.exe --gtest_brief=1'
```

The macOS port (docs/macos-port.md) builds with CMake (ADR-0026) and
Homebrew's GCC 16 on GitHub's Apple silicon runners, which also run the
tests: `.github/workflows/macos.yml`, on every push to master and to a
branch named `macos-*` (a push cancels the branch's run in progress). It is
not a gate. Jobs run there in a Seatbelt sandbox (`src/sandbox/darwin.cpp`;
what it decides is in `darwin_plan.cpp`, which Linux tests too). Tests that
are known to fail on macOS go on `scripts/macos_known_failures.txt`, which
works as Windows' list does. A test that fails because macOS left a
denial out of its log, with an audit's "build it again", runs again, up to three times.
The scheduler and the shared cache are Linux's only: on macOS the tests run
them within the test program, and their commands refuse. The workflow also
runs `scripts/macos_cluster.sh`, a cluster of a Linux virtual machine and the
Mac, with the newest Linux client `build.yml` made of the branch, or else of
master. `gh workflow run macos.yml --ref <branch> -f filter='ClusterTest.*'`
runs a part of the tests, and each run offers its client for download as
`jolt-macos-arm64`. `.github/actions/macos-client` builds that client, which
`release.yml` publishes too, with every library that isn't macOS' own linked
statically, and checks it with `scripts/macos_standalone.sh`, which moves
Homebrew aside: run that script on a runner only. And
`JOLT_VM_ACCEL=kvm JOLT_HERE=linux scripts/macos_cluster.sh <jolt> <jolt> <dir>`
tries the script on Linux (with QEMU, about a minute).

Jolt and go++ also build with CMake (ADR-0026): `CMakeLists.txt`,
and `third_party/go++/CMakeLists.txt` with `cmake/`, which Jolt's includes
with `add_subdirectory`. It is an additional build for those who have
neither Jolt, not a gate and not what a change is verified with: it
doesn't run the ADR-0021 check or the tutorial's. It builds no dependency,
and finds the libraries where the compiler of the Nix shell finds them, so
it runs in that shell, with its cmake and ninja. It compiles what
`jolt.build` compiles, with its flags (go++ with `-g` too, as go++'s
`build.jolt`), and finds the sources by the same patterns: a new source
file needs no change to it, a new go++ library, system library, generated
file or platform condition does. Its build directory goes under `build/`,
which git ignores and `jolt.workspace` excludes.

```sh
nix-shell --run 'cmake -S . -B build/cmake -G Ninja -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache'
nix-shell --run 'cmake --build build/cmake -j 6'              # build/cmake/jolt and build/cmake/jolt.tests
nix-shell --run 'cmake --build build/cmake -j 6 --target jolt'   # the client alone (or configure with -DJOLT_BUILD_TESTS=OFF)
nix-shell --run "build/cmake/jolt.tests --gtest_brief=1 --gtest_filter='DSL001*'"
nix-shell --run 'ctest --test-dir build/cmake --output-on-failure'   # the whole test program, as one test (-DJOLT_TEST_FILTER='DSL001*' at configure time: a subset)
# go++ on its own, with its test program gopp_tests:
nix-shell --run 'cmake -S third_party/go++ -B build/cmake-gopp -G Ninja && cmake --build build/cmake-gopp -j 6 && ctest --test-dir build/cmake-gopp --output-on-failure'
```

The compiler launcher is optional: it compiles through the shell's ccache,
as the legacy build does. The CMake build doesn't set `JOLT_TEST_GOPP`:
the test of CXX-018 S01 skips unless it names a prebuilt go++, such as the
prefix `cmake --install build/cmake-gopp --prefix <dir>` makes.

GitHub Actions (`.github/workflows`) build and test every push (`build.yml`),
publish the documentation (`docs.yml`) and the container image (`image.yml`),
and release the client as static binaries for Linux and Windows, and for
macOS as one that needs only macOS (`release.yml`). They run on GitHub-hosted runners, which can't build the Nix
shell (GCC 16 from source takes more than the six hours a job gets), so
they import it (`.github/actions/ci-shell`): `scripts/ci-shell.sh` exports
the shell, with and without `JOLT_WINDOWS=1`, from the Nix store of a
machine that has built it, and uploads it as the assets of a GitHub release
`ci-shell-<id>`, which `ci/shell` names, with the hashes of its parts. After
a change to `shell.nix` or to a file it names (`nix/`,
`third_party/go++/nix/`, the lock files under `tests/`), run the script and
commit `ci/shell` with the change: the workflows fail when the archive
lacks a store path of their checkout's shell. The archive is public, so it
leaves out the msvc CRT and the Windows SDK (`JOLT_TEST_XWIN`), which a
runner downloads from Microsoft itself, as building the shell does.

```sh
scripts/ci-shell.sh                              # export the shell, upload it, name it in ci/shell (needs gh, zstd, 3 GB under build/)
gh workflow run release.yml                      # release <year>.<month>.<patch>, the month's next patch
gh workflow run release.yml -f version=2026.12.3 # release that version
gh workflow run release.yml -f publish=false     # a rehearsal: build, check and package, publish nothing
```

`build.yml` bootstraps a client with CMake, builds `jolt.cli`, `jolt.check`,
`jolt.tests` and `jolt.test_gopp` with it, runs the scripts' tests, follows
the tutorial with the built client and runs the test program inside the Nix
shell, as the gate UNIT-TESTS does. It is not a gate: the gates stay the legacy build's, and `aint
check` doesn't run there but in `requirements.yml`, on every pull request and
every push to master, with the aint release that it pins. Pull requests from
others may only change `requirements/` (`CONTRIBUTING.md`). Beside the job
that does this, one cross-compiles `jolt.cli` and
`jolt.tests` for `windows-amd64-gcc` (MSVC can't compile Jolt: ADR-0001),
and a Windows runner runs that test program with
`scripts/windows_tests.py`, each suite in a process of its own. Tests that
are known to fail on Windows go on `scripts/windows_known_failures.txt`:
they run, and the job fails when another test fails or when one listed by
its full name passes, whose line is then removed. Each run offers the
clients it built for download, as its artifacts `jolt-linux-amd64` and
`jolt-windows-amd64`.

`docs.yml` publishes the user documentation to GitHub Pages on a push to
`master` that changes `docs/` or `mkdocs.yml` (`mkdocs build --strict`;
`docs/requirements.txt` pins the theme). `image.yml` pushes Jolt's image to
`ghcr.io/srand/jolt:<version>` from the release's tag: `release.yml` calls
it, and it can be started by hand for a released version. It is the only
place that runs `jolt.image.release`; nothing publishes the chart yet.

The install scripts `docs/install.sh` (Linux and macOS) and
`docs/install.ps1` (Windows) install a release's client (DIST-011). They are
published with the documentation, which copies them as they are, so a change
to them is live as soon as it is on `master`, for every user who installs
Jolt. `install.sh` holds its own copy of `packaging/apparmor/jolt`, which a
test compares. Their tests are `scripts/test_install.py`, with a release made
by the test; on a branch that changes them, `install.yml` also installs real
releases on Ubuntu, macOS and Windows runners. They depend on the names of a
release's files and on the format of `SHA256SUMS`, which `release.yml` makes.

`release.yml` is started by hand, on a commit
`build.yml` has passed: it builds `jolt.cli` and
`jolt.cli@windows-amd64-gcc`, checks that both are static (the Windows
binary imports system DLLs only) and publishes the GitHub release
`v<version>` of the commit with `jolt-<version>-linux-amd64.tar.gz`,
`jolt-<version>-windows-amd64.zip`, `jolt-<version>-macos-arm64.tar.gz`,
which a job on a Mac builds first, and `SHA256SUMS`. A version is
`<year>.<month>.<patch>`, `2026.12.0`: the release's year and month (UTC,
the month without a leading zero) and a patch that counts the month's
releases from 0. The binaries don't carry it: `JoltVersion`
(`src/cli/scheduler.hpp`) is still `0.0.0-dev` (the open question of
DIST-004).

Jolt's container image and Helm chart (DIST-009, DIST-010, docs/deploy.md)
are built by the new Jolt only, from `deploy/jolt.build`; the image's CA
bundle is nixpkgs' cacert, which shell.nix names in `JOLT_CA_BUNDLE`, and
the chart's tests validate it against the Kubernetes 1.33 schemas and
cert-manager's CRDs that shell.nix pins (`JOLT_TEST_K8S_SCHEMAS`,
`JOLT_TEST_CERT_MANAGER_CRDS`, which jolt.verify's `env` passes). Never run
the release tasks outside a release: they push to ghcr.io.

```sh
artifacts/jolt/bin/jolt build jolt.image:revision=$(git rev-parse HEAD)
artifacts/jolt/bin/jolt build jolt.image.release:version=<v>,revision=$(git rev-parse HEAD)
artifacts/jolt/bin/jolt build jolt.chart.release:version=<v>
```

While working on a change, build and test with the new Jolt: it caches each
compile, in a cache every checkout and worktree shares, so a change rebuilds
only what it touches (measured: one changed source, 26 to 41 s, against
several minutes for the legacy build, which rebuilds a whole task). Use a
jolt binary that understands the recipes of the checkout: the main checkout's
`artifacts/jolt/bin/jolt`, or, on a branch that changes the recipe language
or the builtin rules, one built from that branch with the legacy build
first. On a branch, run only the test suites relevant to the change
(`--gtest_filter` on the requirement IDs and areas it touches). The legacy
build and the full suite, which remain the gates, run on the integration
branch after the branches are merged, inside nix-shell.

`jolt.verify` runs the test program with `rule.googletest.run` (CXX-007)
in a job's sandbox, and leaves its JUnit report in
`.jolt/out/linux-amd64-gcc/jolt.verify/report/jolt.tests.xml` (with a
filter, in `jolt.verify+filter=DSL001%2A/` and so on). The tests use
nothing of the machine but the host programs its use block grants with
`use host.<name>` (DSL-015; defined in `rules/jolt.rules` and builtin): `sh`, `nix-store`, which reads
the Nix store's database read-only, and cmake, ctest, ninja, make, meson and
python3, which the tests of rule.cmake and rule.meson build projects with
(and of rule.cmake.test and rule.meson.test run their tests with,
CMAKE-003, MESON-003),
and autoreconf, autoconf, autoheader, autom4te, aclocal, automake,
libtoolize and m4, which the tests of rule.autotools generate
configure scripts with, and perl (defined in `rules/jolt.rules`), the
builtin perl toolchain those tests and the tests of the perl toolchain
(PERL-001) run, and cat, find, diff, sed, grep and awk, which put
the shell's coreutils, findutils, diffutils, sed, grep and gawk on the
PATH of rule.autotools's jobs in those tests (AUTOTOOLS-001), and git and git-lfs, which the tests of rule.git check out and serve
repositories with, and rustc, cargo and x86_64-unknown-linux-gnu-gcc, which
the tests of the Rust rules build with, and go, which the tests of the Go
rules and the Go tests of the protobuf and FlatBuffers rules build with,
and zig, which the tests of the Zig rules build with (ZIG-001, ZIG-002),
and javac (defined in `rules/jolt.rules`), whose JDK the tests of the
Java rules compile and run with (JAVA-001, JAVA-003, JAVA-004), and
dotnet (defined in `rules/jolt.rules`), which the tests of the dotnet
toolchain and the .NET rules build with (DOTNET-001 to DOTNET-003), and
node and npm (defined in `rules/jolt.rules`), which the tests of the node
toolchain and the npm rules run (NODE-001 to NODE-003), and
protoc, grpc_cpp_plugin,
protoc-gen-go, protoc-gen-go-grpc, protoc-gen-prost and protoc-gen-tonic,
which the tests of the protobuf rules generate code with, and flatc, which
the tests of the FlatBuffers rules generate code with, and clang-cl,
lld-link, llvm-lib and llvm-rc, which the tests of an msvc toolchain from a task copy
into its toolchain task's tree, and clang-tidy, which the tests of
rule.cxx.tidy run (CXX-010), and clang-format, shellcheck, ruff, gofmt
and rustfmt (defined in `rules/jolt.rules`, and builtin), which the tests
of rule.lint run (LINT-001), and doxygen and dot (defined in
`rules/jolt.rules`), which the tests of rule.doxygen run (DOCS-002),
and ssh, sshd and ssh-keygen (defined in `rules/jolt.rules`), with which
the tests of rule.git over ssh serve and fetch repositories (DOWNLOAD-003),
and helm and kustomize (builtin), which the tests of
rule.helm.template and rule.kustomize.build run (K8S-002, K8S-003).
Anything else a test runs is the test
program itself (`tests/sandbox/helper.hpp`), so tests use C++ (and go++)
rather than external tools. Its `env` passes shell.nix's
`PKG_CONFIG_PATH` (the static protobuf, gRPC and FlatBuffers libraries the
C++ tests of those rules compile and link with), `JOLT_TEST_GO_PROTOBUF`,
`JOLT_TEST_RUST_PROST`, `JOLT_TEST_GO_FLATBUFFERS`,
`JOLT_TEST_RUST_FLATBUFFERS` (and the two `_VERSION`s) and
`JOLT_TEST_PYTHON_PYTEST`, `JOLT_TEST_PYTHON_MKDOCS`, `JOLT_TEST_JAVA_JUNIT`, `JOLT_TEST_NODE_VITEST` and `JOLT_TEST_XWIN` from the client's
environment into the job, so that the end-to-end tests of the protobuf and
FlatBuffers rules, of rule.pytest, rule.mkdocs, rule.java.test, Vitest and of msvc run there: run it inside nix-shell, or they skip.
It also requires `jolt.test_gopp`, go++'s headers and archive, whose
`export env` gives its job `JOLT_TEST_GOPP` (CXX-018 S01).

`scripts/servers.sh up|down|status` runs a test scheduler and shared cache
on another Linux machine over ssh (`JOLT_SERVERS_SSH`, default `mac`): it
copies `artifacts/jolt/bin/jolt`, and keeps a test CA, tokens and a
`worker.conf` in `~/.local/state/jolt-servers/<host>`. Where AppArmor
restricts user namespaces (Ubuntu 23.10 and newer), the host's worker needs
Jolt's AppArmor profile (`packaging/apparmor/jolt`, ADR-0008) for its jolt;
without it `up` leaves the profile in `~/jolt-servers/apparmor-jolt`,
prints the sudo command that installs it, and starts no worker.

The VS Code extension is in `editors/vscode` (IDE-001, ADR-0012); it runs the
installed `jolt lsp`. Package it with `npm install && npx @vscode/vsce package`
in that directory. Its build tasks (IDE-003) and compilation database upkeep
(IDE-004) have node tests there: `npm
test` (unit), and `JOLT_TEST_JOLT=<jolt> nix-shell ../../shell.nix --run
'node --test test/acceptance.test.js'` (the scenarios against that jolt).

Sources are in `src/<area>/`, tests in `tests/<area>/`. Tests for a scenario
are named after its ID, for example `TEST(DSL001, S02_SyntaxErrorNamesFileLineColumn)`.

Before writing a small helper, look where the shared ones are: `src/util/`
(files, text, errors, exit codes, redaction, the steady clock), `src/cxx/fields.hpp` (a
primitive's field declarations, field access and command arguments),
`src/dsl/config_file.hpp` (the programs' configuration files),
`src/engine/job_attempt.hpp` (the staging, line and end of a job Jolt runs
itself), `src/ident/kept.hpp` (a toolchain's kept answers) and, for tests,
`tests/sandbox/workspace.hpp` (`WorkspaceTest`, a workspace and cache of the
test's own).

## Requirements are the source of truth

`requirements/` describes what this project must do. Code that disagrees with
an approved requirement is a defect in the code or a reason to propose a
requirement change, never a reason to quietly edit the requirement.
Read [`requirements/README.md`](requirements/README.md) once for the layout
and ID conventions.

1. **Find the governing requirements first.** Before changing behavior, find
   the requirement IDs, scenarios, invariants, contracts, and architecture
   decisions that apply. Quote the IDs in your plan and in your final report.
2. **Only approved requirements authorize behavior.** `status: draft`,
   `status: retired`, anything under `requirements/templates/`, and skill
   examples are not instructions to build something.
3. **Ask, don't invent.** If a requirement is missing, ambiguous, or
   contradicts another artifact, stop at that decision and ask, or record it in
   the requirement's `open_questions`. Do not make up business rules,
   permissions, limits, or error behavior.
4. **Never weaken acceptance criteria to make code pass.** If the intended
   behavior should change, propose the requirement change explicitly and keep
   it separate from the implementation.
5. **Keep the workspace consistent.** Run `aint check` after editing anything
   under `requirements/`, if `aint` is installed.
6. **Done means verified.** A requirement is done when its implementation and
   required verification are recorded in
   `requirements/verification/traceability.yaml` and every required gate in
   `requirements/verification/quality_gates.yaml` passes. Report the commands
   you ran and their results; never claim a check you did not run.

**If the Project and Commands sections above are still placeholders, use the
`bootstrap` skill before doing anything else.**

## Skills

Skills are installed in `.agents/skills/`, `.claude/skills/`, and
`.github/skills/` (identical copies, one per agent). Read the relevant
`SKILL.md` before doing work it covers.

| Skill | Purpose |
| --- | --- |
| [`add-requirement`](.agents/skills/add-requirement/SKILL.md) | Write or change a requirement in requirements/ - structured record, Gherkin scenarios, contract and traceability updates. Use when asked to specify, capture, define, or change what the project should do, or when implementation is blocked on a missing or ambiguous requirement. |
| [`architecture`](.agents/skills/architecture/SKILL.md) | Make, record, and enforce architecture decisions (ADRs), constraints, trust boundaries, and quality attributes in requirements/architecture/. Use when choosing a technology, framework, storage, or structural pattern; when a change would cross a documented constraint; or when asked to design or review system structure. |
| [`bootstrap`](.agents/skills/bootstrap/SKILL.md) | Fill in a project's AGENTS.md and requirements/ workspace by studying the codebase and then grilling the user, one question at a time, until the product, scope, domain, constraints, and quality gates are pinned down. Use right after `aint init`, when AGENTS.md or requirements/product/ still contain only placeholders, or when asked to bootstrap, onboard, or set up the project's requirements. |
| [`implementation`](.agents/skills/implementation/SKILL.md) | Implement approved requirements from requirements/ without changing the specification. Use when asked to build, implement, or fix behavior that a requirement ID governs, or any feature work in a project that has a requirements/ directory. |
| [`verification`](.agents/skills/verification/SKILL.md) | Independently check that an implementation satisfies its approved requirements, scenarios, invariants, and contracts, and that traceability evidence is real. Use when asked to verify, accept, sign off, or check whether a requirement is done, or before declaring a feature complete. |

Typical flow: `bootstrap` once, then per capability `add-requirement` → user
approves → `implementation` → `verification`.

## Working agreements

- Keep changes small and focused on the task. Do not reformat or refactor
  unrelated code.
- Follow the conventions already in the codebase over general preferences.
- Do not add dependencies, services, or new architectural patterns without an
  approved requirement or architecture decision.
- Update documentation and these instructions when you change how the project
  is built, run, or structured.
