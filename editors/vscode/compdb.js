// Keeps the compilation database current (IDE-004): runs jolt generate compdb
// (IDE-002) for the last build request of IDE-003's build tasks, on the
// command Jolt: Generate Compilation Database and, with jolt.compdb.auto,
// when a folder without a database opens, a recipe is saved, a build of
// another request ends or a file is created, deleted or renamed. One
// jolt generate compdb per Jolt workspace at a time, a status bar item and an output
// channel, and the one-time questions whether C/C++ and clangd should use
// the database. The database is written at jolt.compdb.path, by default
// .jolt/compdb/compile_commands.json, below the workspace folder.
// The vscode API, the way jolt is run, the file system and the timers are
// passed in, so that the tests can drive this module.
'use strict';

const path = require('path');

const TYPE = 'jolt';
const DATABASE = 'compile_commands.json';
const PATH_SETTING = 'jolt.compdb.path';
const DEFAULT_PATH = '.jolt/compdb/compile_commands.json';  // rule 9
const DELAY = 2000;  // rule 3: triggers within 2 seconds start one generation
const CPPTOOLS = 'ms-vscode.cpptools';
const CPP_SETTING = 'default.compileCommands';
const CLANGD = 'llvm-vs-code-extensions.vscode-clangd';
const CLANGD_SETTING = 'arguments';
const CLANGD_DIR = '--compile-commands-dir';
const GENERATE = 'jolt.compdb.generate';
const SHOW_OUTPUT = 'jolt.compdb.showOutput';
const RECIPE_NAMES = new Set(['jolt.workspace', 'jolt.build']);
const RECIPE_EXTENSIONS = new Set(['.rules', '.classes']);

// VS Code's storage for the workspace (rules 1 and 6), never the workspace.
const lastBuildKey = (folder) => `jolt.compdb.lastBuild:${folder.uri.toString()}`;
const generatedForKey = (root) => `jolt.compdb.generatedFor:${root}`;
const askedKey = (folder) => `jolt.compdb.askedCpptools:${folder.uri.toString()}`;
const askedClangdKey = (folder) => `jolt.compdb.askedClangd:${folder.uri.toString()}`;
const askedMoveKey = (folder) => `jolt.compdb.askedMoveCpptools:${folder.uri.toString()}`;
const askedMoveClangdKey = (folder) => `jolt.compdb.askedMoveClangd:${folder.uri.toString()}`;

// A file whose save regenerates the database (rule 3).
function isRecipe(file) {
    const base = path.basename(file);
    return RECIPE_NAMES.has(base) || RECIPE_EXTENSIONS.has(path.extname(base));
}

// The workspace root of dir, as jolt finds it: the nearest directory at or
// above it that holds a jolt.workspace file; undefined outside a workspace.
function findRoot(dir, isFile) {
    let d = path.resolve(dir);
    for (;;) {
        if (isFile(path.join(d, 'jolt.workspace'))) return d;
        const parent = path.dirname(d);
        if (parent === d) return undefined;
        d = parent;
    }
}

// jolt.compdb.path as the database's path relative to the workspace folder,
// /-separated (rule 9): { rel } or, for an absolute path or one that leaves
// the folder, { error } naming the setting and its value.
function databasePath(value) {
    const bad = (why) => ({ error: `${PATH_SETTING} is ${JSON.stringify(value)}: ${why}` });
    if (typeof value !== 'string' || value.trim() === '') return bad('it must name a file relative to the workspace folder');
    if (path.posix.isAbsolute(value) || path.win32.isAbsolute(value)) return bad('an absolute path is not used; it must be relative to the workspace folder');
    const rel = path.posix.normalize(value);
    if (rel === '..' || rel.startsWith('../')) return bad('a path outside the workspace folder is not used');
    return { rel };
}

// The database's file on this machine, below the folder.
const databaseFile = (folderPath, rel) => path.join(folderPath, ...rel.split('/'));

// Whether a file created, deleted or renamed below root regenerates the
// database (rule 3): not under .jolt or .git, and not the database itself
// (database: its file), nor the file jolt generate compdb writes beside it and
// renames over it.
function watched(file, root, database = path.join(root, DATABASE)) {
    const parts = path.relative(root, file).split(path.sep);
    if (parts.some((p) => p === '.jolt' || p === '.git')) return false;
    if (database) {
        if (file === database) return false;
        if (path.dirname(file) === path.dirname(database)) {
            const name = path.basename(file);
            const db = path.basename(database);
            if (name.startsWith(`${db}.`) && name.endsWith('.tmp')) return false;
        }
    }
    return true;
}

// The value of C_Cpp.default.compileCommands for the database at rel below
// the folder (rules 6 and 10).
function databaseSetting(rel) {
    return `\${workspaceFolder}/${rel}`;
}

// The clangd argument for the database at rel below the folder (rule 7).
function clangdArgument(rel) {
    const dir = path.posix.dirname(rel);
    return dir === '.' ? `${CLANGD_DIR}=\${workspaceFolder}` : `${CLANGD_DIR}=\${workspaceFolder}/${dir}`;
}

// A setting's path as a path on this machine: ${workspaceFolder} replaced,
// relative to the folder.
function settingPath(folderPath, value) {
    if (typeof value !== 'string' || value === '') return undefined;
    const v = value.replace(/\$\{workspaceFolder\}/g, folderPath);
    return path.resolve(folderPath, v);
}

// Whether p lies in the folder.
function inFolder(folderPath, p) {
    const rel = path.relative(folderPath, p);
    return rel === '' || (!rel.startsWith('..') && !path.isAbsolute(rel));
}

// The --compile-commands-dir argument in args: its index, how many
// arguments it takes (1 for --compile-commands-dir=<dir>, 2 for
// --compile-commands-dir <dir>) and its directory; undefined if none.
function clangdDirArgument(args) {
    if (!Array.isArray(args)) return undefined;
    for (let i = 0; i < args.length; i++) {
        const a = args[i];
        if (typeof a !== 'string') continue;
        if (a.startsWith(`${CLANGD_DIR}=`)) return { index: i, count: 1, dir: a.slice(CLANGD_DIR.length + 1) };
        if (a === CLANGD_DIR) return { index: i, count: 2, dir: args[i + 1] };
    }
    return undefined;
}

// The value of the folder's workspace settings (rules 6, 7 and 10).
function folderValue(inspected) {
    if (!inspected) return undefined;
    return inspected.workspaceFolderValue !== undefined ? inspected.workspaceFolderValue : inspected.workspaceValue;
}

// deps: { vscode, program() -> the jolt to run, run(program, args, cwd,
// onOutput) -> Promise<{ ok }>, state: a Memento (VS Code's workspace
// storage), isFile(path) -> bool, mkdir(dir): creates dir and its parents
// if they don't exist, timers: { setTimeout, clearTimeout },
// delay: ms (DELAY) }.
function createCompdb(deps) {
    const { vscode, program, run, state, isFile } = deps;
    const mkdir = deps.mkdir || (() => {});
    const timers = deps.timers || { setTimeout, clearTimeout };
    const delay = deps.delay === undefined ? DELAY : deps.delay;

    const folders = () => vscode.workspace.workspaceFolders || [];
    const roots = new Map();     // folder URI -> its workspace root, or null
    const slots = new Map();     // workspace root -> { timer, running, pending, failed }
    const watchers = new Map();  // folder URI -> its file system watcher
    let output;
    let item;
    let generating = 0;
    let question = Promise.resolve();

    function rootOf(folder) {
        const k = folder.uri.toString();
        if (!roots.has(k)) roots.set(k, findRoot(folder.uri.fsPath, isFile) || null);
        return roots.get(k) || undefined;
    }
    // What rule 4 counts as one Jolt workspace: its root, or the folder
    // itself outside a workspace.
    const keyOf = (folder) => rootOf(folder) || path.resolve(folder.uri.fsPath);
    function slot(key) {
        if (!slots.has(key)) slots.set(key, { timer: undefined, running: undefined, pending: undefined, failed: false });
        return slots.get(key);
    }

    const auto = (folder) => vscode.workspace.getConfiguration('jolt', folder.uri).get('compdb.auto', true) !== false;
    // jolt.compdb.path for the folder (rule 9), as databasePath gives it.
    const databaseOf = (folder) => databasePath(vscode.workspace.getConfiguration('jolt', folder.uri).get('compdb.path', DEFAULT_PATH));

    // Rule 5: running, failed or nothing to show.
    function showStatus() {
        if (!item) return;
        const failed = [...slots.values()].some((s) => s.failed);
        if (generating > 0) {
            item.text = '$(sync~spin) Compilation database';
            item.tooltip = 'Jolt: generating the compilation database with jolt generate compdb';
            item.show();
        } else if (failed) {
            item.text = '$(error) Compilation database failed';
            item.tooltip = 'Jolt: jolt generate compdb failed; the earlier compilation database is still used. Click for its output.';
            item.show();
        } else {
            item.hide();
        }
    }

    // Asks once per workspace (key), and runs yes after Yes.
    async function askOnce(folder, key, text, yes) {
        if (state.get(key(folder), false)) return;
        await state.update(key(folder), true);
        const answer = await vscode.window.showInformationMessage(text, 'Yes', 'No');
        if (answer === 'Yes') await yes();
    }

    // Rules 6 and 10: asks once, after a successful generation, whether
    // C/C++ should use the database at rel, or, when the folder's settings
    // name another database of the folder, use it at its new path.
    async function offerCpptools(folder, rel) {
        // Both questions only with C/C++ installed and enabled.
        if (!vscode.extensions.getExtension(CPPTOOLS)) return;
        const folderPath = folder.uri.fsPath;
        const config = vscode.workspace.getConfiguration('C_Cpp', folder.uri);
        const set = config.inspect(CPP_SETTING);
        const value = databaseSetting(rel);
        const update = () => config.update(CPP_SETTING, value, vscode.ConfigurationTarget.WorkspaceFolder);
        if (!set || (set.globalValue === undefined && set.workspaceValue === undefined && set.workspaceFolderValue === undefined)) {
            await askOnce(folder, askedKey,
                `Should C/C++ use Jolt's compilation database? Yes sets C_Cpp.default.compileCommands to ${value} in this folder's settings.`,
                update);
            return;
        }
        const current = folderValue(set);
        const p = settingPath(folderPath, current);
        if (!p || !inFolder(folderPath, p) || p === databaseFile(folderPath, rel)) return;
        await askOnce(folder, askedMoveKey,
            `Jolt's compilation database is now at ${value}. Should C/C++ use it there? Yes changes C_Cpp.default.compileCommands from ${current} to ${value} in this folder's settings.`,
            update);
    }

    // Rules 7 and 10: asks once, after a successful generation, whether
    // clangd should use the database at rel, unless it is at the workspace
    // root, or, when the folder's settings name another directory of the
    // folder, use its new directory.
    async function offerClangd(folder, rel) {
        // Both questions only with clangd installed and enabled.
        if (rel === DATABASE || !vscode.extensions.getExtension(CLANGD)) return;
        const folderPath = folder.uri.fsPath;
        const config = vscode.workspace.getConfiguration('clangd', folder.uri);
        const set = config.inspect(CLANGD_SETTING) || {};
        const arg = clangdArgument(rel);
        const scopes = [set.globalValue, set.workspaceValue, set.workspaceFolderValue];
        if (!scopes.some((v) => clangdDirArgument(v))) {
            await askOnce(folder, askedClangdKey,
                `Should clangd use Jolt's compilation database? Yes adds ${arg} to clangd.arguments in this folder's settings.`,
                async () => {
                    const args = config.get(CLANGD_SETTING, []);
                    await config.update(CLANGD_SETTING, [...(Array.isArray(args) ? args : []), arg], vscode.ConfigurationTarget.WorkspaceFolder);
                });
            return;
        }
        const args = folderValue(set);
        const found = clangdDirArgument(args);
        if (!found) return;
        const p = settingPath(folderPath, found.dir);
        if (!p || !inFolder(folderPath, p) || p === path.dirname(databaseFile(folderPath, rel))) return;
        const old = args.slice(found.index, found.index + found.count).join(' ');
        await askOnce(folder, askedMoveClangdKey,
            `Jolt's compilation database is now in ${arg.slice(CLANGD_DIR.length + 1)}. Should clangd use it there? Yes replaces ${old} with ${arg} in clangd.arguments in this folder's settings.`,
            async () => {
                const next = [...args];
                next.splice(found.index, found.count, arg);
                await config.update(CLANGD_SETTING, next, vscode.ConfigurationTarget.WorkspaceFolder);
            });
    }

    // One jolt generate compdb for folder (rule 1): the last request built in it, or
    // none, with -o jolt.compdb.path, whose directory is created first. A
    // jolt.compdb.path that isn't used fails without running it (rule 9).
    async function generate(folder, key, s) {
        const request = state.get(lastBuildKey(folder));
        const db = databaseOf(folder);
        const args = ['generate', 'compdb', '-o', db.rel, ...(request ? [request] : [])];
        generating++;
        showStatus();
        output.clear();
        let ok = false;
        if (db.error) {
            output.appendLine(db.error);
        } else {
            output.appendLine(`jolt ${args.join(' ')} (in ${folder.uri.fsPath})`);
            try {
                mkdir(path.dirname(databaseFile(folder.uri.fsPath, db.rel)));
                ok = (await run(program(), args, folder.uri.fsPath, (text) => output.append(text))).ok;
            } catch (e) {
                output.appendLine(String(e && e.message ? e.message : e));
            }
        }
        generating--;
        s.failed = !ok;
        if (ok) {
            await state.update(generatedForKey(key), request || '');
            if (rootOf(folder)) {
                question = question.then(() => offerCpptools(folder, db.rel)).then(() => offerClangd(folder, db.rel));
            }
        }
        showStatus();
    }

    // Rule 4: one generation per workspace at a time; triggers meanwhile
    // start one more after it.
    function start(folder) {
        const key = keyOf(folder);
        const s = slot(key);
        if (s.running) {
            s.pending = folder;
            return s.running;
        }
        s.running = (async () => {
            let next = folder;
            while (next) {
                s.pending = undefined;
                await generate(next, key, s);
                next = s.pending;
            }
            s.running = undefined;
        })();
        return s.running;
    }

    // Rule 3: an automatic trigger, 2 seconds after the last one.
    function trigger(folder) {
        if (!auto(folder) || !rootOf(folder)) return;
        const s = slot(keyOf(folder));
        if (s.timer) timers.clearTimeout(s.timer);
        s.timer = timers.setTimeout(() => {
            s.timer = undefined;
            start(folder);
        }, delay);
    }

    // Rule 2: the command, for each folder, whatever jolt.compdb.auto says.
    function generateAll() {
        return Promise.all(folders().map((folder) => {
            const s = slot(keyOf(folder));
            if (s.timer) {
                timers.clearTimeout(s.timer);
                s.timer = undefined;
            }
            return start(folder);
        }));
    }

    // A build task of IDE-003: its folder and request.
    function buildOf(task) {
        const def = task && task.definition;
        if (!def || def.type !== TYPE || typeof def.request !== 'string' || def.request === '') return undefined;
        const folder = task.scope && task.scope.uri ? task.scope : folders()[0];
        return folder ? { folder, request: def.request } : undefined;
    }

    function watch(folder) {
        const w = vscode.workspace.createFileSystemWatcher(new vscode.RelativePattern(folder, '**/*'), false, true, false);
        const changed = (uri) => {
            if (path.basename(uri.fsPath) === 'jolt.workspace') roots.delete(folder.uri.toString());
            const root = rootOf(folder);
            const db = databaseOf(folder);
            if (root && watched(uri.fsPath, root, db.rel ? databaseFile(folder.uri.fsPath, db.rel) : null)) trigger(folder);
        };
        w.onDidCreate(changed);
        w.onDidDelete(changed);
        watchers.set(folder.uri.toString(), w);
    }

    function opened(folder) {
        watch(folder);
        const db = databaseOf(folder);
        if (rootOf(folder) && (db.error || !isFile(databaseFile(folder.uri.fsPath, db.rel)))) trigger(folder);
    }

    function closed(folder) {
        const k = folder.uri.toString();
        const w = watchers.get(k);
        if (w) w.dispose();
        watchers.delete(k);
        roots.delete(k);
    }

    // Wires the triggers; returns the disposables.
    function register() {
        output = vscode.window.createOutputChannel('Jolt: Compilation Database');
        item = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Left);
        item.command = SHOW_OUTPUT;
        const subs = [
            output,
            item,
            vscode.commands.registerCommand(GENERATE, generateAll),
            vscode.commands.registerCommand(SHOW_OUTPUT, () => output.show(true)),
            vscode.workspace.onDidSaveTextDocument((doc) => {
                if (doc.uri.scheme !== 'file' || !isRecipe(doc.uri.fsPath)) return;
                const folder = vscode.workspace.getWorkspaceFolder(doc.uri);
                if (folder) trigger(folder);
            }),
            vscode.tasks.onDidStartTask((e) => {
                const b = buildOf(e.execution.task);
                if (b) state.update(lastBuildKey(b.folder), b.request);
            }),
            vscode.tasks.onDidEndTask((e) => {
                const b = buildOf(e.execution.task);
                if (b && b.request !== state.get(generatedForKey(keyOf(b.folder)))) trigger(b.folder);
            }),
            vscode.workspace.onDidChangeWorkspaceFolders((e) => {
                for (const f of e.removed) closed(f);
                for (const f of e.added) opened(f);
            }),
            { dispose: () => { for (const w of watchers.values()) w.dispose(); watchers.clear(); } },
        ];
        for (const f of folders()) opened(f);
        return subs;
    }

    return {
        register,
        generateAll,
        // For the tests: resolves when no generation runs and the questions
        // of rules 6, 7 and 10 are answered.
        async idle() {
            for (;;) {
                const running = [...slots.values()].map((s) => s.running).filter(Boolean);
                if (running.length === 0) break;
                await Promise.all(running);
            }
            await question;
        },
    };
}

module.exports = {
    createCompdb, findRoot, watched, isRecipe, databasePath, databaseSetting, clangdArgument,
    DATABASE, DEFAULT_PATH, DELAY, GENERATE, SHOW_OUTPUT, CPPTOOLS, CLANGD,
};
