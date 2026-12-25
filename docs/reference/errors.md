# Errors

This page lists the kinds of error Jolt reports, what each one tells you,
and the exit codes of `jolt`. Jolt's errors say where the problem is and
what would fix it.

There are two kinds:

- A **recipe error** is found while Jolt reads your `jolt.build`,
  `*.rules`, `*.classes` and `jolt.workspace` files, before any command
  runs. The [language tutorial](../language/files-and-syntax.md) explains
  those files.
- A **job error** is found while the build runs. A job is one unit of
  work that Jolt schedules, such as one compile or one link; a task's
  rules declare its jobs ([Rules and jobs](../rules/writing-rules.md)).

## Recipe errors

Syntax, format and evaluation errors name the file, the line and the
column. A syntax error is text the parser can't read. A format error is a
file that isn't in the canonical format, the layout that `jolt fmt`
writes. An evaluation error is found when Jolt computes a task's values,
such as a value of the wrong type.

```text
app/jolt.build:3:24: expected "," or "]", found "}"
app/jolt.build:3:1: not in canonical format: run "jolt fmt"
```

They also name the values involved:

- for a type error, the expected and the actual type;
- for a parameter given a value it doesn't allow, the allowed values, and
  for a value of an [enum type](../language/types.md#enum-types), the
  type's names;
- for a key a map doesn't have, the keys it has;
- for an artifact or a field a dependency doesn't have, the artifacts or
  fields it has;
- for a duplicate definition, both places;
- for a dependency cycle, every job and artifact of the cycle.

Errors about a value never print a credential, such as an `Authorization`
header.

Syntax errors of every recipe parsed so far are reported together. A
syntax error in any recipe always fails the build. An evaluation error
fails the build only if the task is reached from a build request, that is,
if it is a task you asked `jolt build` for or one that such a task
requires.

## Job errors

A job that fails is reported by its name, as the build shows jobs. The
name has three parts:

- the task instance, which is the task with its parameter values and its
  configuration, written as you would type it on the command line
  ([Build requests](cli.md#build-requests)). Only the parameters bound to
  a value other than their default are shown;
- the job's kind, such as `cxx.compile`;
- the job's first output.

For example `net:debug=true@linux-amd64-gcc cxx.compile src/a.cpp.o`, or
`net@linux-amd64-gcc cxx.compile src/a.cpp.o` when every parameter of
`net` has its default. The error says why:

- the command exited with an error, followed by its complete output;
- a sandbox violation, in a build that [audits](../rules/sandbox.md#audits)
  (`jolt build --audit`), with each path and the kind of access (read,
  list, execute, write), or the address it tried to reach. The sandbox is
  the confinement every job runs in: a job reads only what it declares
  and writes only its own directories ([The sandbox](../rules/sandbox.md));
- a declared output the command didn't write;
- a [depfile](../rules/writing-rules.md#candidates-and-depfile) that is
  missing or can't be read, or that names a file that is neither a
  candidate nor an input, naming the depfile and that file. A depfile is
  the file in which a command lists what it read, and the candidates are
  the files the job declared it might read;
- `timed out after 1 h` (or the job's own limit);
- the machine can't run the job, naming the execution platform (the OS
  and architecture the job must run on) and the toolchain it needs, and
  what the machine has;
- a host program or system library that isn't on the machine, naming it
  and the machine. A host program is a program installed on the machine
  that a rule uses, such as `python3`
  ([Tools and host programs](../rules/tools-and-hosts.md));
- for a download, the URL with the status, the hashes that differ, or the
  archive entry at fault.

A failed build ends with a list of the failed jobs and their errors, and a
count of succeeded, failed and cancelled jobs.

## Exit codes

| Code | Meaning |
| --- | --- |
| `0` | Success. |
| `1` | The build (or check) failed. |
| `2` | An error before the build started: no `jolt.workspace`, an error in a `jolt.workspace` (the workspace root's or an included workspace's: its workspace block, a config block, any setting or include entry), an invalid command line, an empty `--salt`, `jolt clean` with no terminal and no `--yes`, no machine toolchain of the version a requested configuration's toolchain definition sets, an invalid `client.conf`. |
| `130` | `jolt build` was interrupted (Ctrl-C or SIGTERM), whatever the state of its jobs. |

The pages of the commands give each command's own cases:
[Command line](cli.md).
