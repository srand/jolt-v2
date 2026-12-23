# Per-file values

The values a task sets apply to all of its source files alike. Sometimes
one file needs something different: an extra define, another optimization
level, a warning turned off for generated code. A **file block** sets
values for the files that match a pattern, and leaves the rest of the task
alone. This page builds on
[Switch and configuration reads](switch.md).

!!! note "The example"
    This page starts from `examples/tutorial/switch/` in the Jolt repository
    and leaves the workspace as `examples/tutorial/file-blocks/`. A shout
    now ends with three exclamation marks, set by a define that only
    `shout.cpp` is compiled with. That changes `greet/jolt.build`,
    `greet/src/shout.cpp` and one line of the test.

## What the page adds

`Shout` learns to end with several exclamation marks, as many as a macro
says:

**`greet/src/shout.cpp`**

```cpp
#include "greet/greet.h"
#include "text/text.h"

// How many exclamation marks a shout ends with.
#ifndef GREET_SHOUT_MARKS
#define GREET_SHOUT_MARKS 1
#endif

namespace greet {

std::string Shout(const std::string& name) {
    return text::Upper(Hello(name)) + std::string(GREET_SHOUT_MARKS - 1, '!');
}

}  // namespace greet
```

The macro concerns this one file, and so does a wish to compile it with
`-O2`. In the task `greet`, add a file block after the `cxx.flags` line:

**`greet/jolt.build`** (part)

```jolt
  cxx.flags   += ["-fno-rtti"] # the library uses no run-time type information
  file "src/shout.cpp" {
    cxx.defines += ["GREET_SHOUT_MARKS=3"]
    cxx.flags   += ["-O2"]
  }
```

The test expects three marks now:

**`greet/src/greet_test.cpp`** (part)

```cpp
    failures += Check(greet::Shout("world"), "HELLO, WORLD!!!");
```

Build and shout:

```console
$ jolt build
succeeded index . (0.0 s)
succeeded greet@linux-amd64-gcc cxx.compile src/shout.cpp.o (0.5 s)
succeeded greet.test@linux-amd64-gcc cxx.compile src/greet_test.cpp.o (0.5 s)
succeeded greet@linux-amd64-gcc cxx.archive libgreet.a (0.0 s)
succeeded greet.test@linux-amd64-gcc cxx.link greet.test (0.1 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.1 s)
build succeeded in 0.7 s
$ .jolt/out/linux-amd64-gcc/hello/bin/hello --shout Jolt
HELLO, JOLT!!!
```

Of `greet`'s two sources, only `shout.cpp` was compiled. `greet.cpp`
wasn't: the file block doesn't apply to it, so its compile is the same
job as before, and its result was in the cache.

## The file block

```jolt
file "src/shout.cpp" {
  cxx.defines += ["GREET_SHOUT_MARKS=3"]
  cxx.flags   += ["-O2"]
}
```

`file "<pattern>" { ... }` holds assignments that apply only to the source
files matching the pattern. Inside it:

- A param is set by its task-scope address, as in the task's body:
  `cxx.defines`, not `defines`. A short name is an error:

  ```text
  greet/jolt.build:18:5: "flags" is a short name, and a file block sets a param by its task-scope address <family>.<name>, as cxx.flags
  ```

- `+=` extends the task-wide value for the matching files; `=` replaces it
  for them. `shout.cpp` is compiled with the task's two defines,
  `GREET_VERSION` and `GREET_WORD`, and with `GREET_SHOUT_MARKS` as a
  third.

`jolt inspect -vv` prints the command of every job of a task, which shows
the effect. The two compile commands of `greet` differ exactly by what the
file block adds:

```console
$ jolt inspect -vv greet
...
  greet@linux-amd64-gcc cxx.compile src/greet.cpp.o
...
      command      ${toolchain.cxx} -x c++ -std=c++20 -Og -g -Wall -Wextra -DGREET_VERSION="1.2.0" -DGREET_WORD="Hello" -Igreet/include -Itext/include -MD -MF ${tmp}/deps.d -ffile-prefix-map=${ws}=/jolt/ws -ffile-prefix-map=${out}=/jolt/out -ffile-prefix-map=${deps}=/jolt/deps -ffile-prefix-map=${tmp}=/jolt/tmp -ffile-prefix-map=${home}=/jolt/home -fno-rtti -c greet/src/greet.cpp -o ${out}/src/greet.cpp.o
...
  greet@linux-amd64-gcc cxx.compile src/shout.cpp.o
...
      command      ${toolchain.cxx} -x c++ -std=c++20 -Og -g -Wall -Wextra -DGREET_VERSION="1.2.0" -DGREET_WORD="Hello" -DGREET_SHOUT_MARKS=3 -Igreet/include -Itext/include -MD -MF ${tmp}/deps.d -ffile-prefix-map=${ws}=/jolt/ws -ffile-prefix-map=${out}=/jolt/out -ffile-prefix-map=${deps}=/jolt/deps -ffile-prefix-map=${tmp}=/jolt/tmp -ffile-prefix-map=${home}=/jolt/home -fno-rtti -O2 -c greet/src/shout.cpp -o ${out}/src/shout.cpp.o
...
```

(`${toolchain.cxx}`, `${out}` and the other `${...}` in a command are
placeholders that Jolt fills in on the machine that runs the job.)

About the pattern:

- It is relative to the task's recipe directory, and is matched against
  the sources the task's rules receive (`sources`, for the builtin C/C++
  rules), whether they come from task scope, a use block or a result.
- Glob patterns are allowed: `file "src/legacy/*.cpp" { ... }` applies to
  every source in that directory.
- A pattern that matches none of the task's sources is an error naming the
  pattern, so a renamed file can't silently lose its settings. With
  `file "src/shuot.cpp"`:

  ```text
  greet/jolt.build:16:3: the file pattern "src/shuot.cpp" matches none of the task's sources
  ```

## Which params can vary per file

Only params that a rule marks `per_file` can be set in a file block. The
builtin C/C++ rules mark `cxx.defines`, `cxx.incpaths`, `cxx.flags`,
`cxx.cflags`, `cxx.cxxflags`, `cxx.asflags`, `cxx.candidates` and
`cxx.language`: the things that go into one compile command. Setting any
other param in a file block is an error saying it can't vary per file.
With `cxx.warnings = default` in the block:

```text
greet/jolt.build:18:20: "cxx.warnings" can't vary per file: no rule used by the task declares it per_file
```

`cxx.ldflags` can't vary per file either, for a plain reason: a link is
one job for the whole task, not one per source.

## Fingerprints

A per-file value influences only the jobs of the matching files. Changing
`GREET_SHOUT_MARKS` runs the compile of `src/shout.cpp` again, then the
archive and the links that use it, and no other compile. You saw the same
when you added the block.

## More about file blocks

The recipes in this section illustrate one point each. They aren't part of
the tutorial workspace, and you don't need to type them in.

### Several blocks

A task may have several file blocks:

```jolt
task net {
  use rule.cxx.library
  cxx.sources = glob("src/**/*.cpp")
  cxx.defines = ["NET_STATIC"]
  file "src/fast_path.cpp" {
    cxx.defines += ["NET_FAST"]
    cxx.flags   += ["-O3"]
  }
  file "src/legacy/*.cpp" { cxx.defines += ["LEGACY_API"] }
}
```

The compile of `src/fast_path.cpp` gets the defines `NET_STATIC` and
`NET_FAST` and the extra flag `-O3`; the files below `src/legacy/` get
`LEGACY_API`; every other file gets just `NET_STATIC`.

When several file blocks match a file, they apply in the order they are
written, so a later `=` wins:

  ```jolt
  task net {
    use rule.cxx.library
    cxx.sources = glob("src/**/*.cpp")
    cxx.defines = ["NET_STATIC"]
    file "src/legacy/*.cpp" { cxx.defines += ["LEGACY_API"] }
    file "src/legacy/old.cpp" { cxx.defines = ["ONLY_OLD"] }
  }
  ```

### Generated sources

Patterns also match generated sources that a rule receives from an
earlier rule, through task scope or a
[result](data-flow.md#provides-one-rule-feeds-the-next)
(`sources = pb.sources`), by the generated file's path relative to its
job's output directory. With a rule that generates `gen/*.pb.cc`,
`file "gen/*.pb.cc" { cxx.flags += ["-Wno-unused"] }` applies to the
generated sources.

### In a component

A file block in a [component](classes.md) applies to every task the
component generates whose sources contain a matching file. The tutorial
does that on the page about components.

### A source with an unusual extension

`cxx.language` per file compiles a source as another language than its
extension says:

```jolt
task lib {
  use rule.cxx.library
  cxx.sources = glob("src/*.c") + ["src/gen.inc"]
  file "src/gen.inc" { cxx.language = "c++" }
}
```

### Per-file params of your own rules

A rule marks its own params with `per_file`, as in
`param defines: list<string> per_file`, set per file at its task-scope
address. A `per_file` param of a rule of another family that receives an
address in its use block (`defines = cxx.defines`) receives each source's
per-file value of it too.

> TODO(docs): DSL-012 says the pattern is matched against "the sources
> the task's rules receive (sources for the builtin C/C++ rules)". It doesn't say which
> param holds the sources for a workspace rule, or how a rule's job is tied
> to "its" file, so per-file params in workspace rules aren't documented
> further here.

Next: [Presets](presets.md).
