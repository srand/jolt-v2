// A stand-in for the parts of the vscode API that tasks.js and compdb.js
// use, recording what the extension asks VS Code to do (IDE-003 and IDE-004
// tests).
'use strict';

class EventEmitter {
    constructor() {
        this.listeners = [];
        this.event = (l) => {
            this.listeners.push(l);
            return { dispose() {} };
        };
    }
    fire(v) {
        for (const l of this.listeners) l(v);
    }
}

class Task {
    constructor(definition, scope, name, source, execution, problemMatchers) {
        Object.assign(this, { definition, scope, name, source, execution, problemMatchers });
    }
}

class ProcessExecution {
    constructor(process, args, options) {
        Object.assign(this, { process, args, options });
    }
}

class CustomExecution {
    constructor(callback) {
        this.callback = callback;
    }
}

class QuickPick {
    constructor() {
        this.value = '';
        this.items = [];
        this.selectedItems = [];
        this.activeItems = [];
        this.busy = false;
        this.visible = false;
        this.changeValue = new EventEmitter();
        this.accept = new EventEmitter();
        this.hidden = new EventEmitter();
        this.onDidChangeValue = this.changeValue.event;
        this.onDidAccept = this.accept.event;
        this.onDidHide = this.hidden.event;
    }
    show() { this.visible = true; }
    hide() {
        if (!this.visible) return;
        this.visible = false;
        this.hidden.fire();
    }
    dispose() {}

    // What the user does.
    type(text) {
        this.value = text;
        this.changeValue.fire(text);
    }
    choose(label) {
        const item = this.items.find((i) => i.label === label);
        if (!item) throw new Error(`no item ${JSON.stringify(label)} in ${JSON.stringify(this.items.map((i) => i.label))}`);
        this.selectedItems = [item];
        this.accept.fire();
        this.selectedItems = [];
    }
    // Waits until the candidates for the current text have arrived.
    async idle() {
        const deadline = Date.now() + 30000;
        while (this.busy) {
            if (Date.now() > deadline) throw new Error('completion never finished');
            await new Promise((r) => setTimeout(r, 5));
        }
    }
}

class Memento {
    constructor() { this.values = new Map(); }
    get(key, def) { return this.values.has(key) ? this.values.get(key) : def; }
    async update(key, value) { this.values.set(key, value); }
}

class RelativePattern {
    constructor(base, pattern) {
        Object.assign(this, { base, pattern });
    }
}

// A file system watcher; create(path) and remove(path) are what VS Code's
// watcher reports.
class FileSystemWatcher {
    constructor(pattern, ignoreCreate, ignoreChange, ignoreDelete) {
        Object.assign(this, { pattern, ignoreCreate, ignoreChange, ignoreDelete });
        this.created = new EventEmitter();
        this.deleted = new EventEmitter();
        this.onDidCreate = this.created.event;
        this.onDidDelete = this.deleted.event;
        this.onDidChange = () => ({ dispose() {} });
        this.disposed = false;
    }
    dispose() { this.disposed = true; }
    create(p) { if (!this.ignoreCreate) this.created.fire(uri(p)); }
    remove(p) { if (!this.ignoreDelete) this.deleted.fire(uri(p)); }
    rename(from, to) {
        this.remove(from);
        this.create(to);
    }
}

class StatusBarItem {
    constructor(alignment) {
        Object.assign(this, { alignment, text: '', tooltip: '', command: undefined, visible: false });
    }
    show() { this.visible = true; }
    hide() { this.visible = false; }
    dispose() {}
}

class OutputChannel {
    constructor(name) {
        Object.assign(this, { name, text: '', shown: false });
    }
    append(t) { this.text += t; }
    appendLine(t) { this.text += `${t}\n`; }
    clear() { this.text = ''; }
    show() { this.shown = true; }
    dispose() {}
}

// Timers that run when the test advances the clock.
class FakeClock {
    constructor() {
        this.now = 0;
        this.timers = new Map();
        this.next = 1;
    }
    setTimeout(fn, ms) {
        const id = this.next++;
        this.timers.set(id, { at: this.now + ms, fn });
        return id;
    }
    clearTimeout(id) { this.timers.delete(id); }
    // Moves the clock ms on, running the timers due on the way.
    advance(ms) {
        const end = this.now + ms;
        for (;;) {
            const due = [...this.timers.entries()].filter(([, t]) => t.at <= end).sort((a, b) => a[1].at - b[1].at)[0];
            if (!due) break;
            this.timers.delete(due[0]);
            this.now = due[1].at;
            due[1].fn();
        }
        this.now = end;
    }
    get pending() { return this.timers.size; }
}

function uri(p) {
    return { fsPath: p, scheme: 'file', toString: () => `file://${p}` };
}

// Settings by scope: user, workspace, and per folder path.
class Settings {
    constructor() {
        this.user = new Map();
        this.workspace = new Map();
        this.folder = new Map();  // "<folder path>\0<key>" -> value
        this.writes = [];
    }
    configuration(section, scope) {
        const full = (key) => `${section}.${key}`;
        const folderPath = scope && scope.fsPath;
        const at = (key) => `${folderPath}\0${full(key)}`;
        const self = this;
        return {
            get(key, def) {
                if (folderPath !== undefined && self.folder.has(at(key))) return self.folder.get(at(key));
                if (self.workspace.has(full(key))) return self.workspace.get(full(key));
                if (self.user.has(full(key))) return self.user.get(full(key));
                return def;
            },
            inspect(key) {
                return {
                    key: full(key),
                    globalValue: self.user.get(full(key)),
                    workspaceValue: self.workspace.get(full(key)),
                    workspaceFolderValue: folderPath !== undefined ? self.folder.get(at(key)) : undefined,
                };
            },
            async update(key, value, target) {
                self.writes.push({ key: full(key), value, target, folder: folderPath });
                if (target === 3) self.folder.set(at(key), value);
                else if (target === 2) self.workspace.set(full(key), value);
                else self.user.set(full(key), value);
            },
        };
    }
}

function fakeVscode(folderPaths) {
    const executed = [];
    const quickPicks = [];
    const watchers = [];
    const statusBarItems = [];
    const outputChannels = [];
    const messages = [];      // { kind, text, items }
    const answers = [];       // what the user answers to the next questions
    const commands = new Map();
    const extensions = new Set();
    const settings = new Settings();
    const saved = new EventEmitter();
    const foldersChanged = new EventEmitter();
    const taskStarted = new EventEmitter();
    const taskEnded = new EventEmitter();
    const message = (kind) => async (text, ...items) => {
        messages.push({ kind, text, items });
        return kind === 'information' ? answers.shift() : undefined;
    };
    const vscode = {
        EventEmitter,
        Task,
        ProcessExecution,
        CustomExecution,
        TaskGroup: { Build: 'build' },
        TaskRevealKind: { Never: 'never' },
        RelativePattern,
        StatusBarAlignment: { Left: 1, Right: 2 },
        ConfigurationTarget: { Global: 1, Workspace: 2, WorkspaceFolder: 3 },
        workspace: {
            workspaceFolders: folderPaths.map((p, index) => ({
                index,
                name: p.split('/').pop(),
                uri: uri(p),
            })),
            getWorkspaceFolder(u) {
                return vscode.workspace.workspaceFolders.find((f) => u.fsPath === f.uri.fsPath || u.fsPath.startsWith(`${f.uri.fsPath}/`));
            },
            getConfiguration: (section, scope) => settings.configuration(section, scope),
            createFileSystemWatcher(pattern, ignoreCreate, ignoreChange, ignoreDelete) {
                const w = new FileSystemWatcher(pattern, ignoreCreate, ignoreChange, ignoreDelete);
                watchers.push(w);
                return w;
            },
            onDidSaveTextDocument: saved.event,
            onDidChangeWorkspaceFolders: foldersChanged.event,
        },
        window: {
            createQuickPick() {
                const qp = new QuickPick();
                quickPicks.push(qp);
                return qp;
            },
            createStatusBarItem(alignment) {
                const item = new StatusBarItem(alignment);
                statusBarItems.push(item);
                return item;
            },
            createOutputChannel(name) {
                const c = new OutputChannel(name);
                outputChannels.push(c);
                return c;
            },
            showInformationMessage: message('information'),
            showWarningMessage: message('warning'),
            showErrorMessage: message('error'),
        },
        commands: {
            registerCommand(id, fn) {
                commands.set(id, fn);
                return { dispose: () => commands.delete(id) };
            },
            executeCommand(id, ...args) {
                return commands.get(id)(...args);
            },
        },
        extensions: {
            getExtension: (id) => (extensions.has(id) ? { id } : undefined),
        },
        tasks: {
            async executeTask(task) {
                executed.push(task);
            },
            onDidStartTask: taskStarted.event,
            onDidEndTask: taskEnded.event,
        },
    };
    // What the user and VS Code do.
    const user = {
        save: (p) => saved.fire({ uri: uri(p) }),
        startTask: (task) => taskStarted.fire({ execution: { task } }),
        endTask: (task) => taskEnded.fire({ execution: { task } }),
        addFolder(p) {
            const f = { index: vscode.workspace.workspaceFolders.length, name: p.split('/').pop(), uri: uri(p) };
            vscode.workspace.workspaceFolders.push(f);
            foldersChanged.fire({ added: [f], removed: [] });
            return f;
        },
    };
    return {
        vscode, executed, quickPicks, watchers, statusBarItems, outputChannels, messages, answers,
        commands, extensions, settings, user, Memento,
    };
}

module.exports = { fakeVscode, Memento, FakeClock, uri };
