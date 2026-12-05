# configs: four configurations, presets and -j

`jolt.workspace` defines two gcc configurations that differ only in an
attribute of their own, `mode` (DSL-005), and `clang-debug`, which builds
the same tasks with the machine's clang (`toolchain = "clang"`). `app` reads it as `config.mode`
in a `switch` (DSL-013): `debug` compiles without optimization, `release`
with `-O2`, without debug information and with `NDEBUG`. Both tasks take
the C++ standard and the warning level from the preset `example.cxx`
(`use preset.example.cxx`, DSL-020).

- A request picks a configuration with `@<config>`; without one, a build
  uses `default_config`, `gcc-debug` (DSL-004, DSL-005).
- One build may ask for several configurations: each is its own task
  instance, built in parallel, with its output in `.jolt/out/<config>/`.
- `-j 2` lets this build use at most 2 CPUs on this machine (ENGINE-005).
- `banner` doesn't read `config.mode`, so its jobs have the same
  fingerprints in both configurations (DSL-006): a configuration that
  builds it after the other finds it in the cache.

```sh
cd examples/configs
jolt build -j 2 app@gcc-debug app@gcc-release banner@gcc-debug banner@gcc-release
.jolt/out/gcc-debug/app/bin/app      # debug build by gcc 16.2.0, not optimized
.jolt/out/gcc-release/app/bin/app    # release build by gcc 16.2.0, optimized
```

The build prints one line per job that ran (the order varies):

```text
succeeded app@gcc-release cxx.compile main.cpp.o (0.3 s)
succeeded banner@gcc-release cxx.compile banner.cpp.o (0.3 s)
succeeded app@gcc-release cxx.link app (0.1 s)
succeeded banner@gcc-release cxx.link banner (0.1 s)
succeeded banner@gcc-debug cxx.compile banner.cpp.o (0.6 s)
succeeded banner@gcc-debug cxx.link banner (0.1 s)
succeeded app@gcc-debug cxx.compile main.cpp.o (0.5 s)
succeeded app@gcc-debug cxx.link app (0.0 s)
build succeeded in 3.3 s
```

The gcc version is that of the toolchain on `PATH` (here the GCC 16 of the
repository's `shell.nix`).

`banner`'s two instances started together, before either was in the
cache, so both ran. `jolt inspect -vv banner@gcc-debug` and
`jolt inspect -vv banner@gcc-release` show the same fingerprint for each of
its jobs (`27d533af...` for the compile here), while those of `app` differ:
built one after the other, the second configuration runs nothing for
`banner`. `jolt inspect app@gcc-release` shows what the instance reads of
its configuration:

```text
Configuration
  gcc-release
  reads mode = release
```

## A configuration's preset

`gcc-small` has `use preset.example.small` in its config block (DSL-027):
every task built in it gets `cxx.optimize = "size"` and
`cxx.debug_info = false` before its own values. `banner` sets neither, so
it compiles with `-Os`; `app`'s own `cxx.optimize = "speed"` (its
`release` case, as `gcc-small` has `mode = "release"`) replaces the
preset's, so it still compiles with `-O2`:

```text
$ jolt build app@gcc-small banner@gcc-small
$ .jolt/out/gcc-small/app/bin/app
release build by gcc 16.2.0, optimized
$ jolt inspect -vv banner@gcc-small
...
      command      ${toolchain.cxx} -x c++ -std=c++20 -Os -Wall -Wextra -Werror ... -c banner.cpp -o ${out}/banner.cpp.o
```

The preset's values aren't configuration attributes: they change the
fingerprint of a job only through the rule params it reads.

## clang

`clang-debug` uses `clang++` on `PATH`, here Ubuntu's clang 21, with the
libstdc++ of the GCC installation it selects. Its jobs may read the
include directories the compiler reports and its own library directories,
where clang finds that installation, but of the system library directories
such as `/usr/lib/x86_64-linux-gnu` only the toolchain's runtime files
(SANDBOX-001). It links with the machine's `ld`, of its driver's
directory `/usr/bin`, never the one on `PATH` (IDENT-001), so it builds the
same inside `nix-shell`, where `ld` on `PATH` is Nix's wrapper script.

```text
$ jolt build app@clang-debug banner@clang-debug
discovering the toolchain of clang-debug...
discovering the toolchain of clang-debug: done in 2.1 s
succeeded app@clang-debug cxx.compile main.cpp.o (0.3 s)
succeeded banner@clang-debug cxx.compile banner.cpp.o (0.3 s)
succeeded app@clang-debug cxx.link app (0.1 s)
succeeded banner@clang-debug cxx.link banner (0.1 s)
build succeeded in 3.3 s
$ .jolt/out/clang-debug/app/bin/app
debug build by clang 21.1.8 (6ubuntu1), not optimized
```
