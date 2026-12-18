# Builtin presets

Jolt ships these [presets](../language/presets.md) with its builtin
rules. A task, a preset, a use block, a component, a class's task block,
an override and a configuration's `config` or `exec` block apply them
with `use preset.<name>` or `use final preset.<name>`, exactly as a
workspace's own presets, without defining them:

```jolt
config linux-amd64-gcc-release {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.release
}
```

A value of a family whose rules a task doesn't use is ignored for that
task, so `preset.release`, `preset.release_debug_info`, `preset.debug`
and `preset.min_size` apply to a whole configuration whatever languages
its tasks are written in. Their values count in fingerprints only through
the params they set, as any preset's.

Their names are reserved: a workspace preset named like one of them
(`preset release { ... }`), or whose name starts with the family of a
builtin rule (`preset cxx.mine { ... }`), is an error naming it, its
location and the builtin preset or family.

In the editor, `use preset.` completes them, hovering over one shows its
values, and *Go to Definition* opens its definition read-only.

## Across languages

| Preset | Uses |
| --- | --- |
| `preset.release` | `preset.cxx.release`, `preset.rust.release`, `preset.go.release`, `preset.zig.release` |
| `preset.release_debug_info` | `preset.cxx.release_debug_info`, `preset.rust.release`, `preset.go.release`, `preset.zig.release` |
| `preset.debug` | `preset.cxx.debug`, `preset.rust.debug`, `preset.zig.debug` |
| `preset.min_size` | `preset.cxx.min_size`, `preset.rust.release`, `preset.go.release`, `preset.zig.min_size` |

## C and C++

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

See [`cxx.warnings`](builtin-rules.md#rulecxxlibrary) for the strict
warnings, [Sanitizers](builtin-rules.md#sanitizers) for what
`cxx.sanitizers` does to compiles, links and test jobs, and
[Link-time optimization, hardening and frame pointers](builtin-rules.md#link-time-optimization-hardening-and-frame-pointers)
for `cxx.lto`, `cxx.hardening` and `cxx.frame_pointers`, and
[Split debug information](builtin-rules.md#split-debug-information) for
`cxx.split_debug`, which no other preset sets: a configuration that uses
`preset.release_debug_info` and `preset.cxx.split_debug` gives
optimized, stripped programs with their debug information beside them.
The traceback presets keep only the functions and line tables a
traceback needs ([Line tables for tracebacks](builtin-rules.md#line-tables-for-tracebacks));
`preset.cxx.traceback` changes the preset before it to keep line tables,
and `preset.cxx.release_debug_info` or `preset.cxx.debug` after it gives
full debug information again.
`preset.cxx.msan` needs clang on Linux, and every library the program
links, the C++ standard library included, built with MemorySanitizer
too. None of the presets across languages uses these, nor
`preset.go.race`.

## Rust

| Preset | Values |
| --- | --- |
| `preset.rust.release` | `rust.profile = "release"` |
| `preset.rust.debug` | `rust.profile = "dev"` |

## Go

| Preset | Values |
| --- | --- |
| `preset.go.release` | `go.ldflags += ["-s", "-w"]` |
| `preset.go.race` | `go.race = true`: every Go program and test with the race detector, and so with cgo |

## Zig

| Preset | Values |
| --- | --- |
| `preset.zig.release` | `zig.optimize = "ReleaseSafe"` |
| `preset.zig.debug` | `zig.optimize = "Debug"` |
| `preset.zig.min_size` | `zig.optimize = "ReleaseSmall"` |

## npm

Each sets the test arguments and environment of `rule.npm.test` for its
framework's JUnit reporter, `\${junit}` being the path where the job's
report goes; apply it in the rule's use block (`use rule.npm.test { use
preset.npm.vitest }`).

| Preset | Values |
| --- | --- |
| `preset.npm.vitest` | `npm.test_args = ["--reporter=junit", "--outputFile=\${junit}"]` |
| `preset.npm.node_test` | `npm.test_args = ["--test-reporter=junit", "--test-reporter-destination=\${junit}"]` |
| `preset.npm.jest` | `npm.test_args = ["--reporters=jest-junit"]`, `npm.test_env = { "JEST_JUNIT_OUTPUT_FILE" = "\${junit}" }`: the package needs jest-junit |
| `preset.npm.mocha` | `npm.test_args = ["--reporter", "mocha-junit-reporter"]`, `npm.test_env = { "MOCHA_FILE" = "\${junit}" }`: the package needs mocha-junit-reporter |

## Linters and formatters

Each sets the params of [`rule.lint`](builtin-rules.md#rulelint) for one
program, a builtin host program, with `lint.batch = 1`; apply it in the
rule's use block (LINT-001):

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
| `preset.lint.ruff_format` | `lint.program = host.ruff`, `lint.mode = "format"`, `lint.stdin = true`, `lint.args = ["format", "--no-cache", "--stdin-filename", "${file}"]`, `lint.config_names = ["pyproject.toml", "ruff.toml", ".ruff.toml"]` |
| `preset.lint.gofmt` | `lint.program = host.gofmt`, `lint.mode = "format"`, `lint.args = []`, `lint.config_names = []` |
| `preset.lint.rustfmt` | `lint.program = host.rustfmt`, `lint.mode = "format"`, `lint.stdin = true`, `lint.args = ["--emit", "stdout"]`, `lint.config_names = ["rustfmt.toml", ".rustfmt.toml"]` |

rustfmt reading its standard input takes its configuration from the job's
working directory, the workspace's root: a task whose Rust sources have a
configuration of their own below the root adds it with
`lint.args += ["--config-path", "<path>"]` and `lint.config`. None of the
presets across languages uses these.
