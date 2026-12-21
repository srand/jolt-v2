# Tasks, parameters and dependencies

## Tasks

A **task** is a named, parameterizable unit of work, defined in a
`jolt.build` with `task <name> { ... }`. Most tasks apply one or more
[rules](data-flow.md), which declare the jobs that do the work:

```jolt
task net {
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp")
}
```

A task name is one or more parts joined by `.`, such as `jolt.lib` or
`gopp.protoc_gen_gopp`. Each part starts with an ASCII letter or `_` and
holds only ASCII letters, digits and `_`: `net-utils` and `gfx.2d` are
errors that name the task, the part that breaks the rule and where it is
defined. Preset, rule, class and component names follow the same rule, and
so does each task name a class generates from `${name}`. Configuration
names may also hold `-`, as in `linux-amd64-gcc`.
A dotted name is still one name: you always refer to the task by its full
name, and the parts don't group tasks or change how names are looked up.

Task names are unique across the workspace. Two definitions of one name are
an error naming both files and lines.

A task that uses no rule is useful too. It builds the tasks it requires,
and building it delivers their artifacts:

```jolt
# Everything a release needs.
task release {
  requires = [app, docs, tools.cli]
}
```

The task named `default` is what `jolt build` (and a bare `jolt`) builds
when no task is named. It is an ordinary task, usually one like `release`
above.

## Parameters

A task declares **parameters** with `param`:

```jolt
# The networking library.
task net {
  # Build without optimization, for debugging.
  param debug: bool = false
  # The event loop to build in.
  param backend: string in ["epoll", "io_uring"] = "epoll"
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp") + ["backend/${backend}.cpp"]
  switch debug {
    case true { cxx.optimize = "none" }
    case false { cxx.optimize = "speed" }
  }
}
```

The form is `param <name>: <type>`, then optionally `in [...]` with the
allowed values, then optionally `= <default>`. A parameter without a
default must be bound; building the task without binding it is an error
naming the task and the parameter. A value outside the allowed values is
an error naming the parameter, the value and the allowed values. Given in a
`requires` entry, as `requires = [lib { backend = "kqueue" }]`, the error
is at that value, in the recipe that requires the task.

The task's body reads a parameter by its name, in expressions, in
interpolation (`${backend}`) and as the subject of a
[switch](switch.md). A parameter is the task's own input; it is bound only
on the command line or by a `requires` entry, never assigned in the body.

### Binding parameters on the command line

A **build request** names a task, binds parameters after one `:`, as
`<param>=<value>` separated by commas, and picks a configuration with
`@<config>`:

```sh
jolt build net                                   # defaults: debug=false, backend=epoll
jolt build net:debug=true
jolt build net:backend=io_uring,debug=true
jolt build net:debug=true@linux-arm64-gcc        # in another configuration
jolt build net@linux-amd64-gcc net@linux-arm64-gcc   # both, in parallel
```

Binding a parameter the task doesn't declare is an error listing the
parameters it does declare. Quote values that your shell would expand:
`jolt build jolt.verify:filter='DSL001*'`. An unquoted value ends at the
next `,`, `@` or `:`; a value that holds one of them is quoted inside the
request, with single or double quotes that aren't part of the value, so the
shell passes them on: `jolt build "unittests:filter='A*:B*'"`. The form with
one colon per parameter, `net:backend=io_uring:debug=true`, is an error
whose hint gives the form with commas.

### Task instances

A **task instance** is a task with every parameter bound, in one
configuration. It is what Jolt builds and caches. Two requests for the same
task with the same parameter values, in configurations that agree on every
attribute the task reads, are one task instance, built once, however many
paths lead to it.

In messages, a task instance is written in the command-line form, with
every parameter: `net:debug=true,backend=epoll@linux-amd64-gcc`. Its named
artifacts land in `.jolt/out/<config>/<task>/<artifact>/`, where the task
part gets `+<param>=<value>` for each parameter bound to a value other than
its default, as in `.jolt/out/linux-amd64-gcc/net+debug=true/archive/`.

## Dependencies: requires

`requires` lists the tasks a task depends on:

```jolt
task app {
  use rule.cxx.executable
  requires    = [net, util]
  cxx.sources = ["main.cpp"]
}
```

What a dependency gives the task depends on the rules: `rule.cxx.executable`
compiles against the dependencies' headers and links their libraries. See
[Named artifacts and dependencies](artifacts.md). A dependency never makes
a job wait for more than the artifacts its rules actually read: the compile
of `main.cpp` waits for the headers of `net`, not for its library.

A `requires` entry can do more than name a task:

| Entry | Meaning |
| --- | --- |
| `net` | The task `net`, with its defaults, in this task's configuration. |
| `net { debug = true }` | `net` with parameters bound. |
| `firmware@cortex-m4-gcc` | `firmware`, built in another configuration. |
| `firmware@cortex-m4-gcc { debug = true }` | In another configuration, with parameters bound after it. |
| `codegen@exec` | Built for the execution platform of the jobs that use it, such as a generator that runs during a cross build. |
| `private zlib` | Visible to this task, but not passed on to the tasks that require this one. |
| `syslib.openssl` | A library installed on the machine. See [System libraries](../guide/system-libraries.md). |

```jolt
task net {
  use rule.cxx.library
  requires    = [util { debug = true }, private zlib, syslib.openssl]
  cxx.sources = glob("src/*.cpp")
}

# The board image: firmware for the microcontroller, and the companion
# program for the configuration the image is built in.
task image {
  requires = [firmware@cortex-m4-gcc, companion]
}
```

A dependency is built in the configuration of the task that requires it
unless its entry switches it. `jolt build image@linux-amd64-gcc` builds
`companion@linux-amd64-gcc` and `firmware@cortex-m4-gcc`. `exec` is
reserved for the execution platform and can't name a configuration.

A task can pin its configuration with `use config.<name>` in its body. Its
instances are then always built in that configuration: `jolt build test`
builds it there without `@`, and so does a task of another configuration
that requires it.

```jolt
task test {
  use config.py-env
  use rule.googletest.run
  requires = [app.tests]
}
```

Requesting it with `@` and another configuration, or a `requires` entry
that names another configuration for it, is an error naming the task and
both configurations. A task has at most one `use config` line, and a
component, class or preset can't have one.

### Which configuration a task instance is built in

Jolt decides it by the first of these that applies:

1. the task's own `use config.<name>`;
2. the `@<config>` of the request, `requires` entry or
   [tool](../rules/tools-and-hosts.md#tools) that names the task; `@exec`
   is the execution platform of the configuration of the task whose entry
   or tool it is;
3. for a dependency or a tool, the configuration of the task that requires
   it or whose rule uses it;
4. for a request without `@`, `default_config` in `jolt.workspace`, or the
   builtin configuration `host` without one.

So a configuration passes down through every level of `requires`. With
`jolt build image@linux-amd64-gcc`, where `image` requires
`firmware@cortex-m4-gcc` and `firmware` requires `hal`, `hal` is built in
`cortex-m4-gcc`: it follows `firmware`, not the request.

`@exec` names the configuration `<name>.exec`, the execution platform of
the configuration `<name>`. When the configuration runs its jobs on its own
OS and architecture (it has no `exec` block of another platform) and
neither its config block nor its `exec` block applies
[presets](../guide/configurations.md#build-variants-presets-for-a-configuration),
`<name>.exec` is `<name>` itself: in `linux-amd64-gcc`, `codegen@exec`
and `codegen` are one task instance, built once.

When the execution platform is another OS or architecture, as for
`cortex-m4-gcc` with its `exec` block for `linux`/`amd64`,
`cortex-m4-gcc.exec` is a build for that machine: it has the `exec`
block's `os` and `arch` and its presets, the same `toolchain`, as the
builtin toolchain of each kind (a named toolchain's version, drivers and
task don't carry over), and none of the configuration's other attributes.
`sysroot`, `root` and attributes of your own, such as `board`, describe the
target, so a tool built `@exec` that reads `config.board` fails with an
error naming `board` and `cortex-m4-gcc.exec`.

`@exec` belongs in a `requires` entry or a tool, where there is a
requiring task whose execution platform it names. A request can't name an
execution platform: `jolt build codegen@exec` and
`jolt build codegen@cortex-m4-gcc.exec` are errors that say so.

`host` names the builtin configuration wherever a configuration is named,
as in `default_config = host`, `lib@host` or `use config.host`, and a
`config host` block is an error.

Requiring a task that doesn't exist is an error naming the task and the
location of the entry.

### Tasks that require each other

Tasks may require each other, directly or through other tasks. A `requires`
entry only says whose artifacts a task's jobs may read; no task waits for
another. What a build orders is its jobs: each waits for the artifacts it
reads and for nothing else.

```
task a {
  requires    = [b]
  cxx.sources = ["a.cpp"]
  cxx.headers = ["include/a.h"]
  export headers { incpaths = ["include"] }
  use rule.cxx.library
}

task b {
  requires    = [a]
  cxx.sources = ["b.cpp"]
  cxx.headers = ["include/b.h"]
  export headers { incpaths = ["include"] }
  use rule.cxx.library
}
```

The compiles of `a` read the headers of `b`, and those of `b` the headers
of `a`; neither waits for the other's objects or archive, and `jolt build a`
builds nothing of `b`. A task that requires `a` links both archives, each
once. This holds for every rule, not only the C and C++ ones: what decides
is which artifacts the rules' jobs read.

- A task never sees its own artifacts through such a cycle: `deps` holds
  those of the other tasks, each once, where its `requires` entries, in
  order, first reach it, and its own are `exports`. However many tasks
  require each other, and however densely, each is collected once.
- A cycle of jobs is an error: two shared libraries that require each
  other, since the link of each reads the other's library. The error names
  the jobs and the artifacts between them:
  `a dependency cycle: the job "a@... cxx.link liba.so" -> the artifact
  "shared" of "b@..." -> the job "b@... cxx.link libb.so" -> ...`.
- Artifacts whose export blocks read each other, as
  `export headers { defines += b.headers.defines }` in `a` with the same of
  `a` in `b`, are an error naming the artifacts and where they are read.
- A task that names itself in its own `requires` is an error.
- A tool, a toolchain task and a root task are built before the tasks that
  use them: one that requires such a task back is still a dependency cycle.

## Jobs that run on your machine: local

`local = true` keeps a task's jobs on your machine in a
[remote build](../remote-builds.md), for jobs that need what only it has,
such as a push with your registry credentials:

```jolt
task app.push {
  local    = true
  requires = [app.image]
  use rule.docker.push
}
```

`jolt build --remote app.push` runs every job of `app.push` on your machine
and never sends one to the scheduler; the jobs of `app.image` run on the
cluster as usual. A local job uses your machine's own toolchain, found and
identified as in a local build, not the one the scheduler chose for the
cluster; without it, the job fails as in a local build. A cluster job that
reads a local job's artifact is sent only once that artifact has been
uploaded to the shared cache, and fails, naming the local job, the artifact
and why, if the upload fails, for example with a developer's read-only
token. Without `--remote`, `local` changes nothing. It is `false`
by default and set as `requires` is: in a task body, also in a `switch`
case, by a class's task block or a component's `task <name> { ... }` block
for the tasks they generate, and inherited by a derived task from its base
task, which can set it back with `local = false`. It is not part of any
fingerprint: the jobs hit the same cache entries whether the task is local
or not. A value that isn't a bool, such as `local = "yes"`, is an error
naming `local`, the value and its location.

## Environment variables

A recipe can't read the environment. A task's `env` list names the
variables of the client's environment that are passed into its jobs; see
[No hidden inputs](hermetic.md#environment-variables).

Next: [How values reach rules](data-flow.md).
