# ADR-0012: A language server in the jolt binary, and a thin VS Code extension

- **Status:** accepted
- **Date:** 2026-11-27
- **Requirements:** IDE-001

## Context

IDE-001 asks for diagnostics, completion, hover, go to definition and
formatting of recipes in VS Code, plus syntax highlighting. Everything that
knows the recipe language is C++ in Jolt (ADR-0007): the parser, the
formatter (DSL-017) and the evaluator. VS Code extensions run in JavaScript;
VS Code speaks the Language Server Protocol to a server process over stdio.
Jolt's only language so far is C++ on go++ (ADR-0001), and adding a
third-party library needs an ADR (principles.md).

## Decision

The language server is a `jolt lsp` command in the jolt binary, written in
C++ on go++ like the rest of Jolt, reusing the parser, formatter and
evaluator, with JSON-RPC over stdio on go++'s encoding/json. The VS Code
extension in `editors/vscode` is thin: a `package.json`, a TextMate grammar,
a language configuration, and a small JavaScript entry point that starts
`jolt lsp` with Microsoft's `vscode-languageclient` package, its only
dependency. It is packaged with `vsce` into a `.vsix`; publishing it to a
marketplace is a separate decision.

## Alternatives considered

- **A language server in TypeScript or another language:** it would
  reimplement the parser, formatter and evaluator, and drift from them.
- **A separate language-server executable:** a second binary to install and
  keep at the same version as jolt, for no gain over a subcommand.
- **No language server, only a grammar:** gives highlighting, but none of
  the diagnostics, completion or navigation IDE-001 asks for.

## Consequences

- The extension is the project's first non-C++ code and its first npm
  dependency (`vscode-languageclient`), built only for the extension.
- The server must evaluate recipes without running jobs or touching the
  cache (IDE-001), which the inspect mode (ENGINE-009) already provides.
- A server built into jolt always matches the language of the jolt that
  builds; an extension pointing at an older jolt shows that jolt's view.
- If diagnostics as you type need evaluation faster than a full workspace
  parse, the server needs incremental re-parsing; that would show as missed
  1-second budgets in IDE-001's tests.
