# Editor support

`jolt lsp` is a language server (Language Server Protocol 3.17, over stdin
and stdout) for `jolt.workspace`, `jolt.build`, `*.rules` and `*.classes`
files. Any editor with an LSP client can use it; Jolt's VS Code extension
does so out of the box.

## What it does

- **Diagnostics** for the open file, as you type: syntax errors,
  formatting that isn't canonical, and evaluation errors of the tasks,
  rules and classes the file defines (unknown names, type errors, unknown
  rules, tasks and classes, values no rule declares, ...). They use the
  open editors' contents, not only the files on disk, and the workspace's
  default configuration. An error in another file that stops this one from
  evaluating is shown on this file's first line, naming the other file.
  The tasks of included workspaces are known, as in a build: by their
  full names under an include entry's `namespace`, and only those its
  `tasks` lists, so requiring a task the list hides is the build's error
  ([namespaces](reference/workspace.md#namespaces-and-the-tasks-you-see)). The open editors' contents
  of an included workspace's files count too. A file of an included
  workspace is checked as part of the outermost workspace that includes
  it: the server looks in the directories above the file's own
  `jolt.workspace` for workspaces whose include entries reach it, directly
  or through other included workspaces, and uses the one nearest the file
  system's root. The file's names then mean what they mean when
  `jolt build` runs there: a task name the included workspace doesn't
  define is the including workspace's, so `requires = [zlib]` in a
  namespaced workspace finds the root's `zlib`, and completion, hover and
  go to definition follow it. A workspace that nothing above it includes
  is checked on its own. A file of a remote include, unpacked in
  `.jolt/remote/`, is checked in the workspace whose build unpacked it, and
  isn't held to the canonical format.
- **Completion** of task names in `requires`, by the names the workspace
  sees (not abstract tasks, which
  are completed after `task <name> :` instead), rule names after
  `use rule.`, class names after `use class.`, preset names, the
  workspace's and the [builtin ones](reference/builtin-presets.md), after
  `use preset.` and `use final preset.`, the params of the rules a
  task uses (by task-scope address in the task body, as `cxx.defines`, also
  after a family such as `cxx.` on the right side of a use block; by short
  name in a use block and in its `inherit` list), the fields of a result
  after `pp.`, the fields of primitive jobs, configuration names after
  `config =` and `@`, attributes after `config.`, and the
  [locals](language/expressions.md#locals) visible where an expression may
  stand.
- **Hover**: over a task, its documentation (the `#` comments above it)
  and where it is defined; over a param, its type, allowed values, default
  and documentation, also by its short name in a use block; over a rule or
  class, its params; over a preset, its values and the presets it uses;
  over a result, its rule and its fields; over a local, its type and the
  line of its `let`.
- **Go to definition** of a task, rule, class, preset, host program,
  system library or local, and from a path in a recipe to that file. A
  builtin rule or preset opens read-only, from the `jolt` that runs the
  language server.
- **Formatting**, exactly as `jolt fmt` formats. A document with a syntax
  error isn't formatted; the error is reported instead. The code of a
  `python { ... }` block is left as written
  ([Python jobs](rules/python.md)).

The server never runs a job, a host program or anything else, and never
changes `.jolt` or the cache.

## VS Code

The extension is in `editors/vscode` of the Jolt repository. It doesn't
include Jolt: it runs the `jolt` on your `PATH`, or the one the
`jolt.path` setting names, as `jolt lsp`. Syntax highlighting works even
without Jolt; everything else needs it, and the extension shows one error
naming `jolt.path` if it can't run it. The code of a `python { ... }` block
is highlighted as Python, with VS Code's Python grammar.

```sh
cd editors/vscode
npm install
npx @vscode/vsce package
code --install-extension jolt-0.4.0.vsix
```

The extension formats these files with `jolt fmt` every time they are saved,
so recipes stay canonical. To turn that off, set `editor.formatOnSave` to
`false` for the `[jolt]` language in your settings.

### The compilation database

The extension keeps a compilation database current by running
[`jolt generate compdb`](reference/cli.md#jolt-generate-compdb), so that Microsoft's C/C++
extension or clangd resolves the headers of your dependencies, those of
included workspaces, generated headers and the toolchain's, without
include paths in `.clangd` or your settings. It writes the database at the
setting `jolt.compdb.path`, a path relative to the workspace folder
(`/`-separated), by default `.jolt/compdb/compile_commands.json`: under
`.jolt`, which the repository ignores, so no generated file appears among
your sources. Set it to `compile_commands.json` to keep the database at the
workspace root; an absolute path, or one outside the folder, isn't used
(the run fails, and its output names the setting).

It runs `jolt generate compdb -o <jolt.compdb.path> <request>` in the workspace
folder, creating the database's directory first, for the request of
the last build task you started there with Run Build Task (a task name, a
request typed in *Build request…*, or a `tasks.json` request), or
`jolt generate compdb` with no request before any build, which requests what a bare
`jolt build` does, the `default` task. The command *Jolt: Generate
Compilation Database* runs it at any time. With the setting
`jolt.compdb.auto` (on by default) it also runs:

- when you open a folder that has no database at `jolt.compdb.path`, as
  after `jolt clean`, which removes `.jolt/compdb`;
- when you save a `jolt.workspace`, `jolt.build`, `*.rules` or `*.classes` file;
- when a build task of another request than the database's ends, whether
  it failed or not;
- when a file or directory is created, deleted or renamed, except under
  `.jolt` and `.git` and except the database itself.

Changes within 2 seconds of each other run it once, 2 seconds after the
last. One `jolt generate compdb` runs per workspace at a time; whatever happens
while it runs makes it run once more afterwards. The status bar shows
when it runs and when it failed; clicking it shows `jolt generate compdb`'s output.
A failure shows no other message, and the earlier database stays in use.
`jolt generate compdb` replaces the database all at once, so it is never missing
while a new one is written.

With Microsoft's C/C++ extension, and `C_Cpp.default.compileCommands` not
set in your user or workspace settings, the extension asks once, after the
first successful run, whether C/C++ should use the database; *Yes* sets
`C_Cpp.default.compileCommands` in the folder's workspace settings to
`${workspaceFolder}/.jolt/compdb/compile_commands.json` (`${workspaceFolder}/`
and `jolt.compdb.path`). With the clangd extension, and no
`--compile-commands-dir` in `clangd.arguments`, it asks once whether clangd
should use the database; *Yes* adds
`--compile-commands-dir=${workspaceFolder}/.jolt/compdb` (the database's
directory) to `clangd.arguments` in the folder's workspace settings,
keeping the arguments already there. With `jolt.compdb.path` set to
`compile_commands.json`, clangd finds the database at the workspace root
by itself, and the extension asks nothing about it.

A workspace set up for a database at another path of the folder, such as
`C_Cpp.default.compileCommands` set to
`${workspaceFolder}/compile_commands.json` from an earlier version of the
extension, or a `--compile-commands-dir` naming another directory of the
folder, is asked once whether to use the database at its new path; *Yes*
changes that setting or replaces that argument. The extension never
deletes the old `compile_commands.json`; remove it yourself when nothing
uses it. *No*, or dismissing a question, changes nothing, and it isn't
asked again in that workspace.

Apart from these settings, which you accept, the database's directory and
`jolt generate compdb`'s own output, the extension writes nothing into the
workspace.
