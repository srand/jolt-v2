# python: job commands written in inline Python

A rule's job can run Python instead of a command line: `python { <code> }`
in the rule itself (DSL-025). The code gets the rule's params, `out`,
`inputs`, `outputs`, `deps` and `task` as Python globals, so a code
generator needs no script file and no arguments to quote. Its braces are
Python's: dict and set literals, comprehensions and f-strings don't end the
block.

The rules are in `rules/python.rules`:

- `rule.gen.version` turns its params `version` (a `str`) and `features`
  (a `list`) into `include/app/version.h`, with f-strings and a list
  comprehension. It declares the directory `include/` as an output too, so
  that its `headers` artifact names it as an include path
  (`incpaths = outputs("include/")`).
- `rule.manifest` reads `deps.bin.program`, the programs of the
  dependencies' `bin` artifacts, as `pathlib.Path` values, and writes their
  SHA-256 to `manifest.json` with a dict comprehension. What it prints is
  in the build's output.

The tasks in `jolt.build`:

- `version` uses `rule.gen.version` with `version = "1.4.2"` and two
  features.
- `app` requires `version` and compiles `main.cpp`, which includes
  `app/version.h` through the include path of `version`'s `headers`.
- `manifest` requires `app` and uses `rule.manifest`; `default` requires
  `manifest`.

Python jobs run the host program `python3` (DSL-015) without a
`use host.python3` line: here Jolt's fallback, `python3` on `PATH` with
its standard library. It runs with `-I -S -B`, so no `PYTHON*` variable or
site directory of the machine changes what the code does.

```text
$ cd examples/python
$ jolt build
succeeded version@linux-amd64-gcc job include/ (0.1 s)
succeeded app@linux-amd64-gcc cxx.compile main.cpp.o (0.1 s)
succeeded app@linux-amd64-gcc cxx.link app (0.0 s)
succeeded manifest@linux-amd64-gcc job manifest.json (0.0 s)
1 program(s): app
build succeeded in 0.4 s
$ cat .jolt/out/linux-amd64-gcc/manifest/manifest/manifest.json
{
  "programs": {
    "app": "<the SHA-256 of app>"
  },
  "task": "manifest@linux-amd64-gcc"
}
```

`.jolt/out` holds the artifacts of the requested tasks only. Request
`app` and `version` to see the program and the header:

```text
$ jolt build app version
$ cat .jolt/out/linux-amd64-gcc/version/headers/include/app/version.h
#pragma once
#define VERSION "1.4.2"
#define VERSION_NUMBER 10402
#define HAVE_FAST 1
#define HAVE_SMALL 1
#define BUILT_BY "version@linux-amd64-gcc"
$ .jolt/out/linux-amd64-gcc/app/bin/app
app 1.4.2 (10402)
feature: fast
feature: small
built by version@linux-amd64-gcc
```

The inline code is part of the job's fingerprint, comments included, as is
the value of every global: change a line of the block, a feature, or the
version, and the job runs again; the compile and the manifest after it run
again only if the header they read changed. A Python exception fails the
job, with its traceback in the job's log; it names the block as
`<python block of rule.gen.version>`.
See [Python jobs](../../docs/rules/python.md).
