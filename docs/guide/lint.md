# Linters and formatters

This page shows how to make a linter (shellcheck, ruff, yamllint, ...) or
a formatter (clang-format, gofmt, rustfmt, ...) a step of the build, with
the builtin rule `rule.lint`. Use it when you want one command,
`jolt build`, to tell you and CI which files have findings or aren't
formatted.

It builds on [tasks](../language/tasks.md), on
[use blocks](../language/data-flow.md), the `{ ... }` after a `use` line
that set a rule's params for that rule only, and on
[presets](../language/presets.md), named groups of values that a task
applies with `use preset.<name>`.

Running the tool as jobs of the build, rather than from a script, gives
you three things:

- **Each file is checked once.** Each file, or each batch of files, is one
  job, and a job that succeeds is cached. A clean file isn't checked again
  until it, the tool, its arguments or its configuration change.
- **One build names every failing file.** A finding in one file doesn't
  stop the jobs of the others.
- **The same result on every machine.** A job runs in the
  [sandbox](../rules/sandbox.md) and reads only its files and the tool's
  configuration files.

The reference lists the params and artifacts:
[rule.lint](../reference/builtin-rules.md#rulelint).

## Checking files

A task that uses `rule.lint` says two things: which program to run, and
on which files. For a common tool, a builtin preset sets the program, its
arguments and the names of its configuration files, so the task only
names the files:

```jolt
task lint.sh {
  use rule.lint {
    use preset.lint.shellcheck
    files = glob("scripts/**/*.sh")
  }
}
```

- `task lint.sh` defines a task named `lint.sh`; the dot is part of the
  name.
- `use rule.lint { ... }` uses the rule, and the block holds the values
  for it.
- `use preset.lint.shellcheck` applies the preset for shellcheck to the
  block: the program is the [host program](../rules/tools-and-hosts.md#host-programs)
  `shellcheck`, a program installed on the machine that runs the job and
  found on its `PATH`.
- `files` is the list of files to check. `glob("scripts/**/*.sh")` is
  every `.sh` file below `scripts`, relative to the recipe's directory.

`jolt build lint.sh` runs shellcheck on each script in a job of its own,
of the kind `lint.run`. A finding makes shellcheck exit with a non-zero
status, which fails that script's job. The job's line in the build's
output is followed by shellcheck's messages, and the build's error names
the task and each failing script:

```text
failed lint.sh lint.run scripts/b.sh (0.1 s)
scripts/b.sh:12:6: note: Double quote to prevent globbing and word splitting. [SC2086]
```

The other scripts' jobs still run, so you see every finding in one build.
`.jolt/out/<config>/lint.sh/junit/lint.sh.xml` holds a JUnit report with
one testcase per script, for a CI system to show; `<config>` is the name
of the [configuration](configurations.md) the task was built in, such as
`linux-amd64-gcc`.

A clean script's job is stored in the cache, on your machine and in a
[shared cache](../shared-cache.md) if the workspace uses one: the next
build, here or on another machine, doesn't run shellcheck on it again. A
failed job isn't cached, so it runs again in every build until the file
is fixed.

## Checking formatting

A formatter is checked rather than applied. It runs in mode `format`:
the program prints the file as it would format it, and Jolt compares that
output with the file. A file whose output differs fails its job, and the
job's line is followed by a unified diff of what the formatter would
change.

Jolt never changes the workspace. After a failed build, the formatted
files are in `.jolt/out/<config>/<task>/formatted/`, from where you can
copy them, or you run the formatter yourself.

```jolt
task format.cxx {
  use rule.lint {
    use preset.lint.clang_format
    files = glob("src/**/*.cpp", "src/**/*.hpp")
  }
}
```

The preset `preset.lint.clang_format` sets the program to clang-format
and the mode to `format`.

clang-format reads the `.clang-format` files in the directories of the
files and above them. A job may read only the files it declares, so the
rule has to know about them: the preset names them in
`lint.config_names`, the param that lists the names of configuration
files a program searches for in parent directories. Each file of such a
name, in a checked file's directory or above it, is then an input of that
file's job. Editing one checks the files below it again.

## Other tools

For a tool without a preset, set the params yourself. Any program works
that checks files named on its command line, or that formats a file to
its standard output:

```jolt
task lint.yaml {
  use rule.lint {
    program = host.yamllint
    args    = ["--strict"]
    files   = glob("deploy/**/*.yaml")
    config  = [".yamllint"]
    batch   = 16
  }
}
```

- `program = host.yamllint` runs the host program `yamllint`. The
  workspace defines it with a line `host yamllint` in a `*.rules` file of
  its rules directory; see
  [Host programs](../rules/tools-and-hosts.md#host-programs).
- `args` are the program's arguments. The files a job checks are appended
  after them.
- `config` lists the configuration files the program reads, here
  `.yamllint` beside the recipe. They are inputs of every job, so a
  change to one checks every file again.
- `batch = 16` puts 16 files in one job, for a tool that starts slowly.
  The default is one file per job. A changed file runs its batch's job
  again.

Three more settings cover tools with other command lines:

- `${file}` in `args` places the files there instead of at the end. In a
  recipe, write it `\${file}`: an unescaped `${...}` in a string is
  evaluated as an expression when the recipe is read.
- `stdin = true` gives the program each file on its standard input.
- The program may be one the workspace builds, instead of a host program:
  `program = task checker@exec` runs the program of the task `checker`,
  built for the platform that the lint jobs run on.

The mode is `check` unless you set `mode = format`. The two modes are
the names of the param's [enum type](../language/types.md#enum-types),
so they are written without quotes.

The builtin presets, and the mode each sets:

| Preset | Program | Mode |
| --- | --- | --- |
| `preset.lint.clang_format` | clang-format | format |
| `preset.lint.shellcheck` | shellcheck | check |
| `preset.lint.ruff_check` | ruff check | check |
| `preset.lint.ruff_format` | ruff format | format |
| `preset.lint.gofmt` | gofmt | format |
| `preset.lint.rustfmt` | rustfmt | format |

Their programs are builtin host programs, which need no `host` line in
the workspace; the machine that runs the job must have the program
installed. [Builtin presets](../reference/builtin-presets.md#linters-and-formatters)
lists the values each preset sets.

A task uses `rule.lint` once: to run two tools over the same files, use
two tasks.
