# Rule Results Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Rules declare short param names in a family. A use can be
assigned to a symbol that holds the rule's provides. Use blocks control
what they inherit from task scope and can apply presets. No rule writes
into another family's names.

**Architecture:** The parser gains three statements: `<sym> = use rule.x
{...}`, `inherit none|[...]` inside use blocks, and `family <name>` inside
rule bodies. The evaluator (`src/dsl/rules.cpp`, `runRule`) resolves a
param from the use block, then task scope `<family>.<name>` filtered by
`inherit`, then the default. A rule's provides go to its result symbol, or
to task scope under its own family. Fingerprints keep keying params by
`<family>.<name>`, so unchanged recipes keep their fingerprints.

**Tech Stack:** C++26 on go++, googletest, legacy Jolt (build), Jolt DSL
(`src/builtin/*.rules`, `rules/*.rules`).

**Spec:** `docs/superpowers/specs/2026-11-29-rule-results-design.md`

## Global Constraints

- Requirements are the source of truth (AGENTS.md). Task 0 changes them,
  and the user must approve them before Task 1 starts.
- Gates after every task: `aint check` (0 errors); BUILD
  `python3 -m jolt build jolt/tests jolt` (warnings are errors); the full
  test binary `artifacts/jolt_tests/bin/jolt_tests` passing. Also the
  new-Jolt build `artifacts/jolt/bin/jolt build jolt.cli jolt.tests`.
- Every build and test runs under
  `flock /home/rbrt/git/jopp/.git/jolt-build.lock` in a clean musl shell:
  `env -i HOME=$HOME USER=$USER TERM=dumb PATH=$HOME/.local/bin:/nix/var/nix/profiles/default/bin:/usr/bin:/bin nix-shell --run '...'`.
- Tests are named after scenario IDs: `TEST(DSL008, S16_...)`.
- Fingerprints of jobs whose recipes don't change must not change
  (IDENT-INV-001). After Task 2, a cached `jolt build jolt.cli` must be all
  hits.
- Commit messages quote requirement IDs and end with
  `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.

## Review Focus

- `inherit none` with `+=` in the block: `sources += ["a.cpp"]` appends to
  the param's default, not to an absent task value. Test in Task 3.
- The same rule used twice unassigned in one task: the second use sees the
  first one's provides in task scope, as today. Test in Task 5.
- A result symbol that equals a task param, a dependency name or another
  result: an evaluation error naming both. Test in Task 5.
- A file block matching a generated source that reached the compile rule
  only through a result (`sources = pp.sources`): it still applies
  (DSL-012). Test in Task 5.
- A task that writes a short name outside a use block (`std = "c++26"` at
  task level): still the existing "no rule used by the task declares" error,
  with no silent mapping. Test in Task 2.

---

### Task 0: Requirement changes (needs the user's approval)

**Files:**
- Modify: `requirements/features/dsl/DSL-008.json`, `DSL-008.feature`
- Modify: `requirements/features/dsl/DSL-009.json`, `DSL-012.json`, `DSL-019.json`, `DSL-020.json` (+ `.feature` where scenarios change)
- Modify: `requirements/glossary` entry for "family" and "rule result" (wherever the glossary lives under `requirements/product/`)

- [ ] **Step 1: Rewrite DSL-008 with the add-requirement skill**, following the design's "The design (decided)" section rule by rule:
  - families: from the rule name, or `family`, and the builtin-family error;
  - short param names;
  - task-scope address `<family>.<name>`;
  - use-block resolution order, and the right-hand side reading the task body;
  - `inherit`;
  - results;
  - unassigned provides into the rule's own family only, so cross-family provides are an error.

  Add scenarios S16 onwards, one per rule above and one per error case listed under "Left to the builder". Set status to `draft`.
- [ ] **Step 2: Amend the others.** DSL-009: a task's export block reads results. DSL-012: file blocks address per_file params by `<family>.<name>`, and match sources a rule received through a result. DSL-019: use-block values aren't inherited. DSL-020: `use preset.x` inside a use block. Each goes to `draft`.
- [ ] **Step 3: Run `aint check`.** Expected: 0 errors.
- [ ] **Step 4: Commit,** then **stop and ask the user to approve** DSL-008, -009, -012, -019 and -020. Don't start Task 1 before they do.

### Task 1: Grammar: results, `inherit`, `family`

**Files:**
- Modify: `src/dsl/ast.hpp` (Stmt), `src/dsl/parser.cpp`, `src/dsl/format.cpp`, `src/dsl/ast.cpp` (Dump)
- Test: `tests/dsl/parser_test.cpp`, `tests/dsl/format_test.cpp`

**Interfaces:**
- Produces:
  - `Stmt::Kind::inherit`, with `std::optional<std::vector<std::string>> names` (none = `inherit none`).
  - `Stmt::Kind::family`, with `name`.
  - `Stmt::result` (`std::string`, empty if unassigned) on `Stmt::Kind::use`.
  - `use preset.<name>` is allowed as a statement inside a use body.

- [ ] **Step 1: Write failing parser tests:** `DSL008Syntax.AUseAssignedToASymbol` (`pp = use rule.cxx.preprocess { sources = ["a.cpp"] }` dumps `(use pp rule.cxx.preprocess ...)`), `DSL008Syntax.InheritNoneAndList`, `DSL008Syntax.FamilyInARule`, `DSL008Syntax.PresetInAUseBlock`.
- [ ] **Step 2: Run** `jolt_tests --gtest_filter='DSL008Syntax*'`. Expected: FAIL.
- [ ] **Step 3: Implement the parsing and Dump.** `inherit`, `family` and `use` are statement keywords, so `inherit = 1` stays an assignment.
- [ ] **Step 4: Write failing format round-trip tests:** `DSL017.CanonicalUseResultInheritFamily`. The canonical forms are `pp = use rule.x {`, `inherit none`, `inherit [std, warnings]` and `family cxx`.
- [ ] **Step 5: Implement the formatting, and run both filters.** Expected: PASS.
- [ ] **Step 6: Commit.**

### Task 2: Families and short params, with builtins migrated

**Files:**
- Modify: `src/dsl/rules.hpp` (`RuleDef::family`), `src/dsl/rules.cpp` (`CollectRules`, `paramNames`, `useBlockName`, `undeclaredNames`, `runRule`)
- Modify: `src/builtin/{cxx,cmake,meson,http,googletest}.rules` (`param cxx.sources` → `param sources`, and every body reference)
- Modify: `rules/jolt.rules`, `examples/**/rules/*.rules`, and tests that declare prefixed params: `tests/acceptance/rules_test.cpp`, `tests/acceptance/classes_test.cpp`, `tests/lsp/server_test.cpp`, `tests/dsl/*`
- Test: `tests/acceptance/rules_test.cpp`

**Interfaces:**
- Produces:
  - `std::string RuleDef::family`, set by `CollectRules` from the name's first part, or from a `family` statement.
  - `std::string Address(const RuleDef&, const std::string& param)`, which returns `family + "." + param`.
  - `TaskEvaluation::values` and the fingerprint params stay keyed by `Address(...)`.

- [ ] **Step 1: Write failing tests:**
  - `DSL008.S16_ARuleDeclaresShortNamesAddressedByFamilyInTaskScope`: `rule demo.gen { param n: string }` with task `demo.n = "x"` gives the job `n = x`.
  - `DSL008.S17_FamilyStatementOverridesTheName`.
  - `DSL008.S18_AWorkspaceRuleInABuiltinFamilyIsAnError`: `rule cxx.mine {}` in `rules/x.rules` fails, naming `cxx.mine` and `cxx`, and so does `family cmake`.
  - `DSL008.S19_AShortNameAtTaskLevelIsUndeclared` (Review Focus).
  - `DSL008.S31_TheRightSideOfAUseBlockReadsTheTaskBody`: `param filter` in the task with `use rule.googletest.run { filter = filter }` runs the program with the task param's value.
- [ ] **Step 2: Run** `--gtest_filter='DSL008.S1[6-9]*'`. Expected: FAIL.
- [ ] **Step 3: Implement it.** Param lookup uses `Address(def, s.name)` in task scope and the short name in the use block. The rule body's scope binds short names. A rule param name containing a dot is an evaluation error naming it ("a rule declares params by short names").
- [ ] **Step 4: Migrate every builtin and workspace rule, and every test fixture,** to short names.
- [ ] **Step 5: Run the full gates,** then the cached new-Jolt build of `jolt.cli`. Expected: tests pass and every lookup is `: hit`, with no fingerprint change.
- [ ] **Step 6: Commit.**

### Task 3: `inherit`

**Files:**
- Modify: `src/dsl/rules.cpp` (`runRule`: the `local` map)
- Test: `tests/acceptance/rules_test.cpp`

- [ ] **Step 1: Write failing tests:**
  - `DSL008.S20_InheritNoneSeesNoTaskValues`: task `cxx.std = "c++26"`, block `inherit none`; the compile gets the default `c++20`.
  - `DSL008.S21_InheritListLetsOnlyThoseThrough`.
  - `DSL008.S22_InheritNamingAnUndeclaredParamIsAnError`: names the param, the rule and the location.
  - `DSL008.S23_PlusEqualsWithInheritNoneAppendsToTheDefault` (Review Focus).
- [ ] **Step 2: Run them.** Expected: FAIL.
- [ ] **Step 3: Implement it.** Before the block's assignments are applied, filter `local` to the family addresses that `inherit` allows. Values provided earlier in task scope are filtered the same way.
- [ ] **Step 4: Run the full gates.** Expected: PASS.
- [ ] **Step 5: Commit.**

### Task 4: Presets inside a use block

**Files:**
- Modify: `src/dsl/rules.cpp` (`runRule`, `presetValues`)
- Test: `tests/dsl/preset_test.cpp`

- [ ] **Step 1: Write failing tests:**
  - `DSL020.S<NN>_APresetInAUseBlockAppliesToThatRuleOnly`: a preset setting `cxx.std = "c++26"`, used inside the library's block but not the executable's; only the library's compiles get c++26.
  - `DSL020.S<NN>_APresetValueOfAnotherFamilyIsIgnoredInTheBlock`.

  Take the `<NN>` from Task 0.
- [ ] **Step 2: Run them.** Expected: FAIL.
- [ ] **Step 3: Implement it.** Apply the preset's values whose address is `<family>.<name>` of this rule as the block's first assignments, before the block's own. Ignore other addresses.
- [ ] **Step 4: Run the full gates.** Expected: PASS.
- [ ] **Step 5: Commit.**

### Task 5: Results, and no cross-family provides

**Files:**
- Modify: `src/dsl/rules.cpp` (the `provides` handling, `runRule`, the scope of later uses, export blocks, file blocks, the name-clash check at `rules.cpp:526`)
- Modify: `rules/jolt.rules` (jolt.proto provides `sources`, `headers` and `incpaths` in its own family; delete `rule jolt.proto_headers`), `jolt.build` (`task jolt.proto` uses a result and an export block), and `examples/protobuf/` (the same change)
- Test: `tests/acceptance/rules_test.cpp`

**Interfaces:**
- Consumes: `RuleDef::family` and `Address` (Task 2).
- Produces: a result is a map `Value` bound in the task scope under its symbol, with one field per short provides name.

- [ ] **Step 1: Write failing tests:**
  - `DSL008.S24_AnAssignedUsesProvidesAreFieldsOfItsResult`: `pp = use rule.demo.gen`, then `use rule.cxx.library { sources = pp.sources }` compiles the generated file, and `cxx.sources` in task scope is unchanged.
  - `DSL008.S25_AnUnassignedUseProvidesIntoItsOwnFamily`.
  - `DSL008.S26_ProvidingIntoAnotherFamilyIsAnError`: `provides cxx.sources += ...` in `rule demo.gen` fails, naming the rule, `cxx.sources` and the location.
  - `DSL008.S27_ReadingAMissingResultFieldIsAnError`: names the field and the fields the result has.
  - `DSL008.S28_ReadingAResultBeforeItsUseLineIsAnError`.
  - `DSL008.S29_AResultSymbolClashingWithAParamOrDependencyIsAnError` (Review Focus).
  - `DSL009.S<NN>_AnExportBlockReadsAResult`.
  - `DSL012.S<NN>_AFileBlockMatchesASourceReceivedThroughAResult` (Review Focus).
  - `DSL008.S30_TheSameRuleTwiceUnassignedSeesTheFirstsProvides` (Review Focus).
- [ ] **Step 2: Run them.** Expected: FAIL.
- [ ] **Step 3: Implement it.**
  - `provides <short> = | += <value>` collects the rule's result fields.
  - An assigned use binds them under its symbol.
  - An unassigned use appends each field to `Address(def, name)` in task scope.
  - A dotted provides name is an error.
- [ ] **Step 4: Migrate** `rule.jolt.proto`, `task jolt.proto` and the protobuf example. Delete `rule.jolt.proto_headers`.
- [ ] **Step 5: Run the full gates and the new-Jolt build.** Expected: PASS. jolt.lib's compiles still find `scheduler.pb.hpp` through jolt.proto's export block.
- [ ] **Step 6: Commit.**

### Task 6: Derived tasks, editor support, docs, traceability

**Files:**
- Modify: `src/lsp/server.cpp` (completion of result fields, `inherit` names and family addresses; hover on a result symbol)
- Modify: `docs/language/data-flow.md`, `docs/rules/writing-rules.md`, `docs/reference/language.md`, `docs/rules/*.md` (builtin param tables now show the short names, plus the task-scope address)
- Modify: `requirements/verification/traceability.yaml` (the new DSL-008, -009, -012, -019 and -020 evidence)
- Test: `tests/acceptance/classes_test.cpp`, `tests/lsp/server_test.cpp`

- [ ] **Step 1: Write failing tests:**
  - `DSL019.S<NN>_ADerivedTaskDoesntInheritUseBlockValues`;
  - `IDE001.CompletesResultFieldsAndInheritNames`;
  - `IDE001.HoverOnAResultShowsItsRuleAndFields`.
- [ ] **Step 2: Run them.** Expected: FAIL. The DSL-019 test may already pass; if so, keep it as evidence.
- [ ] **Step 3: Implement the language server additions.**
- [ ] **Step 4: Update the docs and traceability,** then run `aint check` and the full gates. Expected: 0 errors, all tests pass.
- [ ] **Step 5: Commit.**
