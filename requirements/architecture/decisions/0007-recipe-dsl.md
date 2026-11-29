# ADR-0007: A bounded, brace-and-block recipe language with C++ primitives

- **Status:** accepted
- **Date:** 2026-11-26
- **Requirements:** DSL-001 to DSL-016

## Context

Legacy Jolt's Python recipes are slow to load, are evaluated serially, and
can't be analyzed or fingerprinted without running arbitrary code
(`../../product/vision.md`). The new recipes must be parsed and evaluated as
parallel jobs (ADR-0004), must be fingerprinted exactly (IDENT-INV-001), must
let compiles in dependent tasks overlap (outcome O3), and must support several
targets and toolchains in one build. The full design, including the
alternatives for each choice, is in
`../../../docs/superpowers/specs/2026-11-26-dsl-design.md`.

## Decision

- **Bounded expressions.** Recipes are declarations plus bounded expressions:
  conditions, interpolation, string functions and list operations over finite
  lists. There are no user-defined functions, no recursion, no `while`, and no
  hidden inputs (no file reads other than `glob`, no network, no clock, no
  undeclared environment). Evaluating a recipe always finishes.
- **Syntax:** braces and blocks, with expressions as first-class values.
- **Logic layers:** a few primitives in C++ (sandboxed command, per-file job
  expansion, C/C++ compile with header discovery, link, archive), which own
  toolchain differences. Rules, classes and the builtin C/C++ rules are
  written in the DSL.
- **Tasks** have typed parameters, several **named artifacts**, and
  dependencies. Rules read dependencies' artifacts as
  `deps.<artifact>.<field>`, transitively unless a dependency is private, and
  a consumer's jobs wait only for the artifacts its rules read.
- **Configurations** are named attribute sets in `jolt.workspace`: target OS,
  architecture and toolchain, optionally toolchain version and sysroot, plus
  arbitrary attributes, and an execution platform. They flow down
  dependencies, any dependency can switch configuration, and one build can use
  several. `[config = exec]` builds a tool for the platform of the jobs that
  use it. (Syntax note, 2026-11-29: DSL-007 now writes this `tool@exec`, and
  any other configuration `task@<config>`; a task can pin its configuration
  with `use config.<name>`. The bracket form is no longer valid syntax. The
  decision is unchanged.)
- **Fingerprints** include only the configuration attributes a task instance
  read, plus OS, architecture and toolchain identity, always.
- **Binding:** a task's or component's values form one shared set. Rules and
  classes declare `param`s that are filled by name, and `use x { ... }` adds
  values for that rule or class only.
- **Components and classes:** a class defines a reusable set of tasks, and a
  component applies one or more classes to stamp them out.

## Alternatives considered

Each choice and its rejected alternatives are listed in section 4 of the
design document. In short:

- **Pure declaration:** rejected as too weak.
- **A Starlark-like general language:** rejected as hard to analyze.
- **Indentation syntax:** rejected because it looks like Python but isn't.
- **Data files with expressions in strings:** rejected.
- **All logic in C++, or all in DSL:** both rejected.
- **One artifact per task:** rejected because it defeats O3.
- **Explicit or same-name parameter propagation:** both rejected.
- **Fingerprinting every configuration attribute:** rejected.
- **Make-style implicit pattern rules:** rejected.

## Consequences

- The parser and evaluator are Jolt's own C++ code. A parser generator or
  library would need its own ADR.
- The evaluator must record which configuration attributes each task
  instance reads.
- The scheduler must match jobs to workers by execution platform and
  toolchain, and workers must report toolchain identities (DIST).
- How compile fingerprints cover headers is still to be decided under IDENT.
  Until then, implementations use "every possible header".
