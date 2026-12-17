// Unit tests of the build tasks (IDE-003), with jolt replaced by canned
// output. node --test test/
'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const { createTasks, parseComplete, parseList, record, BUILD_REQUEST, MAX_RECENT } = require('../tasks');
const { fakeVscode, Memento } = require('./fake-vscode');
const pkg = require('../package.json');

// A jolt that prints out[args.join(' ')], or fails.
function cannedRun(out, calls = []) {
    return async (program, args, cwd) => {
        calls.push({ program, args, cwd });
        const key = args.join(' ');
        if (key in out) return { ok: true, stdout: out[key], spawnFailed: false };
        return { ok: false, stdout: '', spawnFailed: false };
    };
}

function setup(out, folders = ['/ws']) {
    const fake = fakeVscode(folders);
    const calls = [];
    const state = new Memento();
    const tasks = createTasks({ vscode: fake.vscode, program: () => '/opt/jolt', run: cannedRun(out, calls), state });
    return { ...fake, calls, state, tasks };
}

const names = (ts) => ts.map((t) => t.name);

test('IDE003 parseComplete reads candidates, descriptions and drops the directive', () => {
    assert.deepEqual(parseComplete('lib:debug=\tbool = false\nlib:opt=\n:6\n'), [
        { candidate: 'lib:debug=', description: 'bool = false' },
        { candidate: 'lib:opt=', description: '' },
    ]);
    assert.deepEqual(parseComplete(':4\n'), []);
    assert.deepEqual(parseComplete(''), []);
});

test('IDE003 parseList reads one task name per line', () => {
    assert.deepEqual(parseList('app\nlib\n'), ['app', 'lib']);
});

test('IDE003 record keeps the most recent first, once, at most 10', () => {
    let r = [];
    for (let i = 0; i < 12; i++) r = record(r, `t${i}`);
    assert.equal(r.length, MAX_RECENT);
    assert.equal(r[0], 't11');
    r = record(r, 't5');
    assert.deepEqual(r.slice(0, 2), ['t5', 't11']);
    assert.equal(r.filter((x) => x === 't5').length, 1);
});

test('IDE003_S01 tasks per name, Build request…, all in the build group', async () => {
    const { tasks, calls } = setup({ list: 'app\nlib\n' });
    const ts = await tasks.provideTasks();
    assert.deepEqual(names(ts), [BUILD_REQUEST, 'app', 'lib']);
    for (const t of ts) {
        assert.equal(t.group, 'build');
        assert.equal(t.definition.type, 'jolt');
    }
    assert.deepEqual(calls[0], { program: '/opt/jolt', args: ['list'], cwd: '/ws' });
});

test('IDE003_S02 the list is asked anew each time', async () => {
    const out = { list: 'app\n' };
    const { tasks } = setup(out);
    assert.deepEqual(names(await tasks.provideTasks()), [BUILD_REQUEST, 'app']);
    out.list = 'app\ntool\n';
    assert.deepEqual(names(await tasks.provideTasks()), [BUILD_REQUEST, 'app', 'tool']);
});

test('IDE003_S03 a task runs jolt build <name> in the folder without a shell', async () => {
    const { tasks } = setup({ list: 'lib\n' });
    const lib = (await tasks.provideTasks()).find((t) => t.name === 'lib');
    assert.equal(lib.execution.constructor.name, 'ProcessExecution');
    assert.equal(lib.execution.process, '/opt/jolt');
    assert.deepEqual(lib.execution.args, ['build', 'lib']);
    assert.equal(lib.execution.options.cwd, '/ws');
    assert.deepEqual(lib.problemMatchers, ['$jolt']);
});

test('IDE003_S04 the input offers jolt\'s candidates in order and fills in a chosen one', async () => {
    const { tasks, quickPicks, calls } = setup({
        'list': 'lib\n',
        '__complete build lib:': 'lib:debug=\tbool = false\n:6\n',
        '__complete build lib:debug=': 'lib:debug=true\nlib:debug=false\n:38\n',
    });
    const asked = tasks.askRequest((await tasks.provideTasks())[0].scope);
    const qp = quickPicks[0];
    qp.type('lib:');
    await qp.idle();
    assert.deepEqual(qp.items.map((i) => [i.label, i.description]),
        [['lib:', 'build this request'], ['lib:debug=', 'bool = false']]);
    qp.choose('lib:debug=');
    assert.equal(qp.value, 'lib:debug=');
    assert.ok(qp.visible);
    await qp.idle();
    assert.deepEqual(qp.items.map((i) => i.label), ['lib:debug=', 'lib:debug=true', 'lib:debug=false']);
    assert.ok(qp.items.every((i) => i.alwaysShow));
    assert.equal(qp.sortByLabel, false);
    assert.ok(calls.some((c) => c.args.join(' ') === '__complete build lib:' && c.cwd === '/ws'));
    qp.hide();
    assert.equal(await asked, undefined);
});

test('IDE003_S05 the typed request is built and offered first next time', async () => {
    const { tasks, quickPicks, executed } = setup({ list: 'app\nlib\n' });
    const folder = (await tasks.provideTasks())[0].scope;
    const asked = tasks.askRequest(folder);
    const qp = quickPicks[0];
    qp.type("lib:debug=true@linux-amd64-gcc");
    await qp.idle();
    qp.choose("lib:debug=true@linux-amd64-gcc");
    const request = await asked;
    assert.equal(request, 'lib:debug=true@linux-amd64-gcc');
    assert.ok(!qp.visible);
    await tasks.buildRequest(folder, request);
    assert.deepEqual(executed[0].execution.args, ['build', 'lib:debug=true@linux-amd64-gcc']);
    assert.deepEqual(names(await tasks.provideTasks()),
        ['lib:debug=true@linux-amd64-gcc', BUILD_REQUEST, 'app', 'lib']);
});

test('IDE003_S05 Build request… prompts, builds and closes its terminal', async () => {
    const { tasks, quickPicks, executed } = setup({ list: 'lib\n' });
    const prompt = (await tasks.provideTasks())[0];
    assert.equal(prompt.name, BUILD_REQUEST);
    const pty = await prompt.execution.callback();
    let closed;
    pty.onDidClose((code) => { closed = code; });
    const opened = pty.open();
    const qp = quickPicks[0];
    qp.type("lib:name='a b'");
    await qp.idle();
    qp.choose("lib:name='a b'");
    await opened;
    assert.equal(closed, 0);
    assert.deepEqual(executed[0].execution.args, ['build', "lib:name='a b'"]);
});

test('IDE003 a request built again moves first; bare task names are not repeated', async () => {
    const { tasks } = setup({ list: 'app\nlib\n' });
    const folder = (await tasks.provideTasks())[0].scope;
    await tasks.buildRequest(folder, 'lib@a');
    await tasks.buildRequest(folder, 'lib');
    await tasks.buildRequest(folder, 'app@b');
    await tasks.buildRequest(folder, 'lib@a');
    assert.deepEqual(names(await tasks.provideTasks()), ['lib@a', 'app@b', BUILD_REQUEST, 'app', 'lib']);
});

test('IDE003 closing the input or choosing empty text builds nothing', async () => {
    const { tasks, quickPicks } = setup({ list: 'lib\n', '__complete build ': 'lib\n:6\n' });
    const asked = tasks.askRequest((await tasks.provideTasks())[0].scope);
    const qp = quickPicks[0];
    await qp.idle();
    assert.deepEqual(qp.items.map((i) => i.label), ['lib']);
    qp.hide();
    assert.equal(await asked, undefined);
});

test('IDE003_S06 a tasks.json request resolves to jolt build <request>', async () => {
    const { tasks, vscode } = setup({ list: '' });
    const folder = vscode.workspace.workspaceFolders[0];
    const def = { type: 'jolt', request: 'lib@linux-amd64-gcc' };
    const t = tasks.resolveTask(new vscode.Task(def, folder, 'x', 'jolt'));
    assert.deepEqual(t.execution.args, ['build', 'lib@linux-amd64-gcc']);
    assert.equal(t.definition, def);
    assert.equal(tasks.resolveTask(new vscode.Task({ type: 'jolt' }, folder, 'x', 'jolt')), undefined);
    assert.equal(tasks.resolveTask(new vscode.Task({ type: 'shell' }, folder, 'x', 'jolt')), undefined);
});

test('IDE003_S07 the problem matcher matches gcc errors and warnings', () => {
    const m = pkg.contributes.problemMatchers.find((p) => p.name === 'jolt');
    const re = new RegExp(m.pattern.regexp);
    const err = re.exec('/home/u/ws/lib/a.cpp:3:12: error: ‘y’ was not declared in this scope');
    assert.deepEqual([err[m.pattern.file], err[m.pattern.line], err[m.pattern.column], err[m.pattern.severity], err[m.pattern.message]],
        ['/home/u/ws/lib/a.cpp', '3', '12', 'error', '‘y’ was not declared in this scope']);
    assert.equal(re.exec('lib/a.cpp:1:2: warning: unused [-Wunused]')[m.pattern.severity], 'warning');
    assert.equal(re.exec('a.cpp:1:2: fatal error: x.h: No such file or directory')[m.pattern.severity], 'error');
    assert.equal(re.exec('/home/u/ws/lib/a.cpp: In function ‘int main()’:'), null);
    assert.equal(re.exec('lib@host cxx.compile a.cpp.o: the command exited with code 1'), null);
    assert.deepEqual(m.fileLocation, ['autoDetect', '${workspaceFolder}']);
});

test('IDE003_S08 a failing jolt list offers Build request… and recorded requests only', async () => {
    const { tasks } = setup({});
    const folder = { uri: { fsPath: '/ws', toString: () => 'file:///ws' } };
    await tasks.buildRequest(folder, 'lib@x');
    assert.deepEqual(names(await tasks.provideTasks()), ['lib@x', BUILD_REQUEST]);
});

test('IDE003 no tasks when jolt can\'t run', async () => {
    const fake = fakeVscode(['/ws']);
    const tasks = createTasks({
        vscode: fake.vscode, program: () => 'jolt', state: new Memento(),
        run: async () => ({ ok: false, stdout: '', spawnFailed: true }),
    });
    assert.deepEqual(await tasks.provideTasks(), []);
});

test('IDE003 each workspace folder gets its own tasks and recorded requests', async () => {
    const { tasks } = setup({ list: 'lib\n' }, ['/a', '/b']);
    const ts = await tasks.provideTasks();
    assert.deepEqual(ts.map((t) => `${t.scope.uri.fsPath} ${t.name}`),
        [`/a ${BUILD_REQUEST}`, '/a lib', `/b ${BUILD_REQUEST}`, '/b lib']);
    await tasks.buildRequest(ts[0].scope, 'lib@x');
    const again = await tasks.provideTasks();
    assert.deepEqual(again.map((t) => `${t.scope.uri.fsPath} ${t.name}`),
        ['/a lib@x', `/a ${BUILD_REQUEST}`, '/a lib', `/b ${BUILD_REQUEST}`, '/b lib']);
});

test('IDE003 package.json declares the task type and activates in a Jolt workspace', () => {
    const def = pkg.contributes.taskDefinitions.find((d) => d.type === 'jolt');
    assert.ok(def.properties.request);
    assert.ok(pkg.activationEvents.includes('workspaceContains:jolt.workspace'));
});
