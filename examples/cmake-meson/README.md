# cmake-meson: a CMake and a Meson project used from C++

- `shapes` builds the CMake project in `shapes/` with `rule.cmake`
  (CMAKE-001), in its default mode: a `cmake.configure` job, a
  `cmake.import` job that reads the project's Ninja graph, one `cmake.edge`
  job per edge the build needs, each cached on its own, and a
  `cmake.install` job (CMAKE-002). `cmake.libs` names the library it
  installs, `libshapes.a`; `cmake.programs` the program `shapes-info`,
  which the `bin` artifact holds.
- `colors` builds the Meson project in `colors/` with `rule.meson`
  (MESON-001), in the same way, one `meson.edge` job per edge (MESON-002).
  Meson's rule for static libraries runs `rm -f` before `ar`, so the task
  grants the host program `rm`, defined in `rules/hosts.rules`, with
  `use host.rm` in its use block (DSL-015).
- `app` is an executable (`rule.cxx.executable`) that requires both. It
  compiles against their installed headers (`install/include`, in their
  `headers` artifacts) and links `libshapes.a` and `libcolors.a` (their
  `archive` artifacts).

```sh
cd examples/cmake-meson
jolt build                                   # builds default, which requires app
.jolt/out/linux-amd64-gcc/app/bin/app        # area of a circle of radius 2: 12.5664 (the first part in green)
```

The first build runs cmake and meson to configure, then compiles each
source as a job of its own:

```text
succeeded shapes@linux-amd64-gcc cmake.configure build/ (0.2 s)
succeeded shapes@linux-amd64-gcc cmake.import cmake.edges (0.3 s)
succeeded colors@linux-amd64-gcc meson.configure build/ (1.3 s)
succeeded colors@linux-amd64-gcc meson.import meson.edges (0.3 s)
succeeded shapes@linux-amd64-gcc cmake.edge CMakeFiles/shapes.dir/src/shapes.cpp.o (0.1 s)
succeeded colors@linux-amd64-gcc meson.edge libcolors.a.p/src_colors.cpp.o (0.2 s)
succeeded shapes@linux-amd64-gcc cmake.edge CMakeFiles/shapes-info.dir/src/info.cpp.o (0.3 s)
succeeded shapes@linux-amd64-gcc cmake.edge libshapes.a (0.0 s)
succeeded shapes@linux-amd64-gcc cmake.edge shapes-info (0.1 s)
succeeded colors@linux-amd64-gcc meson.edge libcolors.a (0.0 s)
succeeded shapes@linux-amd64-gcc cmake.install install/ (0.1 s)
succeeded colors@linux-amd64-gcc meson.install install/ (1.0 s)
succeeded app@linux-amd64-gcc cxx.compile main.cpp.o (0.3 s)
succeeded app@linux-amd64-gcc cxx.link app (0.0 s)
build succeeded in 4.9 s
```

(each followed by the output of cmake, meson or ninja, left out here).
Changing `shapes/src/shapes.cpp` reruns that one edge, the archive, the
install and the link of `app`; the configure and import jobs are found in
the cache.

`jolt build shapes` publishes the CMake install, whose program runs as it
is:

```sh
jolt build shapes
.jolt/out/linux-amd64-gcc/shapes/bin/install/bin/shapes-info   # shapes: a circle of radius 1 has the area 3.14159
```

## Through a task in between

The `cmake` artifact of `rule.cmake`, like its `headers` and `archive`
artifacts, is transitive (CMAKE-001 rule 11): a task that requires a task
that requires `shapes` gets them too. In `circle/`, `geometry` is a task
without a rule that requires `shapes`, and `circle` is an executable that
requires only `geometry`, yet compiles against `shapes`' installed headers
and links `libshapes.a` (CMAKE-001 S30).

```text
$ jolt build circle
succeeded shapes@linux-amd64-gcc cmake.configure build/ (0.2 s)
succeeded shapes@linux-amd64-gcc cmake.import cmake.edges (0.4 s)
succeeded shapes@linux-amd64-gcc cmake.edge CMakeFiles/shapes.dir/src/shapes.cpp.o (0.1 s)
succeeded shapes@linux-amd64-gcc cmake.edge CMakeFiles/shapes-info.dir/src/info.cpp.o (0.5 s)
succeeded shapes@linux-amd64-gcc cmake.edge libshapes.a (0.0 s)
succeeded shapes@linux-amd64-gcc cmake.edge shapes-info (0.1 s)
succeeded shapes@linux-amd64-gcc cmake.install install/ (0.1 s)
succeeded circle@linux-amd64-gcc cxx.compile main.cpp.o (0.5 s)
succeeded circle@linux-amd64-gcc cxx.link circle (0.1 s)
build succeeded in 5.3 s
$ .jolt/out/linux-amd64-gcc/circle/bin/circle
circle: a circle of radius 3 has the area 28.2743
```

A CMake project finds `shapes` in the same way. `shapes/CMakeLists.txt`
installs a CMake package, `lib/cmake/shapes/shapesConfig.cmake`, with the
imported target `shapes::shapes`. `ring` (`ring/`) is a `rule.cmake` task
that requires only `geometry`; its `CMakeLists.txt` calls
`find_package(shapes CONFIG REQUIRED)` and links `shapes::shapes`. cmake
configures it with `shapes`' staged install directory on
`CMAKE_PREFIX_PATH` (CMAKE-001 rule 13, S29), which `jolt inspect -vv ring`
shows in the `cmake.configure` command as `-DCMAKE_PREFIX_PATH=install/`.
After the build above, `shapes` is in the cache:

```text
$ jolt build ring
succeeded ring@linux-amd64-gcc cmake.configure build/ (0.2 s)
succeeded ring@linux-amd64-gcc cmake.import cmake.edges (0.5 s)
succeeded ring@linux-amd64-gcc cmake.edge CMakeFiles/ring.dir/main.cpp.o (0.6 s)
succeeded ring@linux-amd64-gcc cmake.edge ring (0.1 s)
succeeded ring@linux-amd64-gcc cmake.install install/ (0.1 s)
build succeeded in 3.5 s
$ .jolt/out/linux-amd64-gcc/ring/bin/install/bin/ring
ring: between the radii 2 and 3 the area is 15.708
```

## The edge jobs in jolt inspect -v

`jolt inspect -v` shows a task's jobs without running any (ENGINE-009).
Before `shapes`' `cmake.import` job has run, the edges aren't known yet,
so it says where they come from:

```text
$ jolt inspect -v shapes
...
Jobs
  shapes@linux-amd64-gcc cmake.configure build/
  shapes@linux-amd64-gcc cmake.import cmake.edges
  (created when shapes@linux-amd64-gcc cmake.import cmake.edges runs)
  shapes@linux-amd64-gcc cmake.install install/
```

Once its artifact is in the local cache, after `jolt build shapes`, it
shows the edge jobs the build would create from it, each marked as created
by the import job (ENGINE-009 rule 16):

```text
$ jolt inspect -v shapes
...
Jobs
  shapes@linux-amd64-gcc cmake.configure build/
  shapes@linux-amd64-gcc cmake.import cmake.edges
  shapes@linux-amd64-gcc cmake.edge CMakeFiles/shapes.dir/src/shapes.cpp.o  (created by shapes@linux-amd64-gcc cmake.import cmake.edges)
  shapes@linux-amd64-gcc cmake.edge libshapes.a  (created by shapes@linux-amd64-gcc cmake.import cmake.edges)
  shapes@linux-amd64-gcc cmake.edge CMakeFiles/shapes-info.dir/src/info.cpp.o  (created by shapes@linux-amd64-gcc cmake.import cmake.edges)
  shapes@linux-amd64-gcc cmake.edge shapes-info  (created by shapes@linux-amd64-gcc cmake.import cmake.edges)
  shapes@linux-amd64-gcc cmake.install install/
```

`jolt inspect -v colors` shows the `meson.edge` jobs of the Meson project
in the same way.

It needs cmake, ninja and meson on the machine's `PATH` (the repository's
`shell.nix` provides them).
