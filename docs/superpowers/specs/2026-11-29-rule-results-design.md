# Rule results and explicit data flow between rules — design

Status: approved (2026-11-29)

## Intent

Today a task is one shared namespace. Every value the task assigns reaches
every rule the task uses that declares a param of that name, and
`provides cxx.sources += ...` appends to what later rules read. Two rules
that declare the same name share the value silently when the types match
(DSL-008). DSL-021 went further: any rule could add to another rule's
artifact.

The problem is **naming conflicts**, above all with builtin rules, which
developers don't control and whose param lists they can't see. A workspace
rule that happens to declare or provide `cxx.flags` changes what
`rule.cxx.library` compiles with, and nothing says so.

This design makes data flow between rules explicit when the developer wants
it. It keeps today's convenience, where task-wide values reach rules by
default, for the values the developer writes themselves.

## Goals

- A rule's outputs can be fenced off: assigned to a symbol, they reach only
  what names that symbol.
- A use block can say exactly what it takes from the task.
- Rules declare short param names, and the family prefix is only the
  address of a value in task scope.
- Existing recipes keep their meaning: task-scope values such as
  `cxx.std = "c++26"` and unassigned uses work as today, except for the
  rules that provided into another family (see Results).

## Non-goals

- No new job capabilities, such as capturing stdout or running a shell.
- No change to how dependencies' artifacts are read (`deps.*`,
  `<task>.<artifact>.<field>`, DSL-009).
- No change to fingerprints beyond what renaming rule params forces
  (see Constraints).

## Anti-goals

- A rule must not be able to change, without the task saying so, another
  rule's params or artifacts. DSL-021 did exactly that, and is retired.
- Recipes must not get more verbose for the common single-rule task.
  `use rule.cxx.library` with task-scope values stays a valid recipe.

## The design (decided)

### Families and names

- A rule declares its params by short names: `param sources: list<path>`.
- A rule's **family** is the first part of its name (`cxx` for
  `rule.cxx.library`), and nothing else sets it (decided 2026-11-29: the
  `family` line was dropped).
- A param may declare its own task-scope address with `from <address>`,
  overriding `<family>.<name>`: `param defines: list<string> from cxx.defines`
  in `rule tidy.run` reads task-scope `cxx.defines` (and its per-file
  values). The address may name any family, builtin ones included, since it
  only reads (decided 2026-11-29).
- In task scope, values are addressed as `<family>.<name>`, such as
  `cxx.std = "c++26"` or `cmake.shared = true`. Builtin rules keep their
  families (cxx, cmake, meson, http, googletest), so tasks that mix
  families don't collide in task scope. This is why the prefix stays.
- Inside a rule body, in a use block and in a result, names are short.
- A workspace rule whose name claims a builtin family
  (cxx, cmake, meson, http, googletest) is an evaluation error naming the
  rule and the family. Workspace rules use their own family, such as
  `rule pp.gen`. A `rule.cxx.preprocess` would be a builtin rule, specified
  on its own (decided 2026-11-29).

### Using a rule

```text
task build {
  cxx.std = "c++26"                                  # task scope
  pp = use rule.cxx.preprocess { sources = glob("src/*.cpp") }
  use rule.cxx.library {
    inherit [std, warnings]                          # or: inherit none
    use preset.jolt.cxx
    sources = pp.sources
  }
  export headers { incpaths += pp.incpaths }
}
```

- `use rule.<name>` with no block gets its params from task scope
  (`<family>.<name>`), then the params' defaults.
- `use rule.<name> { ... }` sets (`=`) or appends to (`+=`) a param for
  that rule only, by its short name. `+=` appends to the value the block
  inherited.
- `use preset.<name>` inside a use block applies the preset to that rule
  only.
- **Inheritance:** by default a use block inherits every task-scope value
  of its family. The statement `inherit none` makes it inherit nothing,
  and `inherit [std, warnings]` inherits only those names. `inherit` is a
  statement, not an assignment, so it can't clash with a param called
  `inherit`.
- In a use block the left side of an assignment is the rule's param, by its
  short name. The right side reads the task body as today: task params,
  results (`pp.sources`) and task-scope values by full name (`cxx.std`).
  So `use rule.googletest.run { filter = filter }` sets the rule's filter
  from the task's param (my call).
- A param's value is resolved in this order: the use block's own
  assignments (and presets inside it), then task scope (as far as
  `inherit` allows), then the param's default.

### Results

- `x = use rule.<name> { ... }` assigns the use to the symbol `x`. Each of
  the rule's provides becomes a field of `x`, for example `x.sources`, and
  goes nowhere else.
- An unassigned use puts its provides into task scope, under the rule's
  family, as `<family>.<name>`, appending as `provides ... +=` does today.
- A rule can't provide into another family's names (decided 2026-11-29).
  This rules out `provides cxx.sources += ...` from `rule.jolt.proto` and
  from the protobuf example's `rule.proto.cxx`. Both move to results
  (`p = use rule.jolt.proto { ... }`, then `sources = p.sources` in the
  library's use block), along with the recipes that use them. These are
  the only recipes whose meaning changes.
- Task scope is a single set of values. `inherit` filters by name, whatever
  put the value there, and a provided value still reaches only the use
  lines after the one that provided it, as today (my call).
- A result can be read in later use blocks of the task, in its export
  blocks and in its file blocks.

### Derived tasks (DSL-019)

- As today, a derived task inherits the base task's task-scope values, not
  its use lines. Values inside use blocks aren't passed on. A recipe that
  wants to share values with derived tasks keeps them in task scope
  (my call).

### Artifacts

- DSL-021 is retired (2026-11-29). A rule adds only to its own artifacts.
  A task adds to an artifact through its own export blocks, which can read
  results: `export headers { incpaths += proto.incpaths }`.
- `rule.jolt.proto_headers` stays until this design is implemented. It
  then goes, replaced by an export block in `task jolt.proto`.

## Approaches considered

1. **Explicit results with default inheritance (chosen).** Assigned uses
   fence their outputs off, and unassigned uses behave as today. Opting out
   of inheritance is per use block. This fixes the clashes rules cause,
   keeps task-wide settings convenient, and old recipes keep working.
2. **Full isolation, no task scope.** Every rule sees only its use block.
   It's the most explicit, but every shared setting (std, warnings, flags)
   has to be repeated or put in a preset in each block, and every recipe
   changes. Rejected because recipes get longer for no gain in the common
   case.
3. **Keep the shared namespace and drop the prefix.** It's simplest, but
   the clashes come back between families (`shared`, `libs`, `headers`).
   Rejected: it's the problem itself.

Also considered for the family: an explicit `family` line in every rule,
and a per-param address (`param sources from cxx.sources`). The rule name
is the only source of the family: the user dropped the `family` override
(2026-11-29). For inheritance, a
keyword on the use line (`isolated`) and a task-wide switch were
considered. The `inherit` statement was chosen because it covers both
"nothing" and "only these".

## Constraints

- Requirements are the source of truth (AGENTS.md). This design is
  implemented through requirement changes, made with the add-requirement
  workflow and approved by the user: DSL-008 (major), DSL-009, DSL-012,
  DSL-019, DSL-020, and the param declarations of the builtin rules'
  requirements (CXX-002, CXX-003, CXX-006, CXX-007, CXX-008, CMAKE-001,
  CMAKE-002, MESON-001, MESON-002, DOWNLOAD-001, PKGCONFIG-002).
- IDENT-INV-001: a job's fingerprint includes its params. Rules declaring
  short names must not change any fingerprint, or, if that can't be
  avoided, the change happens once and is stated in the requirement change.
- The language server (IDE-001) completes, hovers and checks the new forms.
- Both builds (legacy and new Jolt) keep passing their gates at each step.

## Left to the builder

- The concrete grammar for `x = use ...` and `inherit`, within
  the DSL's existing style (DSL-001), and `jolt fmt`'s canonical form.
- The error messages and their locations for the new error cases, at least:
  - reading a result field the rule doesn't provide;
  - reading a result before its use line;
  - `inherit` naming a param the rule doesn't declare;
  - a result symbol that clashes with a param, a dependency name or another
    result (as DSL-009's name rule);
- How file blocks (DSL-012) address per-file params under the new names.
- The order of migration: builtin rules, workspace rules (rules/*.rules),
  recipes, docs, editor support.
