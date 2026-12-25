# Rules and jobs

This page shows how to write a rule of your own. You need it when the
builtin rules don't cover a kind of work your build does: a code
generator, a test run, an archive. It is the first page of the section
"Writing rules"; the pages after it cover
[Python jobs](python.md), [tools and host programs](tools-and-hosts.md),
[resources](resources.md), [primitives](primitives.md) and
[the sandbox](sandbox.md).

It builds on the language tutorial, in particular
[Tasks, parameters and dependencies](../language/tasks.md) and
[How values reach rules](../language/data-flow.md). In short:

- A **task** is a named unit of work in a recipe, a `jolt.build` file. A
  task runs nothing itself: it uses rules and gives them values.
- A **rule** is reusable recipe logic: it takes values from a task through
  its **params** and declares the **jobs** that do the work. A rule never
  runs by itself, only for a task that uses it.
- A **job** is what Jolt schedules, runs and caches: usually one command,
  such as one compile, with the files it reads and the files it writes.
- An **artifact** is the cached output of a job. A job has a
  **fingerprint**, a hash of everything that influences its result: its
  command, the contents of its inputs, its tools. A job whose fingerprint
  is already in the cache isn't run again; its artifact is taken from the
  cache (see [Caching and fingerprints](../caching.md)).

The builtin C/C++, CMake and download rules are rules like any other, so
what this page describes is also how they work.

Two examples in the Jolt repository have a rule of their own:
`examples/requests` has a workspace rule whose param default reads `deps`,
and `examples/cxx` one whose result a task takes.

## Where rules live

Rules are defined in files whose names end in `.rules`. Jolt reads them
from the workspace's rules directory, which `rules` in `jolt.workspace`
names:

```jolt
workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
```

Here every `*.rules` file in the directory `rules` at the workspace root
is read. `rules` may list several directories, as
`rules = ["rules", "tools/rules"]`. The rules of each are the workspace's,
and a name defined in two of them is an error (see
[Rules directories](../reference/workspace.md#rules-directories)).

A rule is defined with `rule <name> { ... }`, and a task uses it by the
same name with `rule.` in front: the rule `rule proto.cxx { ... }` in
`rules/proto.rules` is used by tasks as `use rule.proto.cxx`. The name of
the file doesn't matter.

Rule names may be dotted. The first part is the rule's **family**
(`proto` here): the rules of one family share the values a task sets for
them, as [param](#param) explains. A workspace rule may not have the name
of a builtin rule, nor a builtin rule's family (`cxx`, `cmake`, `meson`,
`http`, `googletest`, `oci`).

The same files define three other things that rules and tasks use:

- host programs, with `host`: programs installed on the machine that runs
  a job (see [Tools and host programs](tools-and-hosts.md));
- system libraries, with `syslib`: libraries installed on the machine (see
  [System libraries](../guide/system-libraries.md));
- toolchains, with `toolchain`: compiler suites and the like (see
  [Named toolchains](../guide/configurations.md#named-toolchains)).

## A first rule

This rule generates a C++ header from a template with a Python script. It
also hands the header to the rules that a task uses after it, so that a
C/C++ rule can compile against it:

```jolt
# rules/version.rules

# Python 3, with its standard library, from the machine that runs the job.
host python3 {
  switch config.os {
    case "linux" { dirs = ["/usr/lib/python3.12"] }
    case "macos" { dirs = ["/opt/homebrew/lib/python3.12"] }
  }
}

# Writes gen/version.h, which defines VERSION, and provides it and its
# directory as headers and incpaths.
rule version_header {
  param script: path
  param version: string
  use host.python3
  job {
    inputs  = [script]
    outputs = ["gen/", "gen/version.h"]
    run     = ["${host.python3}", script, version, "${out}/gen/version.h"]
  }
  provide headers += outputs(".h")
  provide incpaths += outputs("gen/")
}
```

Line by line:

- `host python3 { ... }` defines a **host program**: a program that must be
  installed on the machine that runs the job. Of the machine's programs, a
  job can run only those its rule names, so the rule has to say that it
  runs `python3`.
  `dirs` lists directories the program reads besides its executable, here
  Python's standard library. Where that is depends on the operating
  system, so the definition chooses with a `switch` on `config.os`, the
  operating system of the **configuration** the task is built in (a
  configuration is a named set of attributes in `jolt.workspace`, such as
  `linux-amd64-gcc`: target OS, architecture, toolchain).
- `rule version_header` starts the rule. Its two `param` lines declare
  what a task gives it: the script to run, a path, and the version, a
  string. Neither has a default, so a task that uses the rule must set
  both.
- `use host.python3` lets the rule's jobs run that host program.
- The `job` block declares one job. `inputs` lists the files its command
  reads: the script. `outputs` lists what it writes, relative to the job's
  output directory: the directory `gen/` and the file `gen/version.h` in
  it. `run` is the command, one list element per argument:
  `${host.python3}` is the executable of the host program, `script` and
  `version` are the params, and `${out}` is the job's output directory, so
  the script gets the version and the path of the file to write as its
  arguments.
- The two `provide` lines hand values to the rules after this one.
  `outputs(".h")` is the rule's outputs whose path ends in `.h`, which the
  rule provides under the name `headers`; `outputs("gen/")` is the output
  directory `gen/`, provided as `incpaths`. That is why the job declares
  the directory as an output besides the file.

A task uses the rule like this:

```jolt
# app/jolt.build
task app {
  v = use rule.version_header {
    script  = "gen_version.py"
    version = "1.4.0"
  }
  use rule.cxx.executable { use v }
  cxx.sources = ["main.cpp"]
}
```

- `use rule.version_header { ... }` uses the rule. The block after it is a
  **use block**: it sets the rule's params by their short names, for this
  rule only. `"gen_version.py"` becomes a path relative to the recipe, so
  the script is `app/gen_version.py`.
- `v = ` assigns the use to a **result**. Its fields are what the rule
  provides: `v.headers` and `v.incpaths`.
- `use rule.cxx.executable { use v }` passes every field of `v` that the
  C++ rule declares as a param to that rule: the generated header and its
  directory as an include path.

`main.cpp` can now `#include "version.h"`. When you build `app`, the rule
declares its job, the job runs the script in a [sandbox](sandbox.md), and
its `gen/version.h` is what the compile of `main.cpp` reads. The rest of
this page goes through the parts.

## param

A param is a named, typed value that a rule takes from the task that uses
it:

```jolt
rule example.gen {
  param protos: list<path>
  param mode: string in ["fast", "small"] = "fast"
  param defines: list<string> from cxx.defines per_file
}
```

A param line has, in this order:

1. a short name: a single identifier, no dots;
2. a [type](../language/types.md);
3. optionally `from <address>`: another address in task scope that the
   param reads (below);
4. optionally `in [...]` with the allowed values, or, for an `int` param,
   `in <min>..<max>` with the range of allowed values;
5. optionally `= <default>`;
6. optionally `per_file`, which lets a task give the param another value
   for some of its files (see [Per-file values](../language/file-blocks.md)).

The rule's body reads a param by its short name.

### How a task sets a param

A task sets a param in one of two places:

- in the rule's use block, by its short name: `use rule.example.gen {
  mode = "small" }`. The value is for that rule only.
- in **task scope**, the task's body outside its use blocks, by its
  **task-scope address** `<family>.<name>`, where the family is the first
  part of the rule's name: `example.protos` and `example.mode` here.

Rules of one family share their task-scope values: a task's `cxx.defines`
reaches every `cxx` rule the task uses. See
[How values reach rules](../language/data-flow.md).

`from <address>` gives a param another task-scope address, of any family,
a builtin one included. Above, `defines` is filled from the task's
`cxx.defines`, so the rule gets the same defines as the C/C++ rules
without the task repeating them. The rule's body, use blocks and the
`inherit` line of a use block still name it `defines`. An address must
have at least two parts.

### Allowed values

A value outside a param's allowed values is an evaluation error at the
assignment that gives it: `example.mode = "tiny"` in a task's body fails
at that line of the task, naming the task, the param, the value and the
allowed values. This holds for every rule, builtin or written in the
workspace, wherever the value is assigned: task scope, a use block, a
preset or a file block. A default outside the list is the same error at
the default.

An `int` param often has too many values to list. It declares a **range**
instead: its lowest and highest allowed value, both included, with `..`
between them. Either end may be left out, which means no limit on that
side:

```jolt
rule example.pack {
  param repeat: int in 1.. = 1 # 1 or more
  param level: int in 0..9 = 6 # from 0 to 9
  param memory: int in ..4096 = 512 # at most 4096
}
```

A value outside the range is the same kind of error as a value outside a
list, at the assignment that gives it. It names the limit in words:

```text
app/jolt.build:4:19: the task "app": example.level can't be 12; it is from 0 to 9
```

The bounds are numbers written out, not expressions, and only an `int`
or `int?` param takes a range. `none` is always allowed for an `int?`
param with a range. The page
[Tasks, parameters and dependencies](../language/tasks.md#a-range-for-an-int-parameter)
describes ranges in full.

### A default that reads the dependencies

A default may read `deps`, the artifacts of the tasks that the task
requires (see
[Named artifacts and dependencies](../language/artifacts.md)). A task
publishes its results as **named artifacts**, such as `headers` or `bin`,
each with fields; `deps.assets.files` is the field `files` of the
dependencies' artifacts named `assets`:

```jolt
rule pack.bundle {
  param files: list<path> = deps.assets.files
  use host.tar
  job {
    inputs  = files
    outputs = ["bundle.tar"]
    run     = ["${host.tar}", "cf", "${out}/bundle.tar"] + files
  }
}
```

`tar` is a host program that a `host tar` line in the rules directory
defines. A task that uses `rule.pack.bundle` and sets nothing bundles the
`assets` files of whatever it requires. The default is evaluated for each task
instance (a task with all of its parameters bound), once its dependencies
are known, and only when the param gets no value from its use block or
task scope. A task that requires two tasks with an `assets` artifact
bundles the files of both.

## job

A `job` block declares one job: a command, what it reads and what it
writes. Its fields:

| Field | Meaning |
| --- | --- |
| `inputs` | The workspace files the command reads, and files that other jobs produce. |
| `outputs` | The files the command writes, relative to the job's output directory `${out}`. An entry ending in `/` is a directory. |
| `run` | The command, as a list with one argument per element; or Python, `python [<script>, <arg>, ...]` or `python { <code> }`, which gets the rule's values as globals (see [Python jobs](python.md)). |
| `candidates` | Files the command may read, of which it reads only some; see [Candidates and depfile](#candidates-and-depfile). |
| `depfile` | The dependency file, relative to `${out}`, in which the command names the candidates it read. |
| `resources` | A block with the job's CPUs, memory and time limit; see [Resources](resources.md). |

Declaring inputs and outputs is what makes the job cacheable. The inputs'
contents are part of the job's fingerprint, so the job runs again when
one of them changes and not otherwise. The outputs are what Jolt keeps as
the job's artifact and hands to the jobs that read them.

### How the command runs

- `run` is executed directly, **without a shell**:
  `run = ["echo", "a b", "$HOME"]` passes exactly the two arguments
  `a b` and `$HOME`. Nothing splits words, expands variables or
  interprets `|` and `>`. To use shell syntax, run a shell as a
  [host program](tools-and-hosts.md#host-programs).
- The command starts in the directory of the recipe that defines the task,
  in the real workspace on the machine that runs it.
- The job runs in a [sandbox](sandbox.md). It can read only its inputs,
  the dependency artifacts and tools its rule reads, its toolchain (the
  configuration's compiler suite) and its host programs. It can write only
  its own directories. It has no network, unless its rule grants it the
  [network capability](#capabilities). A file the command needs and the
  job doesn't declare isn't there for it.

### What becomes of the outputs

- Jolt creates the parent directory of each declared output before the
  command starts; the command creates an output directory itself.
- After the command succeeds, each declared output must exist; a missing
  one fails the job, naming it. Files the command writes that aren't
  declared outputs are left out of the artifact.
- An output that ends with `/`, such as `"sdk/"`, is a directory: every
  file the command writes below it is part of the artifact. Use one when
  you can't list the files beforehand. It must exist after the command (it
  may be empty), and other jobs read it as one path. Empty directories
  below it, and the directory itself if it is empty, are kept in the
  artifact as empty directories, and are created empty wherever the
  artifact is put; a link may name one.
- A symbolic link among the outputs is kept as a link, never followed:
  the artifact holds its path and target, and every place the artifact is
  put (`.jolt/out`, a dependent job's sandbox, the shared cache) gets the
  same link. Its target must be relative and name a file or directory of
  the same artifact, an empty directory included; a link to a directory
  is fine. The job fails, with an error naming the job, the link and its
  target, when a link's target:
    - is absolute (`/bin/busybox`);
    - leads outside the artifact (`../../busybox`);
    - names nothing in the artifact, which includes a cycle of links.

> TODO(docs): creating the parents of declared outputs is what the code
> does today (src/engine/execute.cpp), but no requirement states it.

### Candidates and depfile

Some commands read only a few of the files they could read: a protobuf
compiler reads the `.proto` files its source imports, out of every
`.proto` file of the project. If you list all of them as `inputs`, the
job runs again whenever any of them changes, also one it never read. If
you list only some, the sandbox hides the others and an import fails.

`candidates` and `depfile` solve this. Declare the files the command
*may* read as `candidates`, and have the command write a `depfile`, a
dependency file that names the ones it *did* read. The job then runs
again only when one of those changes, the way a
[compile does with its headers](../caching.md#headers):

```jolt
rule proto {
  param src: path
  param imports: list<path>
  use host.sh
  job {
    inputs     = [src]
    candidates = imports
    depfile    = "gen/deps.d"
    outputs    = ["gen/api.pb.cc"]
    run        = ["${host.sh}", "-c", "..."]
  }
}
```

The job always reads `src`, so that is an input. It may read any of
`imports`, so those are candidates. Its command (elided here) writes
`gen/api.pb.cc` and, into `gen/deps.d`, the names of the imports it
read. A task that uses the rule gives it every file it may import, for
example with `proto.imports = glob("proto/**/*.proto")`.

The rules:

- `candidates` is a `list<path>`: workspace files and files that other
  jobs produce. They are in the job's sandbox like its inputs, but count in
  its fingerprint only by their paths. Adding, removing or renaming a
  candidate reruns the job.
- `depfile` is a path relative to `${out}`. The command writes it in the
  Makefile format of `gcc -MD`: `target: file file ...`, with a backslash
  at the end of a line to continue it and a backslash before a space in a
  path. A relative path in it is relative to the directory the command
  starts in.
- Once the command succeeds, the candidates the depfile names are the ones
  the job read: their contents give the job's fingerprint, and an
  **include record** of them (the list of the files read, with the hashes
  of their contents) is kept in the cache, as for a compile. The next
  build finds the record whose candidates still have the same contents,
  and with it the job's artifact; changing a candidate that the job didn't
  read doesn't rerun it.
- The job's `inputs` still count by their contents, whether the depfile
  names them or not.
- A job declares both `candidates` and `depfile`, or neither: one without
  the other is an error naming the job and the line.
- The job fails, naming it and the depfile, if the depfile is missing
  after the command succeeds or can't be read in that format, or if it
  names a file that is neither a candidate nor an input; the error names
  that file too.
- The depfile isn't part of the job's artifact unless it is also one of
  its `outputs`, or below one of its output directories.

### Capabilities

The sandbox gives a job no network, no devices and no secrets. Some jobs
need one of them: a job that fetches packages, a test that talks to a
board on a serial port, an upload that needs a token. A **capability** is
a permission beyond the sandbox that a rule grants its jobs:

| Capability | What the job gets |
| --- | --- |
| `caps.network` | The network of the machine that runs it instead of the sandbox's private loopback. |
| `caps.kvm` | `/dev/kvm`, read and write, on a machine that has it. |
| `caps.device.<name>` | The device the machine declares as `<name>`, one job at a time. |
| `caps.sandbox` | Never audited, so that the Jolt sandboxes the job starts can detect their own jobs' violations; it stays confined ([Sandbox](sandbox.md#capabilities)). |
| `caps.emulation` | The interpreters of the emulators registered with binfmt_misc without the `F` flag, such as qemu-user, so that programs of other architectures run ([Sandbox](sandbox.md#32-bit-and-emulated-programs)). |
| `caps.secret.<name>` | The secret `<name>`, as `$JOLT_SECRET_<NAME>` and the file `secrets/<name>` of its temp directory. |

A rule grants one with `use caps.<name>` in its body, like
`use host.<name>`, and every job the rule declares gets it:

```jolt
rule fetch.npm {
  use host.npm
  use caps.network
  job {
    outputs = ["node_modules/"]
    run     = ["${host.npm}", "ci"]
  }
}
```

A task can also grant a capability, to the jobs of one rule it uses,
builtin rules included. It does so in that rule's use block; the task's
other rules don't get it:

```jolt
task app.image {
  use rule.oci.build {
    use caps.network
  }
}
```

`use caps.<name>` belongs in a rule or a use block only: in a task body, a
component, a class or a preset it is an error. Any other capability is an
error that lists the capabilities there are. A secret's name is in lower
case: `caps.secret.signing_key`.

Of a job's capabilities, only the names are part of its fingerprint, so granting or removing one runs the job again. Nothing else of them is:
not what the network serves, not a device's path, not a
secret's value, not an emulator. A job with capabilities is cached and
shared like any other, so Jolt can't notice that a server now answers
differently. Keep the job's result reproducible yourself, for example by
pinning versions or checking checksums in its command, and keep secrets
out of its outputs. See [The sandbox](sandbox.md#capabilities) for what
such a job can reach and read, and for where a machine declares its
devices and secrets.

In a [remote build](../remote-builds.md), jobs run on the **workers** of
a build cluster, and its **scheduler** assigns jobs to them. A
job with `caps.kvm`, `caps.emulation`, a device or a secret runs only on a
worker that offers it (network every worker has). A job no worker can run
fails after the scheduler's wait for a worker, naming the job and the
capability.

### for each

A rule often needs one job per file rather than one job for all of them.
One job per file means one cached result per file: when one file changes,
only its job runs again, and the jobs can run in parallel.

`for each <x> in <list> { ... }` repeats its body for each element of the
list; each `job` block inside declares one job per element. The list is
evaluated once, before the first element, so the loop always ends (see
[Loops are bounded](../language/expressions.md#loops-are-bounded)).

```jolt
rule proto.cxx {
  param protos: list<path>
  tool protoc = task protobuf

  for each p in protos {
    job {
      inputs  = [p]
      outputs = ["gen/", "gen/${p.stem}.pb.cc", "gen/${p.stem}.pb.h"]
      run     = ["${protoc}", "--cpp_out=${out}/gen", "-I", p.dir, p]
    }
  }
  provide sources += outputs(".pb.cc")
  provide headers += outputs(".pb.h")
  provide incpaths += outputs("gen/")
}
```

For a task that sets `protos` to three files, the rule declares three
jobs. In each, `p` is one of the files: `p.stem` is its file name without
the extension and `p.dir` its directory, so the job of `api.proto` writes
`gen/api.pb.cc` and `gen/api.pb.h`. The `tool` line makes the program
that the task `protobuf` builds available as `${protoc}` (see
[Tools](tools-and-hosts.md#tools)). After the loop, `outputs(".pb.cc")`
is the `.pb.cc` files of all three jobs.

### One job per file a job writes

Sometimes the parts of the work are known only once a program has run.
The suites of a test program are an example: only the program can list
them, so the recipe can't hold a list to loop over. For this, one job
writes one file per part into an output directory, and
`for each <x> in outputs("<dir>/<pattern>")` declares a job per file it
wrote there.

The pattern holds `*` (within one path part) or `**` (across parts), as
`glob` does, and starts with an output directory of an earlier job of the
same rule. That job is called the *creating job*. Its files are taken
sorted by path.

```jolt
rule suites.run {
  tool tests = task app.tests

  job {
    outputs = ["suites/"]
    run     = ["${tests}", "--list-suites", "${out}/suites"]  # writes suites/<suite>.txt
  }
  for each f in outputs("suites/*.txt") {
    job {
      inputs  = [f]
      outputs = ["${f.stem}.xml"]
      run     = ["${tests}", "--input-file", f, "--junit", "${out}/${f.stem}.xml"]
    }
  }
  export report { files: list<path> = outputs(".xml") }
}
```

The first job is the creating job: it runs the test program, which
writes one file per suite into `suites/`. The loop then declares one job
per file. If the program wrote `suites/Parser.txt` and `suites/Lexer.txt`,
there are two jobs, which write `Lexer.xml` and `Parser.xml`. The last
line puts every `.xml` file into the task's artifact `report` (see
[Artifacts: export](#artifacts-export)).

When the body is evaluated:

- It is evaluated once the creating job has succeeded, once per file,
  with the variable bound to the file as an output of the creating job:
  `f.stem` is `"Parser"` for `suites/Parser.txt`.
- It may hold job blocks, `let`, `switch` and `for each` over a list, and
  read the rule's params, `deps` and the variable.
- A param, tool, use, export or provide line in it is an error, and so is
  another `for each` over `outputs("<dir>/<pattern>")`. These are
  reported when the task is evaluated.
- An error in the body itself, such as a type error, fails the build with
  its location, the creating job and the file.

The created jobs are ordinary jobs of the task:

- They are checked like declared jobs and run in the sandbox with what
  the rule grants.
- They use the configuration's toolchains as declared jobs do (a
  `python { ... }` job runs the python toolchain's interpreter with its
  packages, a `java.compile` the JDK with the lock's jars).
- They may set `keep_going` and `after_failure`.
- They are cached. Their fingerprint covers the rule, the location of the
  job block, the file, and the files of the creating job they read by
  content: when the creating job runs again and only one file changed,
  only the job of that file runs again.

What happens to them depends on the creating job. When it is a cache hit,
its jobs are created from the names of the files in its artifact, without
running it; on a cluster the client (the `jolt` process you run) needs
only those names. When it fails, no job is created.

`outputs(<suffix>)` in a later job, an export block or a provide line
covers the created jobs' outputs too: a job that reads them waits for
them, and the task's artifacts hold them. `jolt build <task>:<output>`
may name a created job's output, as for the jobs of the builtin listing
jobs.

Limits and errors:

- The files below the directory may have only the characters `A-Z`,
  `a-z`, `0-9`, `.`, `_`, `-`, `+` and `/` between parts in their names,
  no part `.` or `..`, and at most 255 bytes. A creating job that writes
  another name fails.
- A creating job that writes more than 10000 files the pattern matches
  fails.
- Two jobs of a task that declare the same output fail the build.
- `outputs()` with `*` or `**` anywhere but as the list of such a
  `for each` is an error.
- A pattern that doesn't start with an output directory of an earlier job
  of the rule is an error.

## Placeholders

A job's fingerprint must be the same on every machine, or a result built
on one machine could never be reused on another. But some locations
differ from machine to machine: where the job's output directory is,
where `python3` is installed. Such locations are written as
**placeholders**. They stay symbolic in the job and in its fingerprint,
and are filled in on the machine that runs the job, so the same job has
the same fingerprint everywhere.

| Placeholder | Is |
| --- | --- |
| `${out}` | The job's output directory. |
| `${cpus}` | The number of CPUs the job was given (see [Resources](resources.md)). |
| `${host.<name>}` | The executable of a host program the rule uses. |
| `${<tool>}` | The program of a tool task (see [Tools](tools-and-hosts.md#tools)). |
| `${<tool>.<program>}` | One of a tool task's named programs. |
| `${root}` | In `export env` only: the directory where the outputs of all of a task's jobs are staged together. |

Input paths, such as `p` in the `for each` example, and outputs of other
jobs stay symbolic too: they become real paths on the machine that runs
the job.

A placeholder isn't a syntax of its own. `out`, `cpus`, `host.<name>`, a
tool's name and `root` are names whose values are placeholders, and
`${out}` is ordinary [string interpolation](../language/expressions.md#evaluation-time-and-job-time),
evaluated with the recipe. Three things follow from that:

- These names exist only in rules, and `root` only in `export env`.
- A string that holds a placeholder can't be used where evaluation needs
  its text, such as in `replace` or as a job's `outputs`: the text isn't
  known until the job runs.
- `\${HOME}` is the way to hand `${HOME}` to a shell unexpanded.

## outputs

`outputs(suffix)` returns the outputs of the jobs that this rule has
declared so far whose path ends with `suffix`, usually an extension:
`outputs(".pb.cc")`. "So far" means the jobs declared above the call in
the rule's body. Use it:

- to provide outputs to the next rule ([provide](#provide));
- to define artifacts ([Artifacts: export](#artifacts-export));
- as inputs of a later job of the same rule, which then waits for the
  jobs that produce them.

It also covers the outputs of the jobs that the rule's `for each` over
`outputs("<dir>/<pattern>")` blocks so far create (see
[One job per file a job writes](#one-job-per-file-a-job-writes)).

## Artifacts: export

A job's outputs reach other tasks, and you, only as part of a **named
artifact** of the task: named artifacts are what `jolt build` leaves in
`.jolt/out`, and what the tasks that require this one read. A rule
defines named artifacts with `export <artifact> { <field> = <value> }`:

```jolt
host pandoc

rule docs.html {
  param pages: list<path>
  use host.pandoc
  for each p in pages {
    job {
      inputs  = [p]
      outputs = ["${p.stem}.html"]
      run     = ["${host.pandoc}", "-o", "${out}/${p.stem}.html", p]
    }
  }
  export html {
    files: list<path> = outputs(".html")
  }
}
```

A task that uses `rule.docs.html` publishes an artifact named `html`,
whose field `files` holds the HTML file of every page.

A field may declare its type, as a param does (`files: list<path>`
here). A task can add to the artifact with an export block of its own; a
task's export block for that artifact is then converted to the declared
type.

A rule can also read artifacts:

- its own task's artifacts, including what the task's export blocks
  added, as `exports.<artifact>.<field>`;
- the artifacts of its task's dependencies, as `deps.<artifact>.<field>`.

See [Named artifacts and dependencies](../language/artifacts.md).

### Only needed jobs run

A job runs only when it is **needed**: when it produces part of an artifact
that the build asked for, or when a job that runs reads one of its outputs.
A job whose outputs end up in no artifact and that no other job reads is
never run.

This matters for a rule whose job is run for its effect rather than for
its files, such as running tests. Such a rule with no export declares a
job that nothing needs, and the tests never run. Give the job's output to
an artifact:

```jolt
rule unittests {
  param filter: string = "*"
  tool tests = task app.tests
  job {
    outputs = ["report.xml"]
    run     = ["${tests}", "--gtest_filter=${filter}", "--gtest_output=xml:${out}/report.xml"]
  }
  # The report is the artifact the build asks for, so the job runs.
  export report { files = outputs(".xml") }
}
```

## provide

`export` hands values to other tasks. `provide` hands values to the other
rules of the *same* task: it is how a code generator gives its generated
sources to the C/C++ rule that the task uses after it, as in
[A first rule](#a-first-rule).

`provide <name> += <list>` names a value by its short name. Where the
value goes depends on how the task uses the rule:

- When the task assigns the use to a result (`pb = use rule.proto.cxx`),
  the value is the field `pb.<name>` of the result. The task passes it to
  the rules after it in their use blocks.
- Otherwise it is added to the task-scope value `<family>.<name>` of the
  rule's own family, for the rules of that family listed after this one.

A rule can't provide into another family's values:
`provide cxx.sources += ...` is an error. See
[How values reach rules](../language/data-flow.md#provides-one-rule-feeds-the-next).

Earlier versions of the language spelled the statement `provides`. That
spelling still parses, with the same meaning, but a file that holds it
isn't in canonical format: `jolt build` fails on it until `jolt fmt`
rewrites it to `provide`. The files of a remote include (an included
workspace fetched as an archive) are read as they are, so a remote
include that still says `provides` builds.

## switch in a rule

A rule may use [switch](../language/switch.md) on its params or on the
configuration, for example to declare a different job for a shared
library. The builtin rules in [the reference](../reference/builtin-rules.md)
do exactly that.

Next: [Python jobs](python.md).
