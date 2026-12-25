# Editor support

Jolt helps you write its files in your editor: it marks errors as you
type, completes names, shows documentation, jumps to definitions and
formats. This page says what you get and how to set it up.

It works through a **language server**, `jolt lsp`: a program that an
editor starts and asks about the files you have open. `jolt lsp` speaks
the Language Server Protocol 3.17, over stdin and stdout, for
`jolt.workspace`, `jolt.build`, `*.rules` and `*.classes` files. It is
part of the `jolt` binary, so there is nothing else to install.

- With VS Code, install Jolt's extension, which starts the server for you:
  see [VS Code](#vs-code).
- Any other editor with an LSP client can use it: configure the client to
  run `jolt lsp` for those files.

The page uses words from the [language tutorial](language/tasks.md): a
task, its params, the rules it uses, presets and classes.

## What it does

### Diagnostics

The server reports the problems of the open file as you type:

- syntax errors;
- formatting that isn't canonical, which means that it differs from what
  `jolt fmt` would write;
- evaluation errors of the tasks, rules and classes the file defines:
  unknown names, type errors, unknown rules, tasks and classes, values no
  rule declares, and so on.

Diagnostics use the open editors' contents, not only the files on disk, so
an edit you haven't saved in one file counts when another is checked. They
use the workspace's default configuration. An error in another file that
stops this one from evaluating is shown on this file's first line, naming
the other file.

**Checks.** Diagnostics run no job and no program, with one exception.
A recipe can ask the toolchain a question, as in
`cc.has_header("sys/epoll.h")` (see [Checks](guide/checks.md)), and the
rest of its task may depend on the answer, which only a compile gives. So
that your typing never waits for a compiler, the server works with the
answers it has:

- When you **open or save** a file whose tasks read checks, the server
  looks their answers up in the local cache and, for those the cache
  doesn't have, runs the check jobs in the background, on your machine,
  in the sandbox. The answers go to the local cache, where your next
  build finds them.
- When you **edit** the file, the server only looks answers up. A check
  you just typed runs when you save.
- While a check that a task reads has no answer, the editor shows an
  information diagnostic at the call, saying that the check is running,
  or that saving the file or building the task runs it. The task's other
  diagnostics would be guesses without the answer, so the server holds
  them back, and reports them when the answer arrives.
- A check that couldn't be performed, for example because the compiler
  crashed, is an error at the call.

The server never asks the shared cache or a scheduler for an answer, and
it doesn't build a toolchain that a task provides: a check for such a
toolchain is answered once a build has put the toolchain in the local
cache. Closing a file cancels the checks that were still running for it.

**Included workspaces.** A workspace can include other workspaces, each
with a `jolt.workspace` of its own, and can give an include a `namespace`
and a list of the `tasks` it shows (see
[namespaces](reference/workspace.md#namespaces-and-the-tasks-you-see)).
The server knows the tasks of included workspaces as a build does: by
their full names under an include entry's `namespace`, and only those its
`tasks` lists. Requiring a task the list hides is therefore the same error
in the editor as in the build. The open editors' contents of an included
workspace's files count too.

**A file inside an included workspace.** Such a file is checked as part of
the outermost workspace that includes it:

- The server looks in the directories above the file's own
  `jolt.workspace` for workspaces whose include entries reach it, directly
  or through other included workspaces, and uses the one nearest the file
  system's root.
- The file's names then mean what they mean when `jolt build` runs there.
  A task name the included workspace doesn't define is the including
  workspace's, so `requires = [zlib]` in a namespaced workspace finds the
  root's `zlib`, and completion, hover and go to definition follow it.
- A workspace that nothing above it includes is checked on its own.

**Remote includes.** A remote include is an included workspace that Jolt
fetches as an archive and unpacks in `.jolt/remote/`. A file there is
checked in the workspace whose build unpacked it, and isn't held to the
canonical format.

### Completion

The server completes:

| Where | What |
| --- | --- |
| in `requires` | task names, by the names the workspace sees. Not abstract tasks (tasks that are only a base for others), which are completed after `task <name> :` instead |
| after `use rule.` | rule names |
| after `use class.` | class names |
| after `use preset.` and `use final preset.` | preset names: the workspace's and the [builtin ones](reference/builtin-presets.md) |
| in a task body | the params of the rules the task uses, by task-scope address, as `cxx.defines`; also after a family such as `cxx.` on the right side of a use block |
| in a use block and in its `inherit` list | the same params, by short name |
| after `pp.`, where `pp` is a rule result | the fields of the result |
| in a primitive job | its fields |
| after `config =` and `@` | configuration names |
| after `config.` | configuration attributes |
| where an expression may stand | the [locals](language/expressions.md#locals) visible there |

Some of these words, briefly. A rule's params are addressed in a task as
`<family>.<name>`, where the family is the first part of the rule's name
(`cxx` for `rule.cxx.library`): that is the task-scope address. A use
block is the `{ ... }` after a `use rule.<name>` line, where the same
params go by their short names. A rule result is the name a use line is
assigned to (`pp = use rule.<name>`), whose fields are what the rule
provides. [How values reach rules](language/data-flow.md) explains them.

### Hover

Hovering shows:

- over a task, its documentation (the `#` comments above it) and where it
  is defined;
- over a param, its type, allowed values, default and documentation, also
  by its short name in a use block;
- over a rule or class, its params;
- over a preset, its values and the presets it uses;
- over a result, its rule and its fields;
- over a local, its type and the line of its `let`.

### Go to definition

Go to definition works on a task, rule, class, preset, host program,
system library or local, and from a path in a recipe to that file. A
builtin rule or preset opens read-only, from the `jolt` that runs the
language server.

### Formatting

The server formats exactly as `jolt fmt` formats. A document with a syntax
error isn't formatted; the error is reported instead. The code of a
`python { ... }` block is left as written
([Python jobs](rules/python.md)).

### What it never does

The server never runs a job, a host program or anything else, and never
changes `.jolt` or the cache.

## VS Code

The extension is in `editors/vscode` of the Jolt repository. It doesn't
include Jolt: it runs the `jolt` on your `PATH`, or the one the
`jolt.path` setting names, as `jolt lsp`. Syntax highlighting works even
without Jolt; everything else needs it, and the extension shows one error
naming `jolt.path` if it can't run it. The code of a `python { ... }` block
is highlighted as Python, with VS Code's Python grammar.

To install it, package it from a checkout of the Jolt repository (this
needs Node.js, for `npm`) and install the package:

```sh
cd editors/vscode
npm install
npx @vscode/vsce package
code --install-extension jolt-0.4.0.vsix
```

`npm install` fetches what packaging needs, `npx @vscode/vsce package`
writes the extension as `jolt-0.4.0.vsix`, and the last command installs
that file into VS Code.

The extension formats these files with `jolt fmt` every time they are saved,
so recipes stay canonical. To turn that off, set `editor.formatOnSave` to
`false` for the `[jolt]` language in your settings.

### Building from VS Code

The extension provides build tasks, so that VS Code's *Run Build Task*
(Ctrl+Shift+B) builds with Jolt. When no default build task is configured,
it offers, for each workspace folder:

- one task for each name that `jolt list` prints in the folder;
- *Build request…*, which opens an input where you type a build request,
  such as a task with parameters or a configuration, with completion of
  what you have typed so far;
- the requests you built through *Build request…* in that folder before,
  at most 10, the most recently built first.

Each one runs `jolt build <request>` in a VS Code terminal, in the
workspace folder. The gcc and clang errors and warnings of the build's
output appear in the Problems panel, at their file, line and column.

To build one request with Ctrl+Shift+B without the picker, use VS Code's
*Configure Default Build Task*, or write the entry in `tasks.json`
yourself:

```json
{ "type": "jolt", "request": "<request>" }
```

### The compilation database

C and C++ editor tools, such as Microsoft's C/C++ extension and clangd,
need to know how each source file is compiled: its include paths, defines
and flags. They read that from a **compilation database**, a file named
`compile_commands.json`. Jolt writes one with
[`jolt generate compdb`](reference/cli.md#jolt-generate-compdb), and the
extension keeps it current by running that command for you. Microsoft's
C/C++ extension or clangd then resolves the headers of your dependencies,
those of included workspaces, generated headers and the toolchain's,
without include paths in `.clangd` or your settings.

**Where it is written.** The extension writes the database at the setting
`jolt.compdb.path`, a path relative to the workspace folder
(`/`-separated), by default `.jolt/compdb/compile_commands.json`. That is
under `.jolt`, which the repository ignores, so no generated file appears
among your sources. Set it to `compile_commands.json` to keep the database
at the workspace root. An absolute path, or one outside the folder, isn't
used (the run fails, and its output names the setting).

**What it is generated for.** The extension runs `jolt generate compdb -o
<jolt.compdb.path> <request>` in the workspace folder, creating the
database's directory first. The request is that of the last build task you
started there with Run Build Task: a task name, a request typed in *Build
request…*, or a `tasks.json` request. Before any build, it runs `jolt
generate compdb` with no request, which requests what a bare `jolt build`
does, the `default` task.

**When it runs.** The command *Jolt: Generate Compilation Database* runs
it at any time. With the setting `jolt.compdb.auto` (on by default) it
also runs:

- when you open a folder that has no database at `jolt.compdb.path`, as
  after `jolt clean`, which removes `.jolt/compdb`;
- when you save a `jolt.workspace`, `jolt.build`, `*.rules` or `*.classes` file;
- when a build task of another request than the database's ends, whether
  it failed or not;
- when a file or directory is created, deleted or renamed, except under
  `.jolt` and `.git` and except the database itself.

Changes within 2 seconds of each other run it once, 2 seconds after the
last. One `jolt generate compdb` runs per workspace at a time; whatever
happens while it runs makes it run once more afterwards.

**How you see it.** The status bar shows when it runs and when it failed;
clicking it shows `jolt generate compdb`'s output. A failure shows no
other message, and the earlier database stays in use. `jolt generate
compdb` replaces the database all at once, so it is never missing while a
new one is written.

#### Telling the C/C++ tools where the database is

The C/C++ extension and clangd each have a setting that names the
database. The extension offers to set it for you, once:

- **Microsoft's C/C++ extension.** If `C_Cpp.default.compileCommands`
  isn't set in your user or workspace settings, the extension asks once,
  after the first successful run, whether C/C++ should use the database.
  *Yes* sets `C_Cpp.default.compileCommands` in the folder's workspace
  settings to `${workspaceFolder}/.jolt/compdb/compile_commands.json`
  (`${workspaceFolder}/` and `jolt.compdb.path`).
- **The clangd extension.** If `clangd.arguments` has no
  `--compile-commands-dir`, it asks once whether clangd should use the
  database. *Yes* adds
  `--compile-commands-dir=${workspaceFolder}/.jolt/compdb` (the database's
  directory) to `clangd.arguments` in the folder's workspace settings,
  keeping the arguments already there. With `jolt.compdb.path` set to
  `compile_commands.json`, clangd finds the database at the workspace root
  by itself, and the extension asks nothing about it.

A workspace may already be set up for a database at another path of the
folder: for example `C_Cpp.default.compileCommands` set to
`${workspaceFolder}/compile_commands.json` from an earlier version of the
extension, or a `--compile-commands-dir` naming another directory of the
folder. Then the extension asks once whether to use the database at its
new path; *Yes* changes that setting or replaces that argument. The
extension never deletes the old `compile_commands.json`; remove it
yourself when nothing uses it.

*No*, or dismissing a question, changes nothing, and it isn't asked again
in that workspace.

Apart from these settings, which you accept, the database's directory and
`jolt generate compdb`'s own output, the extension writes nothing into the
workspace.
