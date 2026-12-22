# Builtin presets

A preset is a named group of values, such as an optimization level and a
few defines, that you apply with one `use preset.<name>` line instead of
writing the values out. [Presets](../language/presets.md) in the language
tutorial explains how to define your own and how their values combine with
a task's. This page lists the presets Jolt ships with its
[builtin rules](builtin-rules.md): the usual build variants (release,
debug, sanitizers and so on), and the settings of common test frameworks
and linters. You use them as they are, without defining them.

A builtin preset is applied like one of the workspace's own, with
`use preset.<name>`, or with `use final preset.<name>`, which keeps
whatever comes after it from replacing its values. The line may stand in:

- a task, a preset, a component, a class's task block or an
  [override](../language/overrides.md);
- a use block (`use rule.<name> { ... }`), where it applies to that rule
  only;
- a configuration's `config` or `exec` block in `jolt.workspace`, where it
  applies to every task built in that configuration
  ([Build variants](../guide/configurations.md#build-variants-presets-for-a-configuration)).

This configuration builds everything optimized:

```jolt
config linux-amd64-gcc-release {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.release
}
```

The tables below show each preset's values by their task-scope addresses,
`<family>.<name>`: `cxx.optimize` is the param `optimize` of the rules of
the family `cxx`, the C and C++ rules
([How values reach rules](../language/data-flow.md)). A value of a family
whose rules a task doesn't use is ignored for that task. This is why
`preset.release`, `preset.release_debug_info`, `preset.debug` and
`preset.min_size` can apply to a whole configuration, whatever languages
its tasks are written in.

A preset has no effect on caching by itself. Its values count in a job's
fingerprint, the hash that decides whether a cached result can be used,
only through the params they set, as any preset's do: a task that gets
`cxx.optimize = "speed"` from a preset has the same fingerprints as one
that sets it itself.

The builtin presets' names are reserved. A workspace preset named like one
of them (`preset release { ... }`), or whose name starts with the family
of a builtin rule (`preset cxx.mine { ... }`), is an error naming it, its
location and the builtin preset or family.

In the editor, `use preset.` completes them, hovering over one shows its
values, and *Go to Definition* opens its definition read-only.

## Across languages

Each of these applies the presets of the same purpose of several
languages, listed in the second column. Their values are in the sections
that follow.

| Preset | Uses |
| --- | --- |
| `preset.release` | `preset.cxx.release`, `preset.rust.release`, `preset.go.release`, `preset.zig.release` |
| `preset.release_debug_info` | `preset.cxx.release_debug_info`, `preset.rust.release`, `preset.go.release`, `preset.zig.release` |
| `preset.debug` | `preset.cxx.debug`, `preset.rust.debug`, `preset.zig.debug` |
| `preset.min_size` | `preset.cxx.min_size`, `preset.rust.release`, `preset.go.release`, `preset.zig.min_size` |

## C and C++

These set params of `rule.cxx.library` and `rule.cxx.executable`, which
[Builtin rules](builtin-rules.md#rulecxxlibrary) describes; the guide is
[C and C++](../guide/cxx.md). `+=` appends to a list instead of replacing
it.

| Preset | Values |
| --- | --- |
| `preset.cxx.release` | `cxx.optimize = "speed"`, `cxx.debug_info = false`, `cxx.defines += ["NDEBUG"]` |
| `preset.cxx.release_debug_info` | `cxx.optimize = "speed"`, `cxx.debug_info = true`, `cxx.debug_level = "full"`, `cxx.defines += ["NDEBUG"]` |
| `preset.cxx.release_traceback` | `cxx.optimize = "speed"`, `cxx.debug_info = true`, `cxx.debug_level = "lines"`, `cxx.defines += ["NDEBUG"]` |
| `preset.cxx.debug` | `cxx.optimize = "debug"`, `cxx.debug_info = true`, `cxx.debug_level = "full"` |
| `preset.cxx.min_size` | `cxx.optimize = "size"`, `cxx.debug_info = false`, `cxx.defines += ["NDEBUG"]` |
| `preset.cxx.min_size_traceback` | `cxx.optimize = "size"`, `cxx.debug_info = true`, `cxx.debug_level = "lines"`, `cxx.defines += ["NDEBUG"]` |
| `preset.cxx.traceback` | `cxx.debug_info = true`, `cxx.debug_level = "lines"` |
| `preset.cxx.strict` | `cxx.warnings = "strict"` |
| `preset.cxx.asan` | `cxx.sanitizers = ["address", "undefined"]` |
| `preset.cxx.ubsan` | `cxx.sanitizers = ["undefined"]` |
| `preset.cxx.tsan` | `cxx.sanitizers = ["thread"]` |
| `preset.cxx.msan` | `cxx.sanitizers = ["memory"]` |
| `preset.cxx.lto` | `cxx.lto = true` |
| `preset.cxx.hardened` | `cxx.hardening = true` |
| `preset.cxx.profiling` | `cxx.frame_pointers = true`, `cxx.debug_info = true` |
| `preset.cxx.split_debug` | `cxx.split_debug = true` |

What the params do is described with the rules:

- [`cxx.warnings`](builtin-rules.md#rulecxxlibrary) lists the warnings of
  `"strict"`.
- [Sanitizers](builtin-rules.md#sanitizers) says what `cxx.sanitizers`
  does to compiles, links and test jobs. `preset.cxx.msan` needs clang on
  Linux, and every library the program links, the C++ standard library
  included, built with MemorySanitizer too.
- [Link-time optimization, hardening and frame pointers](builtin-rules.md#link-time-optimization-hardening-and-frame-pointers)
  covers `cxx.lto`, `cxx.hardening` and `cxx.frame_pointers`.
- [Split debug information](builtin-rules.md#split-debug-information)
  covers `cxx.split_debug`, which no other preset sets. A configuration
  that uses `preset.release_debug_info` and `preset.cxx.split_debug` gives
  optimized, stripped programs with their debug information beside them.
- [Line tables for tracebacks](builtin-rules.md#line-tables-for-tracebacks)
  covers the traceback presets, which keep only the debug information a
  traceback needs: the functions and the line tables. A traceback is the
  list of active function calls that a program prints, for example when it
  crashes. `preset.cxx.traceback` is meant to follow another preset, such
  as `preset.cxx.release`, and changes it to keep line tables.
  `preset.cxx.release_debug_info` or `preset.cxx.debug` after it gives
  full debug information again.

The presets from `preset.cxx.strict` down, the traceback presets and
`preset.go.race` are used by none of the presets across languages: apply
them yourself where you want them.

## Rust

These set `rust.profile`, the Cargo profile that `rule.rust.executable`
and `rule.rust.test` build with ([Rust programs](../guide/rust.md)).

| Preset | Values |
| --- | --- |
| `preset.rust.release` | `rust.profile = "release"` |
| `preset.rust.debug` | `rust.profile = "dev"` |

## Go

These set params of `rule.go.executable` and `rule.go.test`
([Go programs](../guide/go.md)). The linker flags `-s` and `-w` leave the
symbol table and the debug information out of a program.

| Preset | Values |
| --- | --- |
| `preset.go.release` | `go.ldflags += ["-s", "-w"]` |
| `preset.go.race` | `go.race = true`: every Go program and test with the race detector, and so with cgo |

## Zig

These set `zig.optimize`, Zig's optimization mode, for the Zig rules
([Zig programs](../guide/zig.md)).

| Preset | Values |
| --- | --- |
| `preset.zig.release` | `zig.optimize = "ReleaseSafe"` |
| `preset.zig.debug` | `zig.optimize = "Debug"` |
| `preset.zig.min_size` | `zig.optimize = "ReleaseSmall"` |

## npm

`rule.npm.test` runs a Node.js package's tests and collects their results
as a JUnit XML report
([Node.js packages and npm scripts](../guide/node.md)). Each test
framework has its own way of writing such a report. Each of these presets
sets the rule's test arguments (`npm.test_args`) and environment
(`npm.test_env`) for one framework's JUnit reporter. In them, `\${junit}`
stands for the path where the job's report goes: the backslash keeps
`${junit}` as literal text in the recipe, and the rule replaces it when
the job runs. Apply the preset in the rule's use block:
`use rule.npm.test { use preset.npm.vitest }`.

| Preset | Values |
| --- | --- |
| `preset.npm.vitest` | `npm.test_args = ["--reporter=junit", "--outputFile=\${junit}"]` |
| `preset.npm.node_test` | `npm.test_args = ["--test-reporter=junit", "--test-reporter-destination=\${junit}"]` |
| `preset.npm.jest` | `npm.test_args = ["--reporters=jest-junit"]`, `npm.test_env = { "JEST_JUNIT_OUTPUT_FILE" = "\${junit}" }`: the package needs jest-junit |
| `preset.npm.mocha` | `npm.test_args = ["--reporter", "mocha-junit-reporter"]`, `npm.test_env = { "MOCHA_FILE" = "\${junit}" }`: the package needs mocha-junit-reporter |

## Linters and formatters

[`rule.lint`](builtin-rules.md#rulelint) runs a linter or formatter over
a task's files; the guide is
[Linters and formatters](../guide/lint.md). Each of these presets sets
the rule's params for one program: which program runs, whether it checks
or formats, its arguments, and the names of the configuration files it
searches for. Each also sets `lint.batch = 1`, one file per job. The
programs are builtin host programs: programs installed on the machine
that runs the job, which Jolt already knows by name
([Builtin host programs](builtin-rules.md#builtin-host-programs)). Apply
the preset in the rule's use block:

```jolt
task lint.sh {
  use rule.lint {
    use preset.lint.shellcheck
    files = glob("scripts/**/*.sh")
  }
}
```

| Preset | Values |
| --- | --- |
| `preset.lint.clang_format` | `lint.program = host.clang-format`, `lint.mode = "format"`, `lint.args = []`, `lint.config_names = [".clang-format", "_clang-format"]` |
| `preset.lint.shellcheck` | `lint.program = host.shellcheck`, `lint.mode = "check"`, `lint.args = ["--format=gcc"]`, `lint.config_names = [".shellcheckrc", "shellcheckrc"]` |
| `preset.lint.ruff_check` | `lint.program = host.ruff`, `lint.mode = "check"`, `lint.args = ["check", "--no-cache", "--output-format=concise"]`, `lint.config_names = ["pyproject.toml", "ruff.toml", ".ruff.toml"]` |
| `preset.lint.ruff_format` | `lint.program = host.ruff`, `lint.mode = "format"`, `lint.stdin = true`, `lint.args = ["format", "--no-cache", "--stdin-filename", "\${file}"]`, `lint.config_names = ["pyproject.toml", "ruff.toml", ".ruff.toml"]` |
| `preset.lint.gofmt` | `lint.program = host.gofmt`, `lint.mode = "format"`, `lint.args = []`, `lint.config_names = []` |
| `preset.lint.rustfmt` | `lint.program = host.rustfmt`, `lint.mode = "format"`, `lint.stdin = true`, `lint.args = ["--emit", "stdout"]`, `lint.config_names = ["rustfmt.toml", ".rustfmt.toml"]` |

In `preset.lint.ruff_format`, `\${file}` is the file a run checks, which
`rule.lint` fills in ([`lint.args`](builtin-rules.md#rulelint)).

When rustfmt reads a file from its standard input, it takes its
configuration from the job's working directory, which is the workspace's
root. A task whose Rust sources have a configuration of their own below
the root adds it with `lint.args += ["--config-path", "<path>"]` and names
the file in `lint.config`, so that the job may read it.

None of the presets across languages uses the npm or the lint presets.
