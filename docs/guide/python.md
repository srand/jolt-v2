# Python packages and pytest

A configuration can name a python toolchain: one interpreter, and a set of
packages pinned by their hashes. [Python jobs](../rules/python.md) of that
configuration then run that interpreter and can import those packages,
and `rule.pytest` runs Python tests with pytest from them. The packages
are fetched by Jolt itself and checked against their hashes; no job gets
network access.

Example: `examples/pytest` in the Jolt repository pins pytest in a python
toolchain and runs a few tests with `rule.pytest`.

## A python toolchain in the configuration

The builtin toolchain `python` is the `python3` on `PATH` (in a workspace
with a [Nix shell](configurations.md), the shell's `PATH`), with its
symbolic links followed. Define one with a version and a packages file in
a `*.rules` file of the rules directory, and name it in the
configuration's toolchain list next to its C/C++ one:

```jolt
# rules/toolchains.rules
toolchain py312 : python {
  version  = "3.12"
  packages = "requirements.lock"
}
```

```jolt
# jolt.workspace
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "py312"]
}
```

`version` matches the interpreter's `platform.python_version()` as for any
toolchain: `"3.12"` matches 3.12.4 but not 3.1.2. A `python3` of another
version fails the build before it starts:

```text
the configuration "linux-amd64" names the toolchain "py312" of version 3.12, but this machine has no python3 of that version: /usr/bin/python3.11 is version 3.11.9
```

The interpreter's identity, which the fingerprint of every job that uses
it covers, is its version and the content of its executable, of its
standard library (`sysconfig`'s `stdlib` and `platstdlib`, without their
`site-packages` and `dist-packages`) and of the `libpython` it loads; for
an interpreter in the Nix store, the names of its store paths.

A configuration with an image root (`root = task ...`) can't name a python
toolchain: python jobs there run the image's `python3`.

## The packages file

`packages` names a requirements file in pip's hash-checking format,
relative to the `*.rules` file, as `pip-compile --generate-hashes` writes
it:

```text
# rules/requirements.lock
pyyaml==6.0.2 \
    --hash=sha256:1c8c2fd0b8a7e0b2a1d5f7e1b3a6c9d4e8f2a0b1c3d5e7f9a2b4c6d8e0f1a3b5
```

Each entry is `<name>[<extras>]==<version>`, optionally with an
environment marker after `;`, and one or more
`--hash=sha256:<64 hexadecimal digits>`. Comments, blank lines and lines
continued with `\` are allowed. Each of these is an error naming the
file, the line and the entry: an entry not pinned with `==`, one without
a sha256 hash, a URL, path or editable requirement, an option line such
as `-r`, `-c`, `-e`, `--index-url` or `--find-links`, and two entries of
one package.

For each configuration whose python toolchain sets packages, Jolt runs
two jobs, named by the toolchain and the configuration:

- `python.wheels` asks the interpreter, in its sandbox, which wheel tags
  it supports and evaluates the entries' markers; Jolt then fetches, for
  each entry whose marker holds, the one wheel of the pinned version that
  the interpreter prefers among those whose sha256 the entry lists. A
  wheel whose hash isn't listed, a package with no wheel the interpreter
  supports (Jolt doesn't build source distributions), and a package that a
  wheel requires but the file doesn't list fail the job, naming the
  package, its version and the reason.
- `python.venv` creates a virtual environment, without pip and without
  the machine's site packages, and installs every wheel into it as pip
  does, without running any code of the packages.

```text
succeeded py312@linux-amd64 python.wheels (1.4 s)
succeeded py312@linux-amd64 python.venv (0.3 s)
```

Both are cached: while the interpreter and the packages file don't
change, they are found in the cache and nothing is fetched. Two
configurations whose toolchains have different packages files get their
own environments, in the same build.

The index is `https://pypi.org/simple`, or the client's `PIP_INDEX_URL`,
which must be an `https` URL of an index that serves the simple
repository API. A worker that runs the job fetches from the index the
client set, not its own.

## Python jobs

A python job of a configuration that names a python toolchain runs its
interpreter instead of the host program `python3`. With packages it runs
the environment's interpreter with `-I -B`, so the environment's
`site-packages`, and only it, is on `sys.path`:

```jolt
rule gen {
  job {
    inputs  = ["config.yaml"]
    outputs = ["config.h"]
    run     = python {
      import yaml
      ...
    }
  }
}
```

Without packages it runs the interpreter with `-I -S -B`; in a
configuration that names no python toolchain, python jobs run the host
program `python3`, as [Python jobs](../rules/python.md) describes.

## Testing with pytest

`rule.pytest` runs pytest with the interpreter and environment of the
configuration's python toolchain, whose packages file must include
pytest and what it requires:

```jolt
# calc/jolt.build
task calc.test {
  param parallel: bool = false
  param filter: string = ""
  use rule.pytest {
    sources  = glob("**/*.py")
    data     = ["tests/data/cases.json"]
    parallel = parallel
    filter   = filter
  }
}
```

| Param | Type | Default | |
| --- | --- | --- | --- |
| `sources` | `list<path>` | `[]` | the Python files: tests, `conftest.py` files and the modules they import |
| `data` | `list<path>` | `[]` | other files the tests read, such as `pytest.ini` and fixtures |
| `paths` | `list<path>` | `["."]` | what pytest collects tests from, relative to the recipe's directory |
| `filter` | `string` | `""` | pytest's `-k` |
| `markers` | `string` | `""` | pytest's `-m` |
| `parallel` | `bool` | `false` | one job per test file |

Only the files of `sources` and `data` are readable of the workspace: a
test that reads another file fails its job with the sandbox's error naming
it. pytest runs in the recipe's directory, as `python -m pytest`, with
`-p no:cacheprovider` and without writing bytecode, so it writes nothing
into the workspace.

With `parallel = false`, one `pytest.test` job runs every test. With
`parallel = true`, a `pytest.list` job collects the tests and creates one
`pytest.test` job per test file, named by the file:

```text
succeeded calc.test:parallel=true@linux-amd64 pytest.list pytest.list (0.6 s)
succeeded calc.test:parallel=true@linux-amd64 pytest.test tests/test_add.py (0.4 s)
failed calc.test:parallel=true@linux-amd64 pytest.test tests/test_div.py (0.4 s)
```

A failed test fails the build, naming the test by its node id
(`tests/test_div.py::test_zero`). Each file's job is cached, so repeating
a build in which one file failed runs only that file again. pytest's exit
status 5, no tests collected, isn't a failure.

A `pytest.report` job merges the reports into `calc.test.xml`, in the
task's `report` artifact, which the rule also provides as `report`.
Request a filter from the command line:

```sh
jolt build "calc.test:filter='one'"
```

A task that uses `rule.pytest` in a configuration without a python
toolchain, or whose toolchain's packages don't include pytest, is an
evaluation error.
