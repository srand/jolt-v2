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

It needs cmake, ninja and meson on the machine's `PATH` (the repository's
`shell.nix` provides them).
