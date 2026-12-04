# cxx: a shared library, a private dependency and googletest

- `text` is a static library (`rule.cxx.library`, CXX-002) whose headers
  export makes `text/include` visible to the tasks that require it.
- `greet` is a shared library, `libgreet.so` (`cxx.shared = true`,
  CXX-002), built with `cxx.visibility = "hidden"`: only the functions its
  header marks `GREET_API` are exported. It requires `text` as a `private`
  dependency (DSL-007, DSL-009): `libtext.a` is linked into `libgreet.so`,
  and the tasks that require `greet` see neither its headers nor its
  archive. Its `cxx.defines` (`GREET_BUILD`) apply to its own compiles
  only. Its `export headers` adds the include path `greet/include`, which
  its own compiles use too (CXX-002), and the define `GREET_SHARED=1`,
  which only the tasks that require it get.
- `greet` assigns its library to a result, `lib = use rule.cxx.library`,
  and passes `lib.library`, the file `libgreet.so`, to a rule of the
  workspace, `rule.manifest` (`rules/manifest.rules`, DSL-008), which
  writes the names of its files to `manifest.txt` with the host program
  `sh` (DSL-015). Its job waits for the link.
- `hello` is an executable (`rule.cxx.executable`, CXX-003) that requires
  `greet`. Its `bin` artifact holds `hello` and, beside it, `libgreet.so`;
  it is linked with the rpath `$ORIGIN`, so it runs as it is.
- `greet.tests` is the googletest program of `greet`, linked with the
  system library `googletest` (`syslib`, `rules/system.rules`, DSL-018).
  `unittests` runs it with `rule.googletest.run` (CXX-007) and keeps its
  JUnit report. Its param `filter`, googletest's `--gtest_filter`, is
  bound in the request (DSL-004).

```sh
cd examples/cxx
jolt build                                       # builds default: hello and unittests
.jolt/out/linux-amd64-gcc/hello/bin/hello jolt   # see below
ls .jolt/out/linux-amd64-gcc/hello/bin           # hello  libgreet.so
```

```text
$ jolt build
succeeded text@linux-amd64-gcc cxx.compile src/text.cpp.o (0.3 s)
succeeded greet@linux-amd64-gcc cxx.compile src/greet.cpp.o (0.3 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.4 s)
succeeded text@linux-amd64-gcc cxx.archive libtext.a (0.0 s)
succeeded greet@linux-amd64-gcc cxx.link libgreet.so (0.1 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
succeeded greet.tests@linux-amd64-gcc cxx.compile goodbye_test.cpp.o (1.4 s)
succeeded greet.tests@linux-amd64-gcc cxx.compile empty_test.cpp.o (1.4 s)
succeeded greet.tests@linux-amd64-gcc cxx.compile hello_test.cpp.o (1.4 s)
succeeded greet.tests@linux-amd64-gcc cxx.link greet.tests (0.1 s)
succeeded unittests:filter=*@linux-amd64-gcc googletest.run greet.tests.xml (0.0 s)
Running main() from /build/source/googletest/src/gtest_main.cc
[==========] Running 4 tests from 3 test suites.
...
[  PASSED  ] 4 tests.
build succeeded in 2.9 s
$ .jolt/out/linux-amd64-gcc/hello/bin/hello jolt
Hello, Jolt!
Goodbye, Jolt.
(greet is a shared library)
```

The JUnit report is `.jolt/out/linux-amd64-gcc/unittests/report/greet.tests.xml`.

## A request with a quoted value

A param's value ends at `,`, `@` or `:` unless it is quoted inside the
request (DSL-004). googletest's filter separates its patterns with `:`, so
quote it, and quote the whole request for the shell:

```text
$ jolt build "unittests:filter='Hello*:Goodbye*'"
succeeded unittests:filter='Hello*:Goodbye*'@linux-amd64-gcc googletest.run greet.tests.xml (0.0 s)
Running main() from /build/source/googletest/src/gtest_main.cc
Note: Google Test filter = Hello*:Goodbye*
[==========] Running 3 tests from 2 test suites.
...
[  PASSED  ] 3 tests.
build succeeded in 0.4 s
```

Only the run is new: the program is found in the cache. The report lands in
`.jolt/out/linux-amd64-gcc/unittests+filter=Hello%2A%3AGoodbye%2A/report/greet.tests.xml`,
the directory named after the bound value.

## The library as a result

`hello` and `unittests` don't need `greet`'s `manifest` artifact, so
`jolt build` doesn't run its job. Ask for `greet` itself:

```text
$ jolt build greet
succeeded greet@linux-amd64-gcc job manifest.txt (0.0 s)
build succeeded in 0.5 s
$ cat .jolt/out/linux-amd64-gcc/greet/manifest/manifest.txt
libgreet.so
```

`.jolt/out/linux-amd64-gcc/greet/` then holds its artifacts `headers`
(`include/greet/greet.h`), `shared` (`libgreet.so`) and `manifest`.

It needs googletest installed where the toolchain finds `-lgtest_main` and
`-lgtest` (the repository's `shell.nix` provides it).
