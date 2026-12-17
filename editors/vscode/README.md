# Jolt for VS Code

Highlighting, diagnostics, completion, hover, go to definition and
formatting for Jolt recipes: `jolt.workspace`, `jolt.build`, `*.rules` and
`*.classes` (IDE-001, ADR-0012).

The extension doesn't include Jolt. It runs the `jolt` on `PATH`, or the
one the `jolt.path` setting names, as `jolt lsp`. Without it, files are
still highlighted and the extension shows one error.

## Build with Ctrl+Shift+B

Run Build Task (Ctrl+Shift+B) offers, for each workspace folder (IDE-003):

- the build requests you built through *Build request…*, most recent first;
- *Build request…*: type a request, such as `lib:debug=true@linux-amd64-gcc`,
  with suggestions from jolt's own completion (`jolt __complete build`, as
  in the shell); choosing a suggestion fills it in, choosing the first item
  builds what you typed;
- one task per name `jolt list` prints, asked anew each time.

Each runs `jolt build <request>` in a terminal, with the workspace folder as
its working directory; gcc's and clang's errors and warnings appear in the
Problems panel. To make Ctrl+Shift+B build one of them directly, use
*Tasks: Configure Default Build Task*, which writes an entry such as
`{"type": "jolt", "request": "lib@linux-amd64-gcc"}` to `.vscode/tasks.json`.

## Build and install

```sh
cd editors/vscode
npm install
npx @vscode/vsce package     # jolt-0.2.0.vsix
code --install-extension jolt-0.2.0.vsix
```

## Tests

```sh
npm test                     # unit tests, jolt replaced by canned output
JOLT_TEST_JOLT=/path/to/jolt nix-shell ../../shell.nix --run 'node --test test/acceptance.test.js'
```

The acceptance tests run IDE-003's scenarios against that jolt in a
temporary workspace (S07 compiles with gcc, so it needs the Nix shell).
