// End-to-end tests of IDE-003's scenarios: the extension's task provider
// and request input against a real jolt in a real workspace. VS Code itself
// is the stand-in of fake-vscode.js. The jolt is $JOLT_TEST_JOLT; the tests
// skip without it. S07 builds with gcc, so it skips unless gcc is on PATH
// (run inside nix-shell).
'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { execFile, execFileSync } = require('node:child_process');
const { createTasks, BUILD_REQUEST } = require('../tasks');
const { fakeVscode, Memento } = require('./fake-vscode');
const pkg = require('../package.json');

const jolt = process.env.JOLT_TEST_JOLT;
const skip = jolt ? false : 'JOLT_TEST_JOLT names no jolt';

function hasGcc() {
    try {
        execFileSync('gcc', ['--version'], { stdio: 'ignore' });
        return true;
    } catch {
        return false;
    }
}

// extension.js's run.
function run(program, args, cwd) {
    return new Promise((resolve) => {
        execFile(program, args, { cwd, timeout: 600000, maxBuffer: 64 * 1024 * 1024 }, (err, stdout, stderr) => {
            resolve({ ok: !err, stdout: stdout || '', stderr: stderr || '', spawnFailed: !!err && typeof err.code === 'string' });
        });
    });
}

// The Background: tasks app and lib, lib with debug: bool = false, the
// configuration linux-amd64-gcc.
function workspace() {
    const ws = fs.realpathSync(fs.mkdtempSync(path.join(os.tmpdir(), 'jolt-ide003-')));
    const write = (rel, text) => {
        fs.mkdirSync(path.dirname(path.join(ws, rel)), { recursive: true });
        fs.writeFileSync(path.join(ws, rel), text);
    };
    write('jolt.workspace', 'workspace {\n  default_config = linux-amd64-gcc\n}\n\n' +
        'config linux-amd64-gcc {\n  os        = "linux"\n  arch      = "amd64"\n  toolchain = "gcc"\n}\n');
    write('lib/jolt.build', 'task lib {\n  use rule.cxx.executable\n  param debug: bool = false\n  cxx.sources = ["a.cpp"]\n}\n');
    write('lib/a.cpp', 'int main() {\n  return 0;\n}\n');
    write('app/jolt.build', 'task app {\n  use rule.cxx.executable\n  cxx.sources = ["main.cpp"]\n}\n');
    write('app/main.cpp', 'int main() { return 0; }\n');
    const fake = fakeVscode([ws]);
    const tasks = createTasks({ vscode: fake.vscode, program: () => jolt, run, state: new Memento() });
    return { ws, write, tasks, ...fake, cleanup: () => fs.rmSync(ws, { recursive: true, force: true }) };
}

const names = (ts) => ts.map((t) => t.name);

test('IDE003_S01 Run Build Task offers the workspace\'s tasks', { skip }, async (t) => {
    const w = workspace();
    t.after(w.cleanup);
    const ts = await w.tasks.provideTasks();
    assert.deepEqual(names(ts), [BUILD_REQUEST, 'app', 'lib']);
    assert.ok(ts.every((x) => x.definition.type === 'jolt' && x.group === 'build'));
});

test('IDE003_S02 a new task is offered without reloading', { skip }, async (t) => {
    const w = workspace();
    t.after(w.cleanup);
    await w.tasks.provideTasks();
    w.write('tool/jolt.build', 'task tool {\n  use rule.cxx.executable\n  cxx.sources = ["t.cpp"]\n}\n');
    assert.ok(names(await w.tasks.provideTasks()).includes('tool'));
});

test('IDE003_S03 picking a task builds it in the workspace folder', { skip }, async (t) => {
    const w = workspace();
    t.after(w.cleanup);
    const lib = (await w.tasks.provideTasks()).find((x) => x.name === 'lib');
    assert.equal(lib.execution.process, jolt);
    assert.deepEqual(lib.execution.args, ['build', 'lib']);
    assert.equal(lib.execution.options.cwd, w.ws);
});

test('IDE003_S04 Build request completes parameters and configurations', { skip }, async (t) => {
    const w = workspace();
    t.after(w.cleanup);
    const folder = (await w.tasks.provideTasks())[0].scope;
    const asked = w.tasks.askRequest(folder);
    const qp = w.quickPicks[0];
    qp.type('lib:');
    await qp.idle();
    const debug = qp.items.find((i) => i.label === 'lib:debug=');
    assert.ok(debug, JSON.stringify(qp.items));
    assert.equal(debug.description, 'bool = false');
    qp.choose('lib:debug=');
    await qp.idle();
    qp.type('lib:debug=true@');
    await qp.idle();
    assert.ok(qp.items.some((i) => i.label === 'lib:debug=true@linux-amd64-gcc'), JSON.stringify(qp.items));
    qp.hide();
    assert.equal(await asked, undefined);
});

test('IDE003_S05 a typed request is built and offered again', { skip }, async (t) => {
    const w = workspace();
    t.after(w.cleanup);
    const prompt = (await w.tasks.provideTasks())[0];
    const pty = await prompt.execution.callback();
    const opened = pty.open();
    const qp = w.quickPicks[0];
    qp.type('lib:debug=true@linux-amd64-gcc');
    await qp.idle();
    qp.choose('lib:debug=true@linux-amd64-gcc');
    await opened;
    assert.deepEqual(w.executed[0].execution.args, ['build', 'lib:debug=true@linux-amd64-gcc']);
    assert.equal(names(await w.tasks.provideTasks())[0], 'lib:debug=true@linux-amd64-gcc');
});

test('IDE003_S06 a request from tasks.json is built', { skip }, async (t) => {
    const w = workspace();
    t.after(w.cleanup);
    const folder = w.vscode.workspace.workspaceFolders[0];
    const task = w.tasks.resolveTask(new w.vscode.Task({ type: 'jolt', request: 'lib@linux-amd64-gcc' }, folder, 'lib', 'jolt'));
    assert.deepEqual(task.execution.args, ['build', 'lib@linux-amd64-gcc']);
    assert.equal(task.execution.options.cwd, w.ws);
});

test('IDE003_S07 a compiler error appears in the Problems panel', { skip: skip || (hasGcc() ? false : 'no gcc on PATH') }, async (t) => {
    const w = workspace();
    t.after(w.cleanup);
    w.write('lib/a.cpp', 'int main() {\n  int x = 1;\n    y = x;\n  return 0;\n}\n');
    const lib = (await w.tasks.provideTasks()).find((x) => x.name === 'lib');
    const r = await run(lib.execution.process, lib.execution.args, lib.execution.options.cwd);
    assert.equal(r.ok, false);
    const m = pkg.contributes.problemMatchers.find((p) => p.name === 'jolt');
    const re = new RegExp(m.pattern.regexp);
    const hits = (r.stdout + r.stderr).split('\n').map((l) => re.exec(l)).filter(Boolean);
    assert.ok(hits.length > 0, r.stdout + r.stderr);
    const e = hits[0];
    const file = path.isAbsolute(e[m.pattern.file]) ? e[m.pattern.file] : path.join(w.ws, e[m.pattern.file]);
    assert.equal(file, path.join(w.ws, 'lib/a.cpp'));
    assert.equal(e[m.pattern.line], '3');
    assert.equal(e[m.pattern.column], '5');
    assert.equal(e[m.pattern.severity], 'error');
});

test('IDE003_S08 a recipe error offers no task names and no message', { skip }, async (t) => {
    const w = workspace();
    t.after(w.cleanup);
    w.write('lib/jolt.build', 'task lib {\n  param = = =\n}\n');
    assert.deepEqual(names(await w.tasks.provideTasks()), [BUILD_REQUEST]);
});
