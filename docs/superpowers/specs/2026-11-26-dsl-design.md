# Jolt recipe DSL: design

- **Date:** 2026-11-26
- **Status:** approved 2026-11-26
- **Capability:** DSL (`requirements/features/dsl/`), touching ENGINE, IDENT
  and CXX
- **Context:** `requirements/product/vision.md`, `requirements/domain/README.md`,
  `requirements/architecture/principles.md`, ADR-0004, ADR-0005

Decisions marked **(decided)** were made by the project owner during the
design conversation. Decisions marked **(proposed)** are the designer's calls
and were shown to the owner, but were not individually confirmed. Neither kind
authorizes implementation until it is written into approved requirements.

## 1. Intent

Legacy Jolt's recipes are Python. Python recipes are slow to load, are
evaluated serially on the client, and can't be analyzed or fingerprinted
without running arbitrary code. The new DSL replaces them, so that:

- every recipe can be parsed and evaluated as an independent job, in parallel
  (ADR-0004, outcome O1);
- evaluating a recipe always finishes, and its result depends only on its
  text, its parameters and its configuration, so it can be fingerprinted
  exactly;
- compiles in one task can start before the tasks they depend on are fully
  built (outcome O3);
- one build can target several platforms and toolchains at once.

The readers are recipe authors (who write `jolt.build` files) and builtin
maintainers (who write the rules shipped with Jolt). See
`requirements/product/personas.md`.

## 2. Goals, non-goals and anti-goals

**Goals**

- Express tasks, parameters, dependencies, named artifacts, rules,
  configurations and workspace settings.
- Let anyone write rules in the DSL, including the builtin C/C++ rules for gcc,
  clang and msvc.
- Make every job's inputs, outputs, command and environment explicit, because
  the sandbox and the fingerprint both depend on them.

**Non-goals (first release)**

- User-defined functions, recursion and `while` loops.
- Reading files during evaluation (other than `glob`), network access, the
  clock, and random numbers.
- Builtin rules beyond C/C++ (a later release, but the rule model must not
  rule them out).
- Compatibility with legacy Jolt's Python recipes.

**Anti-goals: what makes this a failure even if it works**

- A recipe whose evaluation result depends on anything that isn't in its
  fingerprint.
- A language that looks like Python but can't do what Python does, which
  trains users to expect the wrong things.
- Hidden rule ordering or implicit rule firing that makes builds hard to debug.

## 3. Constraints

- Jolt is C++26 on go++, built with GCC 16 (ADR-0001). The parser and
  evaluator are C++. A parser generator or library is a new dependency and
  needs an ADR ("go++ first", `principles.md`).
- File names are fixed: `jolt.build` (at most one per directory) and
  `jolt.workspace` at the workspace root. Output goes to `.jolt` at the
  workspace root.
- Task names are unique within a workspace (domain model).
- Recipes and rules must behave the same on Linux, macOS and Windows.

## 4. Approaches considered

Several independent choices were made, each between real alternatives.

### 4.1 How much programming a recipe can do: B (decided)

- **A. Pure declaration** (TOML/HCL-like). Trivial to fingerprint, but authors
  hit walls (for example "add this flag only on Windows").
- **B. Declarations plus bounded expressions.** Conditions, string
  interpolation and list operations; no user functions and no unbounded loops.
  **Chosen:** it removes Python's analysis problem without forcing every bit of
  logic into builtins.
- **C. A small general language** (Starlark-like). The most power, but close to
  the "can't analyze without running" problem being left behind.

### 4.2 Where logic lives: C (decided)

- **A. Everything in DSL rules.** C/C++ header discovery and msvc quirks become
  awkward DSL.
- **B. Everything in C++.** Every new kind of build step needs a Jolt release.
- **C. A few primitives in C++; rules in the DSL.** **Chosen.** Builtin
  maintainers and recipe authors use the same language and tools.

### 4.3 What a task hands to its dependents: B (decided)

- **A. One artifact per task.** Consumers wait for everything, which defeats O3.
- **B. Several named artifacts per task** (for example `headers` and
  `archive`). **Chosen:** consumers' compiles depend only on `headers`, so O3
  is visible in the recipe.
- **C. Job-to-job wiring across tasks in rules.** Too low-level for recipes; it
  stays an internal detail of the primitives.

### 4.4 How configuration flows: B, extended (decided)

- **A. Explicit parameters on every dependency.** Repetitive, and a forgotten
  parameter builds for the wrong target.
- **B. Target and toolchain flow down automatically; task parameters are
  explicit.** **Chosen**, with the owner's extension: configuration is per node,
  not per build. Several configurations run in parallel, and any dependency can
  switch configuration.
- **C. Parameters with the same name flow down.** Breaks when two libraries use
  the same name for different things.

### 4.5 Naming configurations: A (decided)

- **A. Named configurations in `jolt.workspace`.** **Chosen.**
- **B. Literal values wherever a configuration is chosen.** Verbose, and a typo
  silently creates a new configuration.

### 4.6 Which configuration attributes are fingerprinted: B (decided)

- **A. All attributes.** Adding an unrelated attribute rebuilds everything.
- **B. Only attributes the task instance read, plus OS, architecture and
  toolchain identity, always.** **Chosen.** This is possible because
  evaluation is bounded and analyzable.

### 4.7 Syntax family: A (decided)

- **A. Braces and blocks, expressions first-class** (HCL-like). **Chosen:**
  unambiguous block extent for errors and editors.
- **B. Indentation** (Python/Starlark look). Rejected: it looks like Python but
  isn't.
- **C. Data files with expressions in strings.** Rejected: expressions as
  strings.

### 4.8 Rule style: explicit jobs (decided)

- **Explicit `for each` / `job` blocks inside rules.** **Chosen.**
- **Make-style implicit pattern rules.** Rejected: hidden ordering.

### 4.9 Reusing sets of tasks: components and classes (decided)

The owner asked for something like BitBake classes, mainly to stamp out the
same set of tasks (library, tests, static analysis) across many components,
not to define a fixed chain of steps inside one component.

- **Several classes on one component, sharing one set of values; each
  `use class.x { ... }` block adds values for that class only.** **Chosen**
  (the per-use block was the owner's proposal). It's the same binding model
  as rules in a task.
- **A separate section per class inside the component.** Rejected: more
  structure for an edge case.
- **Only editing generated tasks afterwards.** Kept as a secondary mechanism,
  not the main one.

## 5. The design

### 5.1 Files

| File | Holds |
| --- | --- |
| `jolt.workspace` | One `workspace` block and any number of `config` blocks. **(decided: configurations live here)** |
| `jolt.build` | Any number of `task` blocks. **(proposed:** `rule` blocks are not allowed here) |
| `*.rules` | `rule` blocks, in the rules directory that `jolt.workspace` names. **(proposed)** |
| `*.classes` | `class` blocks, in the same directory as rules. **(proposed)** |

Builtin rules ship with Jolt as `*.rules` files in the same language
**(decided)**.

### 5.2 Lexical and syntactic shape (decided: family A; details proposed)

- Blocks are `keyword name { ... }`. Assignments are `name = expression`.
  Statements are separated by newlines, with no semicolons. **(proposed)**
- Comments: `#` to the end of the line. **(proposed)**
- Strings are double-quoted, with interpolation `${expression}`. **(proposed)**
- Lists are `[a, b]` and maps are `{ key = value }`. **(proposed)**

### 5.3 Types (proposed)

`string`, `bool`, `int`, `path`, `list<T>` and `map<string, T>`. There is no
null.

- A `path` is relative to the directory of the file it was written in, is
  normalized, and must stay inside the workspace. A path that escapes is an
  evaluation error.
- Types are checked during evaluation. Every error names the file, line and
  column, plus the expected and actual type.
- Built-in operations (proposed minimum): `glob(patterns...)` (sorted, and
  never following symbolic links, matching ENGINE-001), list concatenation `+`,
  `x in list`, `cond ? a : b`, `==`, `!=`, `&&`, `||`, `!`, string
  interpolation, and member access on paths (`p.stem`, `p.ext`, `p.dir`,
  `p.name`).
- Also (designer's call, so the builtin rules can be written without user
  functions): string functions `join`, `replace`, `starts_with`, `ends_with`,
  `split`; and bounded list operations: a comprehension
  `[for x in xs if cond: expr]`, plus `filter_ext(list, ".cpp")`, `unique` and
  `sorted`. Comprehensions iterate over a finite list only.

### 5.4 Tasks (decided: tasks, parameters and named artifacts; syntax proposed)

```
task lib {
  param debug:   bool   = false
  param backend: string in ["epoll", "iocp"] = config.os == "windows" ? "iocp" : "epoll"

  use rule.cxx.library
  sources = glob("src/*.cpp")
  headers = glob("include/**/*.h")
  defines = debug ? ["LIB_DEBUG"] : []
  env     = ["CC_LAUNCHER"]

  export headers { incpaths = ["include"] }
}

task app {
  use      rule.cxx.executable
  requires = [lib]
  sources  = ["main.cpp"]
  defines  = config.os == "windows" ? ["WIN32"] : []
}
```

- **Parameters** have a type, an optional list of allowed values, and either a
  default or no default. A parameter without a default must be bound.
  **(proposed)**
- **`requires`** lists dependencies by task name. A dependency can bind
  parameters and switch configuration:
  `requires = [lib { debug = true }, firmware [config = cortex-m4-gcc]]`.
  **(syntax proposed)**
- **`use`** applies a rule to the task. Rules apply in the order they are
  listed **(decided)**.
- **`env`** declares environment variables that are passed into the task's
  jobs. Only declared variables are passed, and their values are influences
  **(decided, in `principles.md`)**.
- **`export <name> { ... }`** defines or extends a named artifact. Rules
  define the usual ones (`headers` and `archive` for a C/C++ library). A task
  can extend them or add more. **(decided: named artifacts; syntax proposed)**
- A **task instance** is a task plus bound parameters plus its configuration,
  restricted to the attributes that it read (5.6).

**Binding a task body to its rules (decided)**

- A task body is declarative. All of its assignments are collected first,
  into one set of names per task. Where an assignment appears relative to the
  `use` lines doesn't matter.
- The `use` rules then run in the order they are listed. A rule's `param` is
  filled from the task's value of the same name.
- `use rule.x { ... }` adds or sets values for that rule only: `+=` extends
  the task's value for that rule, and `=` replaces it for that rule. Other
  rules don't see it. (The same mechanism applies to classes, 5.12.)
- `provides` appends to the task's set of names, for the rules listed after it.
  `outputs(...)` refers to the jobs of the rule that calls it.
- Errors: assigning a name that no rule in the task declares; two rules
  declaring the same name with different types.

### 5.5 Configurations (decided)

```
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  toolchain.version = "14"
  sysroot   = "/opt/sysroots/linux-amd64"
}

config cortex-m4-gcc {
  os = "none"  arch = "armv7em"  toolchain = "gcc"
  board = "stm32f4"          # arbitrary attributes are allowed
}
```

- A configuration is a named set of attributes. `os`, `arch` and `toolchain`
  are required. `toolchain.version` and `sysroot` are standard optional
  attributes. Any other attribute is allowed. **(decided)**
- Recipes and rules read attributes as `config.<name>`. Reading an attribute
  that the configuration doesn't define is an evaluation error naming the
  attribute and the configuration. **(proposed)**
- Configuration flows down every `requires` edge unless that edge switches it
  **(decided)**. One build can request several configurations. On the CLI:
  `jolt build app@linux-amd64-gcc app@windows-arm64-msvc` **(decided:
  named; syntax proposed)**.
- `jolt.workspace` names a default configuration used when the CLI gives
  none. Without one, the default is the builtin configuration `host`, which
  describes the machine running the client. **(proposed)**

**Target versus execution platform (decided)**

- A configuration describes the **target** (what is built for), plus the
  **execution platform** its jobs need: an OS and architecture, written as
  `exec { os = "linux"  arch = "amd64" }`. It defaults to the target's own OS
  and architecture, and it is required when `os = "none"` (bare-metal
  targets).
- The scheduler sends each job to a worker whose OS, architecture and
  toolchains match the job's execution platform and toolchain.
- `[config = exec]` on a dependency means "built for the execution platform
  of the job that uses it". It replaces the earlier `[config = host]` for
  tools such as `protoc`.
- Workers report the toolchains they have, with their identities (version
  and binary hash), to the scheduler. The client fingerprints using those
  reported identities, so it doesn't need every toolchain installed (for
  example msvc on a Linux client). Local builds use the identities of the
  local toolchains.
- Two paths that reach the same task with the same parameters and the same
  values for the attributes it reads reach **one** task instance, which is
  built once. **(decided)**

### 5.6 Fingerprinting what was read (decided)

The unit that is fingerprinted, looked up and cached is the **job**
(IDENT-INV-001, CACHE-INV-001, ADR-0005). A named artifact is the published
output of the jobs that produce it. Jobs that parse or evaluate recipes create
other jobs and publish no artifact. **(designer's call, from the domain
model)**

While evaluating a task instance, the evaluator records every configuration
attribute it reads. Every job of that task instance includes in its
fingerprint:

- the values of exactly those attributes;
- always, the OS, the architecture and the toolchain identity
  (IDENT-INV-001).

Everything that the evaluation result can depend on must be recorded.
Because the language has no hidden inputs (5.9), the recorded set is
complete. This is how adding an attribute such as `board` to a configuration
leaves unrelated C++ libraries untouched.

### 5.7 Rules and primitives (decided: model; syntax proposed)

```
rule protobuf {
  param protos: list<path>
  tool  protoc = task protobuf.protoc [config = exec]

  for each p in protos {
    job {
      inputs  = [p]
      outputs = ["${p.stem}.pb.cc", "${p.stem}.pb.h"]
      run ["${protoc}", "--cpp_out=${out}", p]
    }
  }

  provides sources += outputs(".pb.cc")
  provides headers += outputs(".pb.h")
}

task api {
  use rule.protobuf { protos = glob("proto/*.proto") }
  use rule.cxx.library
}
```

- **`for each x in list`** is the only loop. It iterates over a finite list,
  so evaluation stays bounded. **(decided)**
- **`job { inputs, outputs, run }`** declares one job: its inputs, its outputs
  (relative to the job's output directory `${out}`), and its command. These
  declarations drive the sandbox and the fingerprint. **(decided)**
- **`run`** is an argument list, not a shell string: `run ["${protoc}",
  "--cpp_out=${out}", p]`, and each element is one argument with no quoting
  rules. Placeholders for machine-specific locations (`${out}`, tool paths,
  staged inputs) stay symbolic in the job and in its fingerprint, and the
  worker substitutes them just before running. Fingerprints are therefore
  identical across machines and operating systems (ADR-0006). A recipe that
  needs a shell runs one explicitly as the first argument. **(designer's
  call)**
- **`provides <list> += ...`** adds a rule's outputs to the task's lists, so
  that later rules in the task consume them. This is how rules compose.
  **(decided)**
- **`tool name = task X [config = exec]`** depends on a task built for the
  execution platform of the jobs that use it, and binds its executable for use
  in commands. **(decided)**
- **Primitives in C++** **(decided: C++; set proposed)**: run a sandboxed
  command; expand a `for each` into jobs; the C/C++ compile with header
  discovery (gcc/clang depfiles, msvc `/showIncludes`); link; archive.
  Builtin rules such as `rule.cxx.library` and `rule.cxx.executable` are DSL
  rules over these primitives.
- Primitives appear in rules as typed job kinds, for example
  `job cxx.compile { source = p  incpaths = ...  defines = ... }`. Each one
  validates its fields like a rule `param`. **(designer's call)**
- **Toolchain differences live in the primitives.** Translating flags (`-I`
  versus `/I`), header discovery (depfiles versus `/showIncludes`), and
  archive and link conventions are C++ inside the compile, link and archive
  primitives. DSL rules pass toolchain-neutral fields. **(designer's call:
  this is the reason for C in 4.2)**

### 5.7.1 Reading dependencies' artifacts (decided)

- Rules read the artifacts of a task's dependencies as
  `deps.<artifact>.<field>`, for example `deps.headers.incpaths` and
  `deps.archive.files`, collected over all of the task's `requires`.
- `headers` and `archive` are transitive by default: `app` sees the headers
  and archives of `lib`'s own dependencies, and link order follows dependency
  order.
- A dependency marked private (`requires = [private zlib]`) is visible to the
  task itself but not passed further up.
- A `requires` edge makes a consumer's jobs wait only for the artifacts its
  rules actually read. That keeps O3 working: compiles read
  `deps.headers`, and only the link reads `deps.archive`.

### 5.8 Generated headers and ordering (decided)

- Everything in a task's `headers` list (written by hand, provided by a rule,
  or from the `headers` artifacts of its dependencies) is a possible input of
  every compile job in the task. A compile job therefore depends on the jobs
  that produce those headers.
- Across tasks, a consumer's compiles wait for the producer's `headers`
  artifact (including generated headers), but not for the producer's compiles
  or archive. That's how O3 holds.
- Known cost, accepted for the first release: compiles in a task wait for all
  header-generating jobs in that task, even unused ones. Splitting generated
  headers into their own task avoids it.
- **Handed to IDENT:** whether a compile job's fingerprint covers every
  possible header or the include set recorded from its previous compile.
  Until IDENT decides, the implementation may use "every possible header",
  which is always correct, only coarser. **(designer's call)**

### 5.9 What evaluation may not do (decided: bounded; list proposed)

There are no user-defined functions, recursion or `while` loops. Evaluation
can't read files (except through `glob`, whose result becomes an influence),
use the network, read the clock or random numbers, or read environment
variables other than declared `env` entries.

### 5.10 Workspace file (decided: in jolt.workspace; syntax proposed)

```
workspace {
  default_config = linux-amd64-gcc
  exclude        = ["third_party", "out"]     # answers ENGINE-001's open question
  rules          = "build/rules"
  cache     { url = "https://cache.example:9090" }
  scheduler { url = "https://sched.example:9091" }
}
```

Exclusions are paths relative to the workspace root. The output directory
`.jolt` is always excluded (ENGINE-001).

### 5.11 Names (decided: workspace-unique tasks; rule namespaces proposed)

- Task names are unique across the workspace. Two `jolt.build` files that
  define the same task name are an error naming both files.
- Rules are referenced as `rule.<namespace>.<name>`. Builtin rules live under
  namespaces such as `rule.cxx`. A workspace rule's namespace comes from its
  file name (`build/rules/protobuf.rules` defines `rule.protobuf.*`).
  **(proposed)** There is no `import` statement.

### 5.12 Components and classes (decided: model; syntax proposed)

A **class** defines a reusable set of tasks. A **component** is a named
instance in a `jolt.build` that applies one or more classes.

```
# build/classes/clang_tidy.classes
class clang_tidy {
  param sources:  list<path>
  param headers:  list<path>
  param defines:  list<string> = []
  param requires: list<task>   = []

  task ${name}.tidy {
    use rule.clang_tidy
    requires = requires
    sources  = sources
    headers  = headers
    defines  = defines
  }
}

# net/jolt.build
component net {
  use class.cxx_component                         # net, net.test
  use class.clang_tidy { defines += ["TIDY"] }    # net.tidy; only it sees TIDY
  use class.cppcheck                              # net.cppcheck

  sources  = glob("src/*.cpp")
  headers  = glob("include/**/*.h")
  tests    = glob("test/*.cpp")
  defines  = ["NET_STATIC"]
  requires = [base, zlib]

  task net.test { env += ["NET_TEST_PORT"] }      # extend one generated task
}
```

- **Shared values.** Values are written once, in the component. Each class
  declares the `param`s it needs, and a class that declares `sources` receives
  the component's `sources`. `name` is the component's name, bound
  implicitly. **(decided)**
- **Per-class values.** `use class.x { ... }` adds (`+=`) or sets (`=`) values
  for that class only, exactly as with rules (5.4). **(decided)**
- **Generated tasks.** Each class adds its own tasks, named from the
  component (`net`, `net.test`, `net.tidy`). Names stay unique across the
  workspace; a clash is an error naming both places. **(decided: stamping out
  tasks)**
- **Extending a generated task.** A component can add to a generated task's
  lists and set its parameters with `task <generated name> { ... }`, but it
  can't remove a task. **(proposed)**
- **Classes are independent.** A class reads only the component's shared
  values and its own `use` block, never another class's generated tasks, so
  the order of `use class` lines doesn't matter. A class that needs a value
  must declare it as a `param`. **(proposed)**
- **Errors.** Two classes declaring the same param with different types; a
  component value that no class declares. **(proposed)**
- Classes may `use` other classes; a cycle between classes is an evaluation
  error. Classes follow the same bounded rules as everything else (5.9).
  **(proposed)**
- Not a goal: BitBake-style fixed chains of steps (fetch, configure, compile,
  ...) inside one component. Ordering between generated tasks comes only from
  `requires`.

### 5.13 Errors (proposed)

Every parse or evaluation error names the file, line and column, says what
was expected, and is reported per recipe. One broken recipe fails the build
through the normal failure policy (`domain/README.md`), and errors from every
recipe parsed so far are reported together.

## 6. Left to the builder

**Process (from AGENTS.md):** this design doesn't authorize implementation.
The next step is draft DSL requirements (`DSL-001` onwards) and an ADR,
approved by the owner. Implementation starts with the front end (lexer,
parser, evaluator and the in-memory model of evaluated tasks, rules and job
declarations, tested in isolation), because the engine, sandbox and cache
don't exist yet. **(designer's call)**

- Grammar details not shown here (operator precedence, escaping in strings,
  number formats), as long as they match the examples.
- The parser technique. A hand-written recursive-descent parser needs no ADR.
  A generator or library does.
- The in-memory representation of evaluated tasks and rules.
- How `for each` expansion maps onto engine jobs, within ADR-0004 and
  ADR-0005.

## 7. Follow-up

- Record this design as an ADR for the DSL, and as draft DSL requirements
  (`DSL-001` onwards) through the `add-requirement` skill.
- Update ENGINE-001's open question with the exclusion syntax (5.10).
- IDENT: decide how compile fingerprints handle headers (5.8).
- Glossary: add **configuration**, **execution platform**, **primitive**,
  **named artifact**, **class** and **component**.
- DIST: worker matching on execution platform and reported toolchains (5.5).
