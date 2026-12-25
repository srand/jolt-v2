# Python jobs

A job's `run` is normally a command line: a list with a program and its
arguments (see [Rules and jobs](writing-rules.md#job), which this page
builds on). It can be Python instead, in two forms:

- a script file: `run = python [<script>, <arg>, ...]`;
- code written in the rule itself: `run = python { <code> }`.

Use a Python job when a rule needs a little logic of its own, such as
generating a file from the rule's values. With a command line, every value
the program needs has to be passed as an argument and parsed again. Python
code gets the rule's values as Python globals instead: the params, the
job's inputs and outputs, its output directory. A code generator doesn't
need every value passed on a command line.

This rule writes a header that defines `VERSION`:

```jolt
# rules/gen.rules
rule gen.version {
  param version: string

  job {
    outputs = ["gen/version.h"]
    run     = python {
        (out / "gen/version.h").write_text(f'#define VERSION "{version}"\n')
    }
  }
  export headers { files = outputs(".h") }
}
```

```jolt
# app/jolt.build
task app {
  use rule.gen.version { version = "1.2" }
}
```

The one line of Python uses two globals. `out` is the job's output
directory, as a `pathlib.Path`, so `out / "gen/version.h"` is the path of
the declared output. `version` is the rule's param of that name, as a
`str`: `"1.2"` for the task `app`. The `export` line makes the header the
field `files` of the task's artifact `headers`.

The Jolt repository's `examples/python` is a workspace built on such
rules.

## A script file

`python [...]` runs a script. The first element is the script, a path
relative to the rule file like any path written there. The other elements
are its arguments, which the script reads as `sys.argv[1:]`:

```jolt
job {
  outputs = ["gen/version.h"]
  run     = python ["gen_version.py", "--upper"]
}
```

```python
# rules/gen_version.py
import sys

(out / "gen/version.h").write_text(version.upper() if sys.argv[1] == "--upper" else version)
```

The script has the same globals as inline code: it uses `out` and
`version` without defining them, and gets `--upper` as its argument.

The script is an input of the job: changing it runs the job again. Each
argument is a string or a path, as in a `run` list, and may hold
[placeholders](writing-rules.md#placeholders) such as `${out}`.

Prefer a script file when the code is more than a few lines, or when you
want to edit and check it with Python tools.

## Inline code

The code of `python { ... }` is Python, not the language of the recipe.
Jolt doesn't parse it as a recipe; it only looks for the `}` that closes
the block. To find it, it counts braces, and it skips those inside
Python's strings (single, double and triple quoted, with any prefix such
as `f`, `r` or `b`, and the replacement fields of f-strings) and
comments. So braces in dicts, sets, f-strings and strings don't end the
block:

```jolt
run = python { d = {"brace": "{"}; print(f"{d['brace']} and }}") }   # prints { and }
```

A few more things to know:

- The code's common indentation is removed, so you indent it like the rule
  around it.
- A block that isn't closed is an error naming the rules file and the line
  where the block starts.
- `jolt fmt`, which rewrites recipes into the canonical format, leaves the
  code as you wrote it.
- The [editor extension](../editor.md) highlights it as Python.
- A Python traceback names the block as
  `<python block of rule.gen.version>` and shows its lines.

## The globals

These names are defined when the code starts:

| Global | Value |
| --- | --- |
| each param, by its short name | Its value for this job. |
| `inputs` | The job's `inputs`, as paths. |
| `outputs` | The job's `outputs`, as paths below `out`. |
| `out` | The job's output directory. |
| `cpus` | The number of CPUs the job holds (see [Resources](resources.md)). |
| `deps` | The rule's whole view of the dependencies' artifacts: `deps.headers.incpaths`. The job waits for every job that produces an artifact of a dependency, whichever fields the code reads. |
| `config` | The configuration attributes the task reads: `config.os`. |
| `task` | The task instance's full name, as errors name it, with its parameters and configuration: `app:level=2@linux-amd64-gcc`. |

`deps` holds the named artifacts of the tasks that the task requires (see
[Named artifacts and dependencies](../language/artifacts.md)). `config`
is the configuration the task is built in, the named set of attributes
from `jolt.workspace` such as `linux-amd64-gcc`.

Globals exist only in the script or block itself. For code elsewhere,
such as a module the script imports, the same values are attributes of
the module `jolt`:

```python
import jolt

for p in jolt.inputs:
    print(p, jolt.params.version, jolt.out)
```

`jolt.params` holds the params by short name.

The values are ordinary Python values, converted from the recipe's
[types](../language/types.md):

| Recipe type | Python |
| --- | --- |
| `string` | `str` |
| `bool` | `bool` |
| `int`, `size` | `int` (a size in bytes) |
| `duration` | `float` (seconds) |
| `path` | `pathlib.Path`, on the machine that runs the job |
| `list<T>` | `list` |
| `map<string, T>` | `dict` |
| `T?` that is `none` | `None`: the param is there, so `pch is None` (or `jolt.params.pch is None`) tests it |

Paths are those of the machine that runs the job, which in a
[remote build](../remote-builds.md) is a [worker](../cluster-by-hand/workers.md) and not
your machine:

- a workspace file is where the job reads it;
- a dependency's file is where it is staged for the job;
- `out` is in the job's staging directory, the directory that is prepared
  for the job before its command starts.

So don't write a path into a generated file and expect it to be valid
later or elsewhere.

`deps`, its artifacts, `config` and `jolt.params` are dicts whose keys are
also attributes: `deps["headers"]["incpaths"]` and `deps.headers.incpaths`
are the same value.

## What the job may read

### The interpreter

A Python job needs a Python interpreter on the machine that runs it. It
runs `python3` as a [host program](tools-and-hosts.md#host-programs), a
program installed on that machine, and the rule doesn't need a
`use host.python3` line for it. Which `python3` that is:

- the workspace's own `host python3` definition if it has one, with the
  directories its `dirs` lists;
- else Jolt's fallback: `python3` on the `PATH` of the machine that runs
  the job, with the standard library beside it (`../lib/python3*`)
  readable.

The fallback is used only for python jobs and isn't a builtin host
program. A workspace may therefore define `host python3` itself without
the error of redefining a builtin one.

A configuration can name a python **toolchain**: a Python interpreter
with its standard library and, optionally, a pinned list of packages that
Jolt installs in an environment. In such a configuration the job runs the
toolchain's interpreter instead of the host program. When the toolchain
has packages, the job runs the interpreter of their environment, and the
code can import them. See [Python packages and pytest](../guide/python.md).

`python3` runs with the options `-I -S -B`, so that what the code does
doesn't depend on how Python is set up on the machine:

- `PYTHON*` environment variables and the user's site directory are
  ignored;
- the `site` module isn't imported, so no site directory of the machine or
  of the host program is on `sys.path`: packages installed with `pip` on
  the machine can't be imported;
- no bytecode (`__pycache__`) is written.

### Files and modules

A Python job runs in the [sandbox](sandbox.md) like any other job: of the
workspace, it can read only its inputs. That includes Python modules. A
module the script imports from the workspace must be one of the job's
inputs. The directory of the script and the directories of the inputs
that are `.py` files are on `sys.path`, so a plain `import` finds them:

```jolt
job {
  inputs  = ["templates.py", "version.h.in"]
  outputs = ["gen/version.h"]
  run     = python ["gen_version.py"]   # import templates works
}
```

## Fingerprint and failure

A job's **fingerprint** is the hash of everything that influences its
result; Jolt runs a job again when its fingerprint changes, and otherwise
takes its result from the cache (see
[Caching and fingerprints](../caching.md)). A Python job's fingerprint
includes:

- the script's content or the inline code, comments too;
- the arguments;
- the value of every global. That includes `task`, and so the task
  instance's parameters and configuration, and the whole of `deps`,
  whichever fields the code reads;
- the identity of `python3`.

Changing any of them runs the job again.

An exception or a non-zero exit (`sys.exit(3)`) fails the job like any
command; its output and the traceback are in the job's log.

Next: [Tools and host programs](tools-and-hosts.md).
