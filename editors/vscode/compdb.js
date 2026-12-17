// Keeps the compilation database current (IDE-004): runs jolt compdb
// (IDE-002) for the last build request of IDE-003's build tasks, on the
// command Jolt: Generate Compilation Database and, with jolt.compdb.auto,
// when a folder without a database opens, a recipe is saved, a build of
// another request ends or a file is created, deleted or renamed. One
// jolt compdb per Jolt workspace at a time, a status bar item and an output
// channel, and the one-time question whether C/C++ should use the database.
// The vscode API, the way jolt is run, the file system and the timers are
// passed in, so that the tests can drive this module.
'use strict';

const path = require('path');

const TYPE = 'jolt';
const DATABASE = 'compile_commands.json';
const DELAY = 2000;  // rule 3: triggers within 2 seconds start one generation
const CPPTOOLS = 'ms-vscode.cpptools';
const CPP_SETTING = 'default.compileCommands';
const GENERATE = 'jolt.compdb.generate';
const SHOW_OUTPUT = 'jolt.compdb.showOutput';
const RECIPE_NAMES = new Set(['jolt.workspace', 'jolt.build']);
const RECIPE_EXTENSIONS = new Set(['.rules', '.classes']);

// VS Code's storage for the workspace (rules 1 and 6), never the workspace.
const lastBuildKey = (folder) => `jolt.compdb.lastBuild:${folder.uri.toString()}`;
const generatedForKey = (root) => `jolt.compdb.generatedFor:${root}`;
const askedKey = (folder) => `jolt.compdb.askedCpptools:${folder.uri.toString()}`;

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

// Whether a file created, deleted or renamed below root regenerates the
// database (rule 3): not under .jolt or .git, and not the database itself,
// nor the file jolt compdb writes beside it and renames over it.
function watched(file, root) {
    const parts = path.relative(root, file).split(path.sep);
    if (parts.some((p) => p === '.jolt' || p === '.git')) return false;
    if (parts.length === 1) {
        const name = parts[0];
        if (name === DATABASE) return false;
        if (name.startsWith(`${DATABASE}.`) && name.endsWith('.tmp')) return false;
    }
    return true;
}

// The value of C_Cpp.default.compileCommands for the database at root, as
// seen from the folder (rule 6).
function databaseSetting(folderPath, root) {
    const rel = path.relative(folderPath, path.join(root, DATABASE)).split(path.sep).join('/');
    return `\${workspaceFolder}/${rel}`;
}

// deps: { vscode, program() -> the jolt to run, run(program, args, cwd,
// onOutput) -> Promise<{ ok }>, state: a Memento (VS Code's workspace
// storage), isFile(path) -> bool, timers: { setTimeout, clearTimeout },
// delay: ms (DELAY) }.
function createCompdb(deps) {
    const { vscode, program, run, state, isFile } = deps;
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

    // Rule 5: running, failed or nothing to show.
    function showStatus() {
        if (!item) return;
        const failed = [...slots.values()].some((s) => s.failed);
        if (generating > 0) {
            item.text = '$(sync~spin) Compilation database';
            item.tooltip = 'Jolt: generating compile_commands.json with jolt compdb';
            item.show();
        } else if (failed) {
            item.text = '$(error) Compilation database failed';
            item.tooltip = 'Jolt: jolt compdb failed; the earlier compile_commands.json is still used. Click for its output.';
            item.show();
        } else {
            item.hide();
        }
    }

    // Rule 6: asks once, after a successful generation, whether C/C++ should
    // use the database.
    async function offerCpptools(folder, root) {
        if (state.get(askedKey(folder), false)) return;
        if (!vscode.extensions.getExtension(CPPTOOLS)) return;
        const config = vscode.workspace.getConfiguration('C_Cpp', folder.uri);
        const set = config.inspect(CPP_SETTING);
        if (set && (set.globalValue !== undefined || set.workspaceValue !== undefined || set.workspaceFolderValue !== undefined)) return;
        await state.update(askedKey(folder), true);
        const value = databaseSetting(folder.uri.fsPath, root);
        const answer = await vscode.window.showInformationMessage(
            `Should C/C++ use Jolt's compilation database? Yes sets C_Cpp.default.compileCommands to ${value} in this folder's settings.`,
            'Yes', 'No');
        if (answer === 'Yes') {
            await config.update(CPP_SETTING, value, vscode.ConfigurationTarget.WorkspaceFolder);
        }
    }

    // One jolt compdb for folder (rule 1): the last request built in it, or
    // none; never -o.
    async function generate(folder, key, s) {
        const request = state.get(lastBuildKey(folder));
        const args = request ? ['compdb', request] : ['compdb'];
        generating++;
        showStatus();
        output.clear();
        output.appendLine(`jolt ${args.join(' ')} (in ${folder.uri.fsPath})`);
        let ok = false;
        try {
            ok = (await run(program(), args, folder.uri.fsPath, (text) => output.append(text))).ok;
        } catch (e) {
            output.appendLine(String(e && e.message ? e.message : e));
        }
        generating--;
        s.failed = !ok;
        if (ok) {
            await state.update(generatedForKey(key), request || '');
            const root = rootOf(folder);
            if (root) question = question.then(() => offerCpptools(folder, root));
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
            if (root && watched(uri.fsPath, root)) trigger(folder);
        };
        w.onDidCreate(changed);
        w.onDidDelete(changed);
        watchers.set(folder.uri.toString(), w);
    }

    function opened(folder) {
        watch(folder);
        const root = rootOf(folder);
        if (root && !isFile(path.join(root, DATABASE))) trigger(folder);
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
        // For the tests: resolves when no generation runs and the question
        // of rule 6 is answered.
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

module.exports = { createCompdb, findRoot, watched, isRecipe, databaseSetting, DATABASE, DELAY, GENERATE, SHOW_OUTPUT, CPPTOOLS };
