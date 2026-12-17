# pytest: a python toolchain with pinned packages, and its tests

The configuration names two toolchains, `["gcc", "py3"]` (DSL-005).
`rules/toolchains.rules` defines `py3`, the builtin `python` (the `python3`
on `PATH`) of any version 3.x, with the packages that
`rules/requirements.lock` pins (PYTHON-001). That file is in pip's
hash-checking format: pytest and the packages it requires, each with the
sha256 of its wheel on PyPI. The entries with an environment marker,
colorama on Windows and the backports for Python older than 3.11, are
fetched only where their marker holds.

For the configuration, Jolt runs two jobs before any test:

- `python.wheels` fetches, for each entry, the wheel of its pinned version
  that the interpreter prefers among those whose hash the entry lists, and
  checks it. Only Jolt reaches the network; the interpreter runs in the
  sandbox to report its wheel tags and evaluate the markers.
- `python.venv` creates a virtual environment, without pip and without the
  machine's site packages, and installs the wheels into it.

Both are cached: while the interpreter and `requirements.lock` don't
change, they are found in the cache and nothing is fetched again.

`units.py` is the module under test; `tests/` has two test files,
`test_length.py`, which reads its cases from `tests/data/lengths.json`,
and `test_temperature.py`, with one test marked `slow` (registered in
`pytest.ini`).

- `units.test` runs pytest with `rule.pytest` (PYTHON-002). `sources` are
  the Python files and `data` the other files the tests read; nothing else
  of the workspace is readable in the job. It forwards `parallel`,
  `filter` (pytest's `-k`) and `markers` (pytest's `-m`) from the command
  line. With `parallel=true` a `pytest.list` job collects the tests and
  creates one `pytest.test` job per test file, which run side by side.

```sh
cd examples/pytest
jolt build                                     # builds default: units.test, every test in one job
jolt build units.test:parallel=true            # one job per test file
jolt build "units.test:filter='temperature'"   # pytest -k temperature
jolt build "units.test:markers='not slow'"     # pytest -m "not slow"
```

```text
$ jolt build
succeeded py3@linux-amd64 python.wheels (0.1 s)
succeeded py3@linux-amd64 python.venv (0.0 s)
succeeded units.test@linux-amd64 pytest.test pytest/all.report (0.3 s)
============================= test session starts ==============================
platform linux -- Python 3.14.4, pytest-9.2.0, pluggy-1.7.0
rootdir: .../examples/pytest
configfile: pytest.ini
collected 7 items

tests/test_length.py ....                                                [ 57%]
tests/test_temperature.py ...                                            [100%]

--------------- generated xml file: /jolt/out/pytest/all.report ----------------
============================== 7 passed in 0.02s ===============================
succeeded units.test@linux-amd64 pytest.report units.test.xml (0.0 s)
build succeeded in 3.0 s
```

```text
$ jolt build units.test:parallel=true
succeeded units.test:parallel=true@linux-amd64 pytest.list pytest.list (0.3 s)
...
7 tests collected in 0.01s
succeeded units.test:parallel=true@linux-amd64 pytest.test tests/test_temperature.py (0.3 s)
...
succeeded units.test:parallel=true@linux-amd64 pytest.test tests/test_length.py (0.4 s)
...
succeeded units.test:parallel=true@linux-amd64 pytest.report units.test.xml (0.0 s)
build succeeded in 0.7 s
```

A failed test fails the build and is named by its node id. With
`test_boiling` changed to expect 211:

```text
failed units.test:parallel=true@linux-amd64 pytest.test tests/test_temperature.py (0.4 s)
...
FAILED tests/test_temperature.py::test_boiling - assert 212.0 == 211
========================= 1 failed, 2 passed in 0.03s ==========================
units.test:parallel=true@linux-amd64 pytest.test tests/test_temperature.py: pytest on tests/test_temperature.py failed: tests/test_temperature.py::test_boiling
build failed in 0.8 s: 19 succeeded, 1 failed, 2 cancelled
```

Each `pytest.test` job is cached, so repeating that build runs only
`tests/test_temperature.py` again.

The report, `.jolt/out/linux-amd64/units.test/report/units.test.xml`,
merges the reports of the `pytest.test` jobs:

```xml
<testsuite name="pytest" tests="7" failures="0" disabled="0" skipped="0" errors="0" time="0.020">
  <testcase classname="tests.test_length" name="test_converts[1-km-m-1000]" file="tests/test_length.py" line="11" time="0.000" />
  ...
  <testcase classname="tests.test_temperature" name="test_round_trip" file="tests/test_temperature.py" line="13" time="0.001" />
</testsuite>
```

It needs a `python3` of version 3.10 or later on `PATH` (pytest 9's
minimum) and access to `https://pypi.org` for the `python.wheels` job, or
an index of your own in `PIP_INDEX_URL`.
See [Python packages and pytest](../../docs/guide/python.md).
