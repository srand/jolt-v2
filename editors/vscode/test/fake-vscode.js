// A stand-in for the parts of the vscode API that tasks.js uses, recording
// what the extension asks VS Code to do (IDE-003 tests).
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

function fakeVscode(folderPaths) {
    const executed = [];
    const quickPicks = [];
    const vscode = {
        EventEmitter,
        Task,
        ProcessExecution,
        CustomExecution,
        TaskGroup: { Build: 'build' },
        TaskRevealKind: { Never: 'never' },
        workspace: {
            workspaceFolders: folderPaths.map((p, index) => ({
                index,
                name: p.split('/').pop(),
                uri: { fsPath: p, toString: () => `file://${p}` },
            })),
        },
        window: {
            createQuickPick() {
                const qp = new QuickPick();
                quickPicks.push(qp);
                return qp;
            },
        },
        tasks: {
            async executeTask(task) {
                executed.push(task);
            },
        },
    };
    return { vscode, executed, quickPicks, Memento };
}

module.exports = { fakeVscode, Memento };
