// Build tasks for Run Build Task (IDE-003): one task per name jolt list
// prints, "Build request…" with jolt's own completion of build requests
// (CLI-001), and the requests built through it. The vscode API and the way
// jolt is run are passed in, so that the tests can drive this module.
'use strict';

const TYPE = 'jolt';
const SOURCE = 'jolt';
const BUILD_REQUEST = 'Build request…';
const MAX_RECENT = 10;
const MATCHER = '$jolt';

// The candidates of jolt __complete build <word> (CLI-001, rule 4): one per
// line, optionally a tab and a description, then ':' and the directive.
function parseComplete(text) {
    const lines = text.split('\n');
    while (lines.length > 0 && lines[lines.length - 1] === '') lines.pop();
    if (lines.length > 0 && lines[lines.length - 1].startsWith(':')) lines.pop();
    return lines.filter((l) => l !== '').map((line) => {
        const tab = line.indexOf('\t');
        return tab < 0
            ? { candidate: line, description: '' }
            : { candidate: line.slice(0, tab), description: line.slice(tab + 1) };
    });
}

// The task names jolt list prints, one per line (ENGINE-011).
function parseList(text) {
    return text.split('\n').map((l) => l.trim()).filter((l) => l !== '');
}

// The recorded requests after building request: most recent first, each
// once, at most MAX_RECENT (rule 1).
function record(recent, request) {
    return [request, ...recent.filter((r) => r !== request)].slice(0, MAX_RECENT);
}

const recentKey = (folder) => `jolt.recentRequests:${folder.uri.toString()}`;

// deps: { vscode, program() -> the jolt to run, run(program, args, cwd) ->
// Promise<{ ok, stdout, spawnFailed }>, state: a Memento (VS Code's workspace storage) }.
function createTasks(deps) {
    const { vscode, program, run, state } = deps;

    const folders = () => vscode.workspace.workspaceFolders || [];
    const recentOf = (folder) => state.get(recentKey(folder), []);

    // jolt build <request> with the folder as working directory and the
    // request as one argument, no shell in between (rule 2).
    function buildTask(folder, request, definition) {
        const task = new vscode.Task(
            definition || { type: TYPE, request },
            folder,
            request,
            SOURCE,
            new vscode.ProcessExecution(program(), ['build', request], { cwd: folder.uri.fsPath }),
            [MATCHER]);
        task.group = vscode.TaskGroup.Build;
        return task;
    }

    // Build request…: asks for a request, then builds it as its own task.
    function requestTask(folder) {
        const task = new vscode.Task(
            { type: TYPE, prompt: true },
            folder,
            BUILD_REQUEST,
            SOURCE,
            new vscode.CustomExecution(async () => promptTerminal(folder)));
        task.group = vscode.TaskGroup.Build;
        task.presentationOptions = { reveal: vscode.TaskRevealKind.Never, close: true };
        return task;
    }

    // The pseudoterminal of Build request…: it opens the input, starts the
    // build of the chosen request, and closes.
    function promptTerminal(folder) {
        const close = new vscode.EventEmitter();
        const write = new vscode.EventEmitter();
        return {
            onDidWrite: write.event,
            onDidClose: close.event,
            open: async () => {
                const request = await askRequest(folder);
                if (request !== undefined) await buildRequest(folder, request);
                close.fire(0);
            },
            close: () => {},
        };
    }

    async function buildRequest(folder, request) {
        await state.update(recentKey(folder), record(recentOf(folder), request));
        await vscode.tasks.executeTask(buildTask(folder, request));
    }

    // The candidates jolt __complete build prints in the folder (rule 3);
    // none when it fails.
    async function complete(folder, text) {
        const r = await run(program(), ['__complete', 'build', text], folder.uri.fsPath);
        return r.ok ? parseComplete(r.stdout) : [];
    }

    // The input of rule 3. Resolves to the request to build, or undefined.
    function askRequest(folder) {
        return new Promise((resolve) => {
            const qp = vscode.window.createQuickPick();
            qp.title = 'jolt build';
            qp.placeholder = '<task>[:<param>=<value>,...][@<config>]';
            qp.matchOnDescription = false;
            qp.sortByLabel = false;  // jolt's order (CLI-001)
            let seq = 0;
            let done = false;
            const finish = (value) => {
                if (done) return;
                done = true;
                resolve(value);
            };
            const head = (text) => (text === '' ? [] : [{
                label: text, description: 'build this request', alwaysShow: true, request: true,
            }]);
            const update = async () => {
                const text = qp.value;
                const mine = ++seq;
                qp.items = head(text);
                qp.busy = true;
                const candidates = await complete(folder, text);
                if (mine !== seq || done) return;
                qp.busy = false;
                qp.items = head(text).concat(candidates
                    .filter((c) => c.candidate !== text)
                    .map((c) => ({ label: c.candidate, description: c.description, alwaysShow: true })));
            };
            qp.onDidChangeValue(() => { update(); });
            qp.onDidAccept(() => {
                const item = qp.selectedItems[0] || qp.activeItems[0];
                if (!item) return;
                if (item.request) {
                    finish(qp.value);
                    qp.hide();
                } else {
                    qp.value = item.label;
                    update();
                }
            });
            qp.onDidHide(() => {
                finish(undefined);
                qp.dispose();
            });
            qp.show();
            update();
        });
    }

    // The tasks of rule 1 for one folder; none when jolt can't run (rule 7).
    async function folderTasks(folder) {
        const listed = await run(program(), ['list'], folder.uri.fsPath);
        if (listed.spawnFailed) return [];
        const names = listed.ok ? parseList(listed.stdout) : [];
        const recent = recentOf(folder).filter((r) => !names.includes(r));
        return [
            ...recent.map((r) => buildTask(folder, r)),
            requestTask(folder),
            ...names.map((n) => buildTask(folder, n)),
        ];
    }

    return {
        async provideTasks() {
            const all = await Promise.all(folders().map(folderTasks));
            return all.flat();
        },
        // A tasks.json entry {"type": "jolt", "request": ...} (rule 5).
        resolveTask(task) {
            const def = task.definition;
            if (!def || def.type !== TYPE) return undefined;
            const folder = task.scope && task.scope.uri ? task.scope : folders()[0];
            if (!folder) return undefined;
            if (def.prompt) return requestTask(folder);
            if (typeof def.request !== 'string' || def.request === '') return undefined;
            return buildTask(folder, def.request, def);
        },
        // For the tests.
        askRequest,
        buildRequest,
    };
}

module.exports = { createTasks, parseComplete, parseList, record, TYPE, BUILD_REQUEST, MAX_RECENT };
