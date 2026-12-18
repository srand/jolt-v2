# Linters and formatters

`rule.lint` runs a linter or formatter over a task's files as part of the
build: each file, or each batch of files, is one cached job, so a clean
file isn't checked again until it, the tool, its arguments or its
configuration change, and one build names every failing file. The
reference lists the params and artifacts:
[rule.lint](../reference/builtin-rules.md#rulelint).

## Checking files

A builtin preset sets the params for a common tool; the task names the
files:

```jolt
task lint.sh {
  use rule.lint {
    use preset.lint.shellcheck
    files = glob("scripts/**/*.sh")
  }
}
```

`jolt build lint.sh` runs shellcheck on each script in a `lint.run` job of
its own. A finding fails the script's job, whose line is followed by
shellcheck's messages, and the build's error names the task and each
failing script:

```text
failed lint.sh lint.run scripts/b.sh (0.1 s)
scripts/b.sh:12:6: note: Double quote to prevent globbing and word splitting. [SC2086]
```

The other jobs still run, and `.jolt/out/<config>/lint.sh/junit/lint.sh.xml`
holds a JUnit report with one testcase per script. A clean script's job is
stored in the cache, locally and in a shared cache: the next build, here
or on another machine, doesn't run shellcheck on it again.

## Checking formatting

A formatter runs in mode `"format"`: its output is the file as it would
format it, and a file whose output differs fails with a unified diff.
Jolt never changes the workspace; after a failed build the formatted
files are in `.jolt/out/<config>/<task>/formatted/`.

```jolt
task format.cxx {
  use rule.lint {
    use preset.lint.clang_format
    files = glob("src/**/*.cpp", "src/**/*.hpp")
  }
}
```

clang-format reads the `.clang-format` files in the directories of the
files and above them: the preset names them in `lint.config_names`, so
they are inputs of the jobs, and editing one checks the files below it
again.

## Other tools

Any program that checks files named on its command line, or formats a
file to its standard output, works with the params themselves:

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

The workspace defines `host yamllint` in its rules directory. `batch`
puts several files in one job, for a tool that starts slowly. `${file}`
in `args`, written `\${file}` in a recipe, places the files there instead
of at the end, and `stdin = true` gives the program each file on its
standard input. The program may also be one the workspace builds:
`program = task checker@exec`.

| Preset | Program | Mode |
| --- | --- | --- |
| `preset.lint.clang_format` | clang-format | format |
| `preset.lint.shellcheck` | shellcheck | check |
| `preset.lint.ruff_check` | ruff check | check |
| `preset.lint.ruff_format` | ruff format | format |
| `preset.lint.gofmt` | gofmt | format |
| `preset.lint.rustfmt` | rustfmt | format |

A task uses `rule.lint` once: to run two tools over the same files, use
two tasks.
