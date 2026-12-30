# downloads: a release tarball, patches and a git checkout

Jobs have no network; Jolt itself downloads, pinned by a hash, and caches
the result like any artifact.

- `zlib_src` (`zlib/`) downloads zlib 1.3.1's release tarball with
  `rule.http.get` (DOWNLOAD-001), checks its SHA-256 and unpacks it into
  its `download` artifact, without the leading `zlib-1.3.1/`
  (`http.strip = 1`).
- `zlib.patched` copies that tree and applies the two patches of
  `zlib/patches/` with `rule.patch` (PATCH-001); Jolt applies them itself,
  no `patch` program runs. `0001` adds a line to `zlib.h`, as `diff -u`
  writes it; `0002` is a git rename (`rename from` / `rename to`):
  zlib's `CMakeLists.txt` renames `zconf.h` itself in an out-of-tree
  build, which a configure job, whose source tree is read-only, can't do.
- `zlib` builds the patched tree with zlib's own CMake build
  (`rule.cmake`, `cmake.srcdir = zlib.patched.patched.dir`, CMAKE-001) and
  exports `libz.a` and its installed headers.
- `json_src` (`json/`) checks out nlohmann/json at the commit of its tag
  v3.11.3 with `rule.git` (DOWNLOAD-002), pinned by the full commit id,
  with `git.sparse = ["single_include"]`: only that directory is checked
  out.
- `app` compiles against the patched `zlib.h` and `json.hpp`, whose
  directory it reads from its direct dependency `json_src`
  (`json_src.git.dir / "single_include"`, DSL-009), links `libz.a`, and
  prints a JSON document and how well zlib compresses it.

```sh
cd examples/downloads
jolt                                         # builds default, which requires app
.jolt/out/linux-amd64-gcc/app/bin/app
```

```text
$ .jolt/out/linux-amd64-gcc/app/bin/app
{"patch":"0001-mark-patched.patch","tool":"jolt","zlib":"1.3.1"}
64 bytes, 61 compressed
```

The first build sends two requests, one per download:

```text
succeeded zlib_src@linux-amd64-gcc http zlib-1.3.1.tar.gz (0.8 s)
succeeded zlib.patched@linux-amd64-gcc patch tree/ (0.3 s)
succeeded zlib@linux-amd64-gcc cmake.configure build/ (0.6 s)
succeeded zlib@linux-amd64-gcc cmake.import cmake.edges (0.3 s)
succeeded zlib@linux-amd64-gcc cmake.edge CMakeFiles/zlibstatic.dir/adler32.c.o (0.2 s)
...
succeeded zlib@linux-amd64-gcc cmake.edge libz.a (0.0 s)
succeeded zlib@linux-amd64-gcc cmake.install install/ (0.1 s)
succeeded json_src@linux-amd64-gcc git json (1.6 s)
succeeded app@linux-amd64-gcc cxx.compile main.cpp.o (2.7 s)
succeeded app@linux-amd64-gcc cxx.link app (0.1 s)
build succeeded in 11 s
```

(with cmake's output, left out here). The download's fingerprint covers
the URL and the SHA-256, the checkout's the URL, the commit and
`git.sparse`, not the configuration: later builds, and other
configurations, find them in the cache and send no request. Changing a
patch reruns the `patch` job and what builds on it, not the download.

It needs outbound HTTPS to github.com, `git` on `PATH` for the checkout,
and cmake and ninja (the repository's `shell.nix` provides them).
