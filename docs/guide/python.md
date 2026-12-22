# Python packages and pytest

This page is about two things: giving the Python code that runs in your
build a fixed interpreter and a fixed set of packages, and running Python
tests with pytest. Read it when a rule of yours runs Python that imports
third-party packages, or when your workspace has pytest tests that you
want run and cached as part of the Jolt build.

Both rest on a **python toolchain** that a configuration names: one
interpreter, and a set of packages pinned by their hashes.

- [Python jobs](../rules/python.md), jobs whose command is a Python script
  or inline Python code, then run that interpreter and can import those
  packages.
- `rule.pytest` runs Python tests with the pytest among those packages.
- Jolt fetches the packages itself and checks them against their hashes.
  No job gets network access.

The page uses these terms, which the tutorial introduces:

- A **task** is a named unit of work in a `jolt.build` file (a recipe). It
  applies a **rule**, reusable build logic such as `rule.pytest`, with a
  `use` line. See
  [Tasks, parameters and dependencies](../language/tasks.md) and
  [How values reach rules](../language/data-flow.md).
- A rule gives the task **jobs**: the units that Jolt schedules, runs and
  caches. Each job runs in a **sandbox**, where it can read only its
  declared inputs, its dependencies' results and its toolchain, and has
  no network ([The sandbox](../rules/sandbox.md)).
- A job's **fingerprint** is a hash of everything that influences its
  result. A job whose fingerprint is already in the cache isn't run: its
  cached result is used instead
  ([Caching and fingerprints](../caching.md)).
- A **configuration** is a named set of attributes in `jolt.workspace`
  that says what to build for: the OS, the architecture and the
  **toolchains** its jobs run
  ([Configurations and toolchains](configurations.md)).
- An **evaluation error** is an error Jolt finds when it evaluates the
  recipes, before any job runs.

Example: `examples/pytest` in the Jolt repository pins pytest in a python
toolchain and runs a few tests with `rule.pytest`.

## A python toolchain in the configuration

The builtin toolchain `python` is the interpreter installed on the
machine: the `python3` on `PATH`, with its symbolic links followed. In a
workspace with a [Nix shell](configurations.md), it is the `python3` on
the shell's `PATH`. It has no packages.

To require a version or to add packages, define a toolchain based on it,
in a `*.rules` file of the workspace's rules directory, the directory
that `jolt.workspace` names with `rules`. Then name it in the
configuration's `toolchain` list, next to its C/C++ one:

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

`py312` is the builtin `python` with two additions: its version must be
3.12, and it has the packages that the file `rules/requirements.lock`
pins. [The packages file](#the-packages-file) below describes that file.

`version` is compared with the interpreter's
`platform.python_version()`, as for any toolchain: it must be equal to
it, or a prefix of it that ends before a dot. `"3.12"` matches 3.12.4 but
not 3.1.2. A `python3` of another version fails the build before it
starts:

```text
the configuration "linux-amd64" names the toolchain "py312" of version 3.12, but this machine has no python3 of that version: /usr/bin/python3.11 is version 3.11.9
```

The interpreter has an **identity**, which the fingerprint of every job
that uses it covers, so that those jobs run again when the interpreter
changes. The identity is:

- its version;
- the content of its executable;
- the content of its standard library: `sysconfig`'s `stdlib` and
  `platstdlib`, without their `site-packages` and `dist-packages`, so
  packages installed on the machine aren't part of it;
- the content of the `libpython` it loads.

For an interpreter in the Nix store, the identity is the names of its
store paths instead.

A configuration with an image root (`root = task ...`), whose jobs run
inside a container image
([Running jobs inside an image](containers.md#running-jobs-inside-an-image)),
can't name a python toolchain. Python jobs there run the image's
`python3`.

## The packages file

`packages` names a requirements file in pip's hash-checking format,
relative to the `*.rules` file. The format pins each package to one
version and lists the hashes its files may have, so that what is
installed is the same on every machine. You don't write the hashes by
hand: `pip-compile --generate-hashes` (of pip-tools) writes the file in
this format.

```text
# rules/requirements.lock
pyyaml==6.0.2 \
    --hash=sha256:1c8c2fd0b8a7e0b2a1d5f7e1b3a6c9d4e8f2a0b1c3d5e7f9a2b4c6d8e0f1a3b5
```

Each entry is `<name>[<extras>]==<version>`, optionally with an
environment marker after `;`, and one or more
`--hash=sha256:<64 hexadecimal digits>`. Comments, blank lines and lines
continued with `\` are allowed.

The file must list every package that is installed, the dependencies of
your packages included. Jolt accepts only what it can pin. Each of these
is an error naming the file, the line and the entry:

- an entry not pinned with `==`;
- an entry without a sha256 hash;
- a URL, path or editable requirement;
- an option line such as `-r`, `-c`, `-e`, `--index-url` or
  `--find-links`;
- two entries of one package.

### How the packages are installed

For each configuration whose python toolchain sets `packages`, Jolt runs
two jobs. They belong to the toolchain, not to a task, and are named by
the toolchain and the configuration:

- `python.wheels` fetches the packages, as wheels, Python's binary
  package format.
    - First the interpreter, in its sandbox, says which wheel tags it
      supports, and evaluates the entries' markers.
    - Then Jolt fetches one wheel for each entry whose marker holds: of
      the wheels of the pinned version whose sha256 the entry lists, the
      one the interpreter prefers.
    - The job fails, naming the package, its version and the reason, for
      a wheel whose hash isn't listed, for a package with no wheel that
      the interpreter supports (Jolt doesn't build source distributions),
      and for a package that a wheel requires but the file doesn't list.
- `python.venv` creates a virtual environment, without pip and without the
  machine's site packages, and installs every wheel into it as pip does,
  without running any code of the packages.

A build prints a line for each when it runs:

```text
succeeded py312@linux-amd64 python.wheels (1.4 s)
succeeded py312@linux-amd64 python.venv (0.3 s)
```

Both are cached. While the interpreter and the packages file don't
change, they are found in the cache and nothing is fetched. Two
configurations whose toolchains have different packages files get
environments of their own, in the same build.

The package index is `https://pypi.org/simple`. If `PIP_INDEX_URL` is set
in the environment of the client, the `jolt` process you run, the index is
that URL instead. It must be an `https` URL of an index that serves the
simple repository API. When the job runs on a worker, a machine of a
build cluster ([Remote builds](../remote-builds.md)), the worker fetches
from the index the client set, not from its own.

## Python jobs

A python job is a job of a rule whose `run` is Python: a script, or code
written inline in the rule. [Python jobs](../rules/python.md) describes
how to write one. This section says which interpreter runs it.

In a configuration that names a python toolchain, a python job runs the
toolchain's interpreter, not the host program `python3`. With packages,
it runs the environment's interpreter with `-I -B`. The environment's
`site-packages`, and only it, is then on `sys.path`, so the job can
import the pinned packages and nothing else that is installed on the
machine. In this rule, the job's inline code imports PyYAML, which the
toolchain above pins:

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

Without packages, the job runs the toolchain's interpreter with
`-I -S -B`.

In a configuration that names no python toolchain, python jobs run the
host program `python3`, a program installed on the machine that runs the
job, as [Python jobs](../rules/python.md) describes.

## Testing with pytest

`rule.pytest` runs pytest as a job, so that a passing test run is cached.
It runs with the interpreter and the environment of the configuration's
python toolchain. The toolchain's packages file must therefore include
pytest and the packages pytest requires.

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

The task reads:

- `sources` is every Python file below the recipe's directory (`glob`
  lists the files that match the pattern): the tests and the code under
  test.
- `data` is one more file that the tests read.
- The task declares two params of its own, `parallel` and `filter`, and
  passes them to the rule's params of the same names. A task's params can
  be bound on the command line, so this lets you choose per build how the
  tests run.

The params of the rule, set in its use block as above, or in the task
body as `pytest.<param>`:

| Param | Type | Default | |
| --- | --- | --- | --- |
| `sources` | `list<path>` | `[]` | the Python files: tests, `conftest.py` files and the modules they import |
| `data` | `list<path>` | `[]` | other files the tests read, such as `pytest.ini` and fixtures |
| `paths` | `list<path>` | `["."]` | what pytest collects tests from, relative to the recipe's directory |
| `filter` | `string` | `""` | pytest's `-k` |
| `markers` | `string` | `""` | pytest's `-m` |
| `parallel` | `bool` | `false` | one job per test file |

### What the tests can read and write

Of the workspace, a test job can read only the files of `sources` and
`data`. A test that reads another file fails its job with the sandbox's
error, which names the file: add the file to `data`. This is what makes
caching safe, since the job's fingerprint covers every file the tests
could have read.

pytest runs in the recipe's directory, as `python -m pytest`, with
`-p no:cacheprovider` and without writing bytecode. It therefore writes
nothing into the workspace: no `.pytest_cache`, no `__pycache__`.

### One job, or one job per test file

With `parallel = false`, one `pytest.test` job runs every test.

With `parallel = true`, a `pytest.list` job collects the tests and
creates one `pytest.test` job per test file, named by the file. The jobs
run side by side. This is the output of
`jolt build calc.test:parallel=true` when one file has a failing test:

```text
succeeded calc.test:parallel=true@linux-amd64 pytest.list pytest.list (0.6 s)
succeeded calc.test:parallel=true@linux-amd64 pytest.test tests/test_add.py (0.4 s)
failed calc.test:parallel=true@linux-amd64 pytest.test tests/test_div.py (0.4 s)
```

A failed test fails the build, with an error naming the test by its
pytest node id (`tests/test_div.py::test_zero`). Each file's job is
cached, so repeating a build in which one file failed runs only that file
again. pytest's exit status 5, which means that no tests were collected,
isn't a failure.

### The report

A `pytest.report` job merges the jobs' JUnit reports into
`calc.test.xml`, in the task's `report` artifact. The rule also provides
that file as `report` to the use lines after it in the same task
([How values reach rules](../language/data-flow.md)).

### Choosing tests

Bind the task's `filter` param in the build request to pass pytest a
`-k` expression. The request is quoted for the shell, and the value is
quoted again inside it:

```sh
jolt build "calc.test:filter='one'"
```

### Errors

A task that uses `rule.pytest` is an evaluation error in a configuration
without a python toolchain, and in one whose toolchain's packages don't
include pytest.
