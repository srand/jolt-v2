# Jolt for VS Code

Highlighting, diagnostics, completion, hover, go to definition and
formatting for Jolt recipes: `jolt.workspace`, `jolt.build`, `*.rules` and
`*.classes` (IDE-001, ADR-0012).

The extension doesn't include Jolt. It runs the `jolt` on `PATH`, or the
one the `jolt.path` setting names, as `jolt lsp`. Without it, files are
still highlighted and the extension shows one error.

## Build and install

```sh
cd editors/vscode
npm install
npx @vscode/vsce package     # jolt-0.1.0.vsix
code --install-extension jolt-0.1.0.vsix
```
