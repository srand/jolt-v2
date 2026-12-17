# VS Code: build tasks and requests with Ctrl+Shift+B — design

Date: 2026-12-14. Size: small change. Requirement to write: IDE-003 (new; extends IDE-001).

## Intent

A developer editing C++ sources in a Jolt workspace presses Ctrl+Shift+B and
builds a task, with parameters and a configuration if they want, without
writing a `tasks.json` and without leaving the editor. Today the extension
(`editors/vscode`, IDE-001) only highlights and runs `jolt lsp`.

## Goals

- Ctrl+Shift+B offers, in VS Code's build task picker:
  1. the build requests built recently in this workspace folder, most recent first;
  2. one entry, "Build request…";
  3. one entry per task name `jolt list` prints (ENGINE-011).
- Picking a task builds it bare: `jolt build <task>`. Picking a recent request rebuilds it.
- "Build request…" opens an input with suggestions from Jolt's own
  completion of build requests (CLI-001): task names, `<param>=`, allowed
  values, `@config`, each with its description. Enter builds the typed request.
- Builds run as VS Code tasks in a terminal, with a problem matcher that puts
  the compiler's errors and warnings in the Problems panel.
- After a successful start, the request moves to the top of the recent list.

## Non-goals

- Finding the task that compiles the open file (dropped: a picker is enough for now).
- Building on save, watching the workspace (a later idea).
- Jobs (`<request>:<job>`), `-d`, `-j` and other options in the request input.
- `jolt clean`, `jolt inspect`, `jolt compdb` from VS Code; a test explorer.

## Anti-goals

- A second implementation of request completion in the extension or the
  language server: suggestions must be exactly what the shell gets.
- A stale task list: task names are asked for each time the picker opens.
- Anything written into the repository (`.vscode/tasks.json`) unless the user
  chooses VS Code's own "Configure Default Build Task".

## Constraints

- IDE-001 rule 2: the extension bundles no Jolt and uses the jolt on PATH or
  `jolt.path`; if jolt can't run, the one existing error message, and no tasks.
- CLI-001: completion reads the recipes fresh, never runs a job, never touches
  `.jolt`; an error in the recipes yields no candidates and no message.
- `jolt list` takes about 14 ms on this repository, so it is run every time
  the picker opens, with no caching.
- An approved requirement (IDE-003) comes before implementation.

## Approaches

- **A. The extension runs `jolt list` and `jolt __complete build` (picked).**
  A task provider in the extension; no Jolt change. Completion reuses CLI-001
  through the hidden command the shell scripts call, so IDE-003 makes that
  command's input and output a contract the extension relies on.
- B. Ask the language server through a custom LSP request. Rejected: it would
  duplicate CLI-001's completion in `src/lsp/server.cpp` and extend the
  protocol, for no speed gain.
- C. Generate `.vscode/tasks.json`. Rejected: goes stale, clutters the repo,
  and can't take parameters.

## Decided

- Approach A; parameters and configuration input are in scope.
- The picker contents and order above.

## My calls (correct if wrong)

- The recent list holds up to 10 requests per workspace folder, kept in the
  extension's workspace state (not in the repository).
- ~~Each task entry carries an "edit" button~~: dropped in implementation,
  VS Code's task picker has no item buttons; "Build request…" completes the
  task name instead.
- `jolt` runs with the workspace folder as its working directory; in a
  multi-root window, each folder gets its own entries, labelled by folder.
- If `jolt list` fails (a recipe error), the picker shows the recent requests
  and "Build request…" only; the error shows up when the build runs.

## Left to the builder

- How "Build request…" prompts from within the task system (e.g. a
  `CustomExecution` that shows the input and then starts a regular shell task
  for the request).
- The problem matcher's pattern, after checking how paths appear in
  `jolt build`'s compiler output (relative to the recipe, absolute, or
  sandbox paths per CXX-001 rule 2) and making them resolve to workspace files.
- The exact wording of IDE-003 (via the add-requirement skill), including the
  `jolt __complete` contract and the tests for it.
- Note: `artifacts/jolt/bin/jolt` predates the latest completion commit and
  returns no candidates; test against a fresh build.
