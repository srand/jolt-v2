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
| `preset.cxx.release_debug_info` | `cxx.optimize = "speed"`, `cxx.debug_info = true`, `cxx.defines += ["NDEBUG"]` |
| `preset.cxx.debug` | `cxx.optimize = "debug"`, `cxx.debug_info = true` |
| `preset.cxx.min_size` | `cxx.optimize = "size"`, `cxx.debug_info = false`, `cxx.defines += ["NDEBUG"]` |
| `preset.cxx.strict` | `cxx.warnings = "strict"` |
| `preset.cxx.asan` | `cxx.sanitizers = ["address", "undefined"]` |
| `preset.cxx.ubsan` | `cxx.sanitizers = ["undefined"]` |
| `preset.cxx.tsan` | `cxx.sanitizers = ["thread"]` |

See [`cxx.warnings`](builtin-rules.md#rulecxxlibrary) for the strict
warnings and [Sanitizers](builtin-rules.md#sanitizers) for what
`cxx.sanitizers` does to compiles, links and test jobs.

## Rust

| Preset | Values |
| --- | --- |
| `preset.rust.release` | `rust.profile = "release"` |
| `preset.rust.debug` | `rust.profile = "dev"` |

## Go

| Preset | Values |
| --- | --- |
| `preset.go.release` | `go.ldflags += ["-s", "-w"]` |

## Zig

| Preset | Values |
| --- | --- |
| `preset.zig.release` | `zig.optimize = "ReleaseSafe"` |
| `preset.zig.debug` | `zig.optimize = "Debug"` |
| `preset.zig.min_size` | `zig.optimize = "ReleaseSmall"` |
