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

## The compilation database

The extension keeps a compilation database current with `jolt generate compdb`
(IDE-004), so that the C/C++ extension or clangd resolves the headers of
dependencies, generated headers and the toolchain's. It writes it at
`jolt.compdb.path`, relative to the workspace folder and `/`-separated, by
default `.jolt/compdb/compile_commands.json` (under `.jolt`, which the
repository ignores); `compile_commands.json` keeps it at the workspace
root, and an absolute path or one outside the folder fails the run, its
output naming the setting. It creates the database's directory and runs
`jolt generate compdb -o <jolt.compdb.path> <request>` in the workspace folder, for
the request of the last build task you started there (a task name, a
request you typed in *Build request…*, or a `tasks.json` request), or
`jolt generate compdb` with no request before any build, which is the `default`
task's. The last built request is kept in VS Code's storage for the
workspace.

- *Jolt: Generate Compilation Database* (Command Palette) runs it now.
- With `jolt.compdb.auto` (on by default) it also runs when the folder
  opens without a database at `jolt.compdb.path` (as after `jolt clean`),
  when a `jolt.workspace`,
  `jolt.build`, `*.rules` or `*.classes` file is saved, when a build task
  of another request than the database's ends (after it, never during it,
  also when it failed), and when a file is created, deleted or renamed
  (not under `.jolt` or `.git`, and not the database itself). Changes
  within 2 seconds of each other run it once, 2 seconds after the last.
- One `jolt generate compdb` runs per workspace at a time; changes while it runs
  run it once more afterwards.
- The status bar shows *Compilation database* while it runs and
  *Compilation database failed* after a failure, until it next succeeds;
  click it for the output. A failure shows no other message, and the
  earlier database stays in use.
- With Microsoft's C/C++ extension, if `C_Cpp.default.compileCommands`
  isn't set, the extension asks once, after the first successful run,
  whether C/C++ should use the database: *Yes* sets it in the folder's
  workspace settings to `${workspaceFolder}/.jolt/compdb/compile_commands.json`.
- With clangd, if `clangd.arguments` has no `--compile-commands-dir`, it
  asks once whether clangd should use the database: *Yes* adds
  `--compile-commands-dir=${workspaceFolder}/.jolt/compdb` to
  `clangd.arguments` in the folder's workspace settings, keeping the
  arguments there. With `jolt.compdb.path` = `compile_commands.json` it
  asks nothing: clangd finds the database at the workspace root.
- A workspace whose `C_Cpp.default.compileCommands` or
  `--compile-commands-dir` names another database or directory of the
  folder, such as `${workspaceFolder}/compile_commands.json` from version
  0.3, is asked once whether to use the database at its new path; *Yes*
  changes that setting. The old `compile_commands.json` is never deleted.

Apart from `jolt generate compdb`'s output, the database's directory and the
settings you accept, the extension writes nothing into the workspace.

## Build and install

```sh
cd editors/vscode
npm install
npx @vscode/vsce package     # jolt-0.4.0.vsix
code --install-extension jolt-0.4.0.vsix
```

## Tests

```sh
npm test                     # unit tests, jolt replaced by canned output
JOLT_TEST_JOLT=/path/to/jolt nix-shell ../../shell.nix --run 'node --test test/acceptance.test.js'
```

The acceptance tests run IDE-003's and IDE-004's scenarios against that
jolt in a temporary workspace (IDE-003 S07 and the IDE-004 tests use gcc,
and IDE-004 S06 protoc and protobuf, so they need the Nix shell).
