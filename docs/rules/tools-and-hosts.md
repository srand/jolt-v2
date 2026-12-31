# Tools and host programs

A job's command runs programs, and a job runs in a
[sandbox](sandbox.md) that hides every program the job hasn't been given.
This page is about how a rule that you write (see
[Rules and jobs](writing-rules.md)) gives its jobs the programs they run.

There are three kinds of programs:

- The **toolchain**: the compiler suite of the configuration the task is
  built in, such as gcc. The C/C++ [primitives](primitives.md) use it for
  you; a rule doesn't name it.
- A **tool**: a program built by a task of the workspace, such as `protoc`
  built from source. Jolt builds it before the jobs that run it.
- A **host program**: a program installed on the machine that runs the
  job, such as `python3`, `cmake` or `sh`. Jolt doesn't build or install
  it; the machine must have it.

Which to choose: a tool makes the build independent of what is installed
on a machine, and every machine runs the same program. A host program is
less to set up, but it is a dependency on the machine, not on the
workspace: every machine that runs the job must have it, your colleagues'
machines and the workers of a build cluster included. Prefer a tool built
by a task, or a download, when you can.

## Tools

`tool <name> = task <task>` in a rule makes the program of another task
available to the rule's commands as `${<name>}`:

```jolt
rule proto.cxx {
  param protos: list<path>
  tool protoc = task protobuf@exec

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

The `tool` line names the task `protobuf` as the **tool task** and calls
its program `protoc` inside this rule. Each job's command starts with
`${protoc}`, which becomes the path of that program on the machine that
runs the job. A task that uses `rule.proto.cxx` doesn't have to require
`protobuf` or build it first: the rule's jobs wait for it.

What the tool task must offer:

- The tool task needs a named artifact `bin`. `rule.cxx.executable`
  defines one whose field `program` is the executable; `rule.cmake`
  defines one when you set `cmake.programs`; other tasks can add one with
  `export bin { ... }`.
- `${protoc}` is the tool's `program`. A tool can also have several named
  programs, in the `programs` field of its `bin` artifact, a map from name
  to file; `${binutils.objcopy}` runs the program named `objcopy` of the
  tool `binutils`.

How the jobs get it:

- The tool task's whole `bin` artifact is staged, read-only, in the sandbox
  of every job of the rule. Shared libraries placed beside the program,
  as `rule.cxx.executable` does, are found.
- A job of the rule waits only for the jobs that produce the tool's `bin`
  artifact, not for the tool task's other artifacts.
- The fingerprints of those jobs are part of the job's fingerprint: a new
  `protoc` regenerates the code.

Which configuration the tool is built in:

- Without `@<config>`, the tool is built in the task's own configuration,
  the configuration of the task that uses the rule.
- `@exec` builds the tool for the **execution platform** of the jobs that
  run it: the OS and architecture those jobs run on. This matters when
  cross-compiling. In a configuration that targets an ARM board and builds
  on x86-64 machines, a `protoc` built in the task's own configuration
  would be an ARM program that the build machine can't run. The generator
  must run on the build machine, not on the target, and `@exec` says so.

When the task using the rule is evaluated, these are errors naming the
tool, the tool task and the location of the `tool` line:

- the tool task has no `bin` artifact;
- a job uses `${<name>}` and the artifact has no `program`;
- a job uses `${<name>.<program>}` and there is no such named program (the
  error lists the ones there are);
- a program names no file or more than one.

## Tool params

A `tool` line fixes the program in the rule. A param of the type `tool`
makes the program a parameter of the rule instead, so that each task
chooses it: a host program by default, or the program of a task. Use it
when most workspaces have the program installed but some want to build
their own, or when a task needs another version than the rest.

```jolt
rule idl.gen {
  param idlc: tool = host.idlc
  param idls: list<path>
  job {
    inputs  = idls
    outputs = ["gen/"]
    run     = ["${idlc}", "--out=${out}/gen"] + idls
  }
}
```

```jolt
task api {
  use rule.idl.gen { idls = ["api.idl"] }
  idl.idlc = task idlc@exec        # or, for this use only: idlc = task idlc@exec
}
```

The rule's command runs `${idlc}` without knowing where it comes from. By
default it is the host program `idlc`, which a `host idlc` line defines
(see [Host programs](#host-programs)). The task `api` chooses the program
that the task `idlc` builds instead, by setting the param at its
task-scope address `idl.idlc` (the rule's family, then the param's name).

The value:

- The value is `host.<name>`, a host program, or
  `task <task>[@<config>]`, written as on a `tool` line.
- Like any param it may have a default, and a task sets it in task scope
  as `<family>.<name>` or by its short name in the use block; `inherit`,
  presets and `from` apply to it as to other params (see
  [param](writing-rules.md#param)).

What `${<name>}` runs:

- When the value is a host program, the param works as if the rule had
  `use host.<name>`: `${<name>}` is `${host.<name>}`, resolved on the
  machine that runs the job, and `${<name>.<program>}` is an error.
- When the value is a task, the param works as a `tool` line naming it:
  the task's `bin` artifact is staged, `${<name>.<program>}` runs one of
  its named programs, and the jobs wait for the jobs that produce the
  artifact. Without `@<config>`, the task is built in the configuration of
  the task that uses the rule.

What a job gets, and its fingerprint:

- A job gets the host programs and tools of the tool params its command
  runs, and no others: a plugin that a job doesn't run isn't needed on the
  machine, and isn't part of its fingerprint.
- The param counts in the job's fingerprint by the program it gives the
  job (the host program's identity, or the tool's fingerprint), not by
  its address.

Errors:

- A value of another type, such as the string `"idlc"`, is the type error
  that any param gives, with the expected type `tool`.
- `host.<name>` or `task ...` where another type is expected is the same
  error with the actual type `tool`.
- A host program that isn't defined, and a task that doesn't exist, are
  errors naming them.
- A tool param's task without a `bin` artifact, or without the program a
  job runs, is an error naming the param, the task and where the value
  was set.
- `tool` is not a type of a task's, component's or class's params, nor an
  element type of a list or map.
- A rule can't have a `tool` line and a param of the same name.

A tool task can be built with any rule that gives it a `bin` artifact.
This one builds `protoc` with `rule.cmake`, from sources that the task
`protobuf_src` downloads; `cmake.programs` is what gives it the `bin`
artifact:

```jolt
task protobuf {
  use rule.cmake
  requires       = [protobuf_src]
  cmake.srcdir   = protobuf_src.download.dir
  cmake.libs     = ["protobuf"]
  cmake.programs = ["protoc"]
}
```

## Host programs

A host program is a program that is already installed on the machine that
runs the job. A job can't run a program of the machine just because it is
on `PATH`: the rule has to name it, so that Jolt knows what the job
depends on and can make it part of the job's fingerprint.

A host program is defined once, with `host <name>`, in a `*.rules` file
in the workspace's rules directory, and used by rules with
`use host.<name>`:

```jolt
host sh

host python3 {
  switch config.os {
    case "linux" { dirs = ["/usr/lib/python3.12"] }
    case "macos" { dirs = ["/opt/homebrew/lib/python3.12"] }
  }
}

rule codegen {
  param script: path
  use host.python3
  job {
    inputs  = [script]
    outputs = ["gen.h"]
    run     = ["${host.python3}", script, "${out}/gen.h"]
  }
  export generated { files = outputs(".h") }
}
```

`host sh` defines the host program `sh`; a program that is one
self-contained executable needs no more. `host python3` also lists
`dirs`: Python reads its standard library, which the sandbox would
otherwise hide. The rule `codegen` uses `python3`, and its command runs
it as `${host.python3}`.

Finding the program:

- `${host.<name>}` is the program's executable. When the job is staging
  (being prepared to run), `<name>` is looked up on the `PATH` of the
  client (or worker) process on the machine that runs the job. The client
  is the `jolt` process you run; a worker is the process that runs jobs
  on a machine of a build cluster. If the program isn't found, the job
  fails naming the program and the machine.
- `dirs` lists directories that jobs using the program may also read, such
  as its standard library. An entry is absolute, or starts with `./` or
  `../` and is relative to the directory of the resolved executable, after
  symbolic links are followed. The last part of an entry may hold `*`:
  `dirs = ["../share/cmake-*"]` finds the data directory of a cmake
  installed in a Nix store path. A listed directory that doesn't exist on
  the machine fails the job, naming it.
- `path` names a program by its absolute path instead; see
  [A program at a fixed path](#a-program-at-a-fixed-path).
- A definition can choose its `dirs` and its `path` with a switch on the
  configuration, as above. The attributes it reads count as reads of the task instance.

The fingerprint:

- The fingerprint of each job of the rule includes the name and the content
  hash of the executable of every host program the rule uses. Replacing
  `/usr/bin/python3` with a different executable reruns the job; the same
  executable at another path on another machine gives the same
  fingerprint.
- The contents of `dirs` are not hashed: a change in Python's standard
  library alone doesn't rerun the job.
- In a Nix shell, a host program whose executable lies in a store path of
  the shell's closure is identified by that store path's name and its
  path in it instead (see
  [Building in a Nix shell](../remote-builds.md#building-in-a-nix-shell)).

Where the lines may stand, and errors:

- `use host.<name>` belongs in rules, and in a task's use blocks (below).
  Anywhere else in a task, or in a component, a class or a preset, it is
  an error naming its location.
- Using a host program that isn't defined is an error naming it and the
  use line.
- Two definitions of one host program are an error naming both.

### A program at a fixed path

Some programs start another one by its absolute path, whatever `PATH` says.
The most common case is the shell: `make` runs the commands of a makefile
with `/bin/sh`, and so do Perl's pipes and C's `system()`. The file
`/bin/sh` isn't in a job's sandbox unless the job has it as a host program,
and `host sh` isn't enough: it gives the job the `sh` that is first on
`PATH`, which may lie elsewhere, as in a Nix shell.

`path` says where the program is:

```jolt
host sh { path = "/bin/sh" }

host make

rule project.make {
  param srcdir: path
  use host.sh
  use host.make
  job {
    inputs  = [srcdir]
    outputs = ["install/"]
    run     = ["${host.make}", "-C", srcdir, "install", "DESTDIR=${out}/install"]
  }
  export tree { files = outputs("install/") }
}
```

- The program is the file at that path on the machine that runs the job,
  a cluster's worker included. It isn't looked up on `PATH`.
- The job can start it by that path, also if a directory in it is a link,
  as `/bin` is to `usr/bin` on many systems. It sees nothing else of the
  directory: `/bin/ls` still doesn't exist for it.
- `${host.sh}` is the path, `/bin/sh`.
- The fingerprint of the rule's jobs has the path and the content hash of
  the program, so the jobs run again when the machine gets another shell.
- If the machine has no file there, the job fails, naming the program, the
  path and the machine.
- The path must be absolute, without `.` and `..` parts. Any other is an
  error naming the line of the definition.
- On Windows there is no `/bin/sh`, and Jolt puts no other program in its
  place. A rule for several systems chooses with `switch config.os`.

The builtin rules `rule.cmake`, `rule.meson` and `rule.autotools` give their
jobs `/bin/sh` themselves.

### Granting a host program from a task

The jobs of a rule may need a program that the rule doesn't name: a test
program that a builtin rule runs may start `sh`, for example. A task
grants a host program to the jobs of one rule it
uses with `use host.<name>` in that rule's use block, as it grants
[capabilities](writing-rules.md#capabilities). The task's other rules
don't get it:

```jolt
task unittests {
  requires = [lib.tests]
  use rule.googletest.run { use host.sh }
}
```

The jobs of the rule may then run the program: it is on their `PATH`, its `dirs`
are readable, and its identity is part of their fingerprints.

### Builtin host programs

Jolt ships host programs that its builtin rules use, already defined.
Among them are those that `rule.cmake` uses: `cmake` (with
`dirs = ["../share/cmake-*"]`), `ninja` and `make`; and those of the
protobuf rules: `protoc` (with `dirs = ["../include"]`, its well-known
types), `grpc_cpp_plugin`, `protoc-gen-go` and `protoc-gen-go-grpc`;
and that of the FlatBuffers rules, `flatc`. The guide page of each
builtin rule names the ones it uses. A workspace may not define a host
program with one of those names. Your rules use them with
`use host.<name>` like the ones you define.

## System libraries

Libraries installed on the machine, such as OpenSSL, are the counterpart
of host programs for linking. They are declared with `syslib` in a
`*.rules` file and required by tasks. See
[System libraries](../guide/system-libraries.md).

Next: [Resources](resources.md).
