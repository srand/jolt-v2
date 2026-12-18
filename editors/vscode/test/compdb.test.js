// Unit tests of the compilation database's upkeep (IDE-004), with jolt
// compdb, the file system and the clock replaced. node --test test/
'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const { createCompdb, findRoot, watched, isRecipe, databasePath, databaseSetting, clangdArgument, GENERATE, SHOW_OUTPUT, CPPTOOLS, CLANGD } = require('../compdb');
const { fakeVscode, Memento, FakeClock } = require('./fake-vscode');
const pkg = require('../package.json');

// A jolt generate compdb that ends when the test says so: calls[i].finish(ok).
function controlledRun(calls) {
    return (program, args, cwd, onOutput) => new Promise((resolve) => {
        calls.push({
            program, args, cwd,
            finish(ok = true, text = '') {
                if (text) onOutput(text);
                resolve({ ok });
            },
        });
    });
}

// A jolt generate compdb that ends at once with exit code 0, or 1 when fail().
function immediateRun(calls, result = () => ({ ok: true, text: '' })) {
    return async (program, args, cwd, onOutput) => {
        calls.push({ program, args, cwd });
        const r = result(args);
        if (r.text) onOutput(r.text);
        return { ok: r.ok };
    };
}

// The database at the default jolt.compdb.path (IDE-004 rule 9).
const DB = '/ws/.jolt/compdb/compile_commands.json';
const O = '-o .jolt/compdb/compile_commands.json';

// The workspace /ws (a Jolt workspace root) open in VS Code; files: the
// files that exist.
function setup({ folders = ['/ws'], files = ['/ws/jolt.workspace', DB], run, state = new Memento(), settings = {} } = {}) {
    const fake = fakeVscode(folders);
    for (const [k, v] of Object.entries(settings)) fake.settings.user.set(k, v);
    const clock = new FakeClock();
    const calls = [];
    const mkdirs = [];
    const exists = new Set(files);
    const compdb = createCompdb({
        vscode: fake.vscode,
        program: () => '/opt/jolt',
        run: run ? run(calls) : immediateRun(calls),
        state,
        isFile: (p) => exists.has(p),
        mkdir: (d) => mkdirs.push(d),
        timers: clock,
    });
    const subs = compdb.register();
    const folder = fake.vscode.workspace.workspaceFolders[0];
    const settle = async () => {
        for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
        await compdb.idle();
    };
    const buildTask = (request, scope = folder) => new fake.vscode.Task({ type: 'jolt', request }, scope, request, 'jolt');
    return { ...fake, clock, calls, mkdirs, exists, compdb, subs, folder, state, settle, buildTask };
}

const argsOf = (calls) => calls.map((c) => c.args.join(' '));

test('IDE004 findRoot finds the nearest jolt.workspace at or above the folder', () => {
    const files = new Set(['/a/jolt.workspace', '/a/b/c/jolt.workspace']);
    const isFile = (p) => files.has(p);
    assert.equal(findRoot('/a', isFile), '/a');
    assert.equal(findRoot('/a/b', isFile), '/a');
    assert.equal(findRoot('/a/b/c/d', isFile), '/a/b/c');
    assert.equal(findRoot('/x', isFile), undefined);
});

test('IDE004 recipes are jolt.workspace, jolt.build, *.rules and *.classes', () => {
    for (const f of ['/ws/jolt.workspace', '/ws/app/jolt.build', '/ws/rules/x.rules', '/ws/rules/y.classes']) assert.ok(isRecipe(f), f);
    for (const f of ['/ws/app/main.cpp', '/ws/jolt.build.bak', '/ws/rules.txt']) assert.ok(!isRecipe(f), f);
});

test('IDE004 changes under .jolt and .git and of the database itself are not watched', () => {
    assert.ok(watched('/ws/app/util.cpp', '/ws', DB));
    assert.ok(watched('/ws/sub/compile_commands.json', '/ws', DB));
    assert.ok(watched('/ws/compile_commands.json', '/ws', DB), 'the root database is no longer the database');
    assert.ok(!watched('/ws/.jolt/out/x.o', '/ws', DB));
    assert.ok(!watched(DB, '/ws', DB));
    assert.ok(!watched('/ws/.git/index.lock', '/ws', DB));
    assert.ok(!watched('/ws/third_party/go++/.git', '/ws', DB));
    // The database elsewhere (rule 9), and the file jolt generate compdb renames over it.
    assert.ok(!watched('/ws/compile_commands.json', '/ws', '/ws/compile_commands.json'));
    assert.ok(!watched('/ws/compile_commands.json.1a2b3c.tmp', '/ws', '/ws/compile_commands.json'));
    assert.ok(!watched('/ws/build/cc.json', '/ws', '/ws/build/cc.json'));
    assert.ok(!watched('/ws/build/cc.json.1a2b3c.tmp', '/ws', '/ws/build/cc.json'));
    assert.ok(watched('/ws/build/other.json', '/ws', '/ws/build/cc.json'));
});

test('IDE004 the C/C++ setting names the database below ${workspaceFolder}', () => {
    assert.equal(databaseSetting('.jolt/compdb/compile_commands.json'), '${workspaceFolder}/.jolt/compdb/compile_commands.json');
    assert.equal(databaseSetting('compile_commands.json'), '${workspaceFolder}/compile_commands.json');
    assert.equal(clangdArgument('.jolt/compdb/compile_commands.json'), '--compile-commands-dir=${workspaceFolder}/.jolt/compdb');
});

test('IDE004 rule 9: jolt.compdb.path is relative to the folder, never absolute or outside it', () => {
    assert.deepEqual(databasePath('.jolt/compdb/compile_commands.json'), { rel: '.jolt/compdb/compile_commands.json' });
    assert.deepEqual(databasePath('compile_commands.json'), { rel: 'compile_commands.json' });
    assert.deepEqual(databasePath('./build/../cc/compile_commands.json'), { rel: 'cc/compile_commands.json' });
    for (const v of ['../compile_commands.json', '..', 'a/../../x.json', '/tmp/compile_commands.json', 'C:/x/compile_commands.json', '\\\\server\\x.json', '']) {
        const r = databasePath(v);
        assert.equal(r.rel, undefined, v);
        assert.ok(r.error.includes('jolt.compdb.path') && r.error.includes(JSON.stringify(v)), r.error);
    }
});

test('IDE004 package.json contributes the command and jolt.compdb.auto, true by default', () => {
    const cmd = pkg.contributes.commands.find((c) => c.command === GENERATE);
    assert.equal(`${cmd.category}: ${cmd.title}`, 'Jolt: Generate Compilation Database');
    const auto = pkg.contributes.configuration.properties['jolt.compdb.auto'];
    assert.equal(auto.type, 'boolean');
    assert.equal(auto.default, true);
    const p = pkg.contributes.configuration.properties['jolt.compdb.path'];
    assert.equal(p.type, 'string');
    assert.equal(p.default, '.jolt/compdb/compile_commands.json');
    assert.equal(p.scope, 'resource');
});

test('IDE004_S01 opening a folder without a database generates one under .jolt/compdb', async () => {
    const w = setup({ files: ['/ws/jolt.workspace'] });
    assert.equal(w.calls.length, 0);
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(w.mkdirs, ['/ws/.jolt/compdb']);
    assert.deepEqual(w.calls.map((c) => [c.program, c.args, c.cwd]), [['/opt/jolt', ['generate', 'compdb', '-o', '.jolt/compdb/compile_commands.json'], '/ws']]);
});

test('IDE004_S01 a compile_commands.json at the root is not the database: opening the folder generates one', async () => {
    const w = setup({ files: ['/ws/jolt.workspace', '/ws/compile_commands.json'] });
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(argsOf(w.calls), [`generate compdb ${O}`]);
});

test('IDE004 opening a folder that has a database generates nothing', async () => {
    const w = setup();
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 0);
});

test('IDE004 a folder added to the window without a database generates one', async () => {
    const w = setup({ files: ['/ws/jolt.workspace', DB, '/other/jolt.workspace'] });
    w.user.addFolder('/other');
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(w.calls.map((c) => c.cwd), ['/other']);
});

test('IDE004_S02 the database reflects the last built task', async () => {
    const w = setup();
    const t = w.buildTask('app@linux-amd64-gcc');
    w.user.startTask(t);
    w.user.endTask(t);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.calls[0].args.join(' '), `generate compdb ${O} app@linux-amd64-gcc`);
    assert.deepEqual(w.calls[0].args, ['generate', 'compdb', '-o', '.jolt/compdb/compile_commands.json', 'app@linux-amd64-gcc']);
    assert.equal(w.calls[0].cwd, '/ws');
});

test('IDE004 a request is passed as one argument, as written, always with -o jolt.compdb.path', async () => {
    const w = setup();
    w.user.startTask(w.buildTask("lib:name='a b'@x"));
    await w.vscode.commands.executeCommand(GENERATE);
    assert.deepEqual(w.calls[0].args, ['generate', 'compdb', '-o', '.jolt/compdb/compile_commands.json', "lib:name='a b'@x"]);
});

test('IDE004 rule 1: the directory of jolt.compdb.path is created first, below the folder', async () => {
    const w = setup({ folders: ['/ws/app'], settings: { 'jolt.compdb.path': 'build/db/compile_commands.json' } });
    await w.vscode.commands.executeCommand(GENERATE);
    assert.deepEqual(w.mkdirs, ['/ws/app/build/db']);
    assert.deepEqual(w.calls.map((c) => [c.args, c.cwd]), [[['generate', 'compdb', '-o', 'build/db/compile_commands.json'], '/ws/app']]);
});

test('IDE004 rule 1: a directory that can\'t be created fails the generation, as rule 5 shows it', async () => {
    const fake = fakeVscode(['/ws']);
    const calls = [];
    const compdb = createCompdb({
        vscode: fake.vscode, program: () => 'jolt', run: immediateRun(calls), state: new Memento(),
        isFile: (p) => p === '/ws/jolt.workspace', timers: new FakeClock(),
        mkdir: () => { throw new Error('EACCES: permission denied, mkdir \'/ws/.jolt\''); },
    });
    compdb.register();
    await fake.vscode.commands.executeCommand(GENERATE);
    await compdb.idle();
    assert.equal(calls.length, 0);
    assert.match(fake.statusBarItems[0].text, /failed/);
    assert.match(fake.outputChannels[0].text, /EACCES/);
    assert.deepEqual(fake.messages, []);
});

test('IDE004 the last built request survives reopening the folder', async () => {
    const state = new Memento();
    const first = setup({ state });
    first.user.startTask(first.buildTask('app'));
    const second = setup({ state });
    await second.vscode.commands.executeCommand(GENERATE);
    assert.deepEqual(second.calls[0].args, ['generate', 'compdb', '-o', '.jolt/compdb/compile_commands.json', 'app']);
});

test('IDE004 Build request… itself is not a build; the request it starts is', async () => {
    const w = setup();
    w.user.startTask(new w.vscode.Task({ type: 'jolt', prompt: true }, w.folder, 'Build request…', 'jolt'));
    w.user.startTask(new w.vscode.Task({ type: 'shell' }, w.folder, 'other', 'x'));
    await w.vscode.commands.executeCommand(GENERATE);
    assert.deepEqual(w.calls[0].args, ['generate', 'compdb', '-o', '.jolt/compdb/compile_commands.json']);
});

test('IDE004_S10 before any build, the database is the default task\'s', async () => {
    const w = setup();
    await w.vscode.commands.executeCommand(GENERATE);
    assert.deepEqual(w.calls.map((c) => [c.args, c.cwd]), [[['generate', 'compdb', '-o', '.jolt/compdb/compile_commands.json'], '/ws']]);
});

test('IDE004 the command generates for each folder', async () => {
    const w = setup({ folders: ['/a', '/b'], files: ['/a/jolt.workspace', '/a/.jolt/compdb/compile_commands.json', '/b/jolt.workspace', '/b/.jolt/compdb/compile_commands.json'] });
    await w.vscode.commands.executeCommand(GENERATE);
    assert.deepEqual(w.calls.map((c) => c.cwd), ['/a', '/b']);
});

test('IDE004_S03 saving a recipe twice within 1 second runs jolt generate compdb once, 2 seconds after the second save', async () => {
    const w = setup();
    w.user.save('/ws/app/jolt.build');
    w.clock.advance(800);
    w.user.save('/ws/app/jolt.build');
    w.clock.advance(1999);
    await w.settle();
    assert.equal(w.calls.length, 0);
    w.clock.advance(1);
    await w.settle();
    assert.deepEqual(argsOf(w.calls), [`generate compdb ${O}`]);
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 1);
});

test('IDE004 saving jolt.workspace, *.rules and *.classes regenerates; other files don\'t', async () => {
    for (const f of ['/ws/jolt.workspace', '/ws/rules/x.rules', '/ws/rules/y.classes']) {
        const w = setup();
        w.user.save(f);
        w.clock.advance(2000);
        await w.settle();
        assert.equal(w.calls.length, 1, f);
    }
    const w = setup();
    w.user.save('/ws/app/main.cpp');
    w.user.save('/elsewhere/jolt.build');
    w.clock.advance(2000);
    await w.settle();
    assert.equal(w.calls.length, 0);
});

test('IDE004_S04 building another task regenerates the database after the build, whatever its exit code', async () => {
    const w = setup();
    w.user.startTask(w.buildTask('app'));
    await w.vscode.commands.executeCommand(GENERATE);
    assert.deepEqual(argsOf(w.calls), [`generate compdb ${O} app`]);
    const t = w.buildTask('default');
    w.user.startTask(t);
    w.clock.advance(60000);  // the build runs
    await w.settle();
    assert.equal(w.calls.length, 1, 'jolt generate compdb ran while the build ran');
    w.user.endTask(t);       // the end event carries no exit code: any ends it
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(argsOf(w.calls), [`generate compdb ${O} app`, `generate compdb ${O} default`]);
    assert.equal(w.calls[1].cwd, '/ws');
});

test('IDE004_S11 building the same task again doesn\'t regenerate', async () => {
    const w = setup();
    w.user.startTask(w.buildTask('app'));
    await w.vscode.commands.executeCommand(GENERATE);
    const t = w.buildTask('app');
    w.user.startTask(t);
    w.user.endTask(t);
    w.clock.advance(10000);
    await w.settle();
    assert.deepEqual(argsOf(w.calls), [`generate compdb ${O} app`]);
});

test('IDE004 a failed generation doesn\'t count as generated for its request', async () => {
    const w = setup({ run: (calls) => immediateRun(calls, (args) => ({ ok: args.length === 3 })) });
    await w.vscode.commands.executeCommand(GENERATE);   // compdb, ok: generated for no request
    const t = w.buildTask('app');
    w.user.startTask(t);
    w.user.endTask(t);
    w.clock.advance(2000);
    await w.settle();                                   // compdb app, fails
    w.user.startTask(t);
    w.user.endTask(t);
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(argsOf(w.calls), [`generate compdb ${O}`, `generate compdb ${O} app`, `generate compdb ${O} app`]);
});

test('IDE004_S05 triggers during a generation start exactly one more afterwards', async () => {
    const w = setup({ run: controlledRun });
    w.vscode.commands.executeCommand(GENERATE);  // it runs until finished
    await new Promise((r) => setImmediate(r));
    assert.equal(w.calls.length, 1);
    for (let i = 0; i < 3; i++) {
        w.user.save('/ws/app/jolt.build');
        w.clock.advance(2500);
    }
    await new Promise((r) => setImmediate(r));
    assert.equal(w.calls.length, 1, 'a second jolt generate compdb started while the first ran');
    w.calls[0].finish(true);
    for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
    assert.equal(w.calls.length, 2);
    w.calls[1].finish(true);
    await w.settle();
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 2);
});

test('IDE004 the command while a generation runs queues one more, never two at once', async () => {
    const w = setup({ run: controlledRun });
    w.vscode.commands.executeCommand(GENERATE);
    w.vscode.commands.executeCommand(GENERATE);
    w.vscode.commands.executeCommand(GENERATE);
    await new Promise((r) => setImmediate(r));
    assert.equal(w.calls.length, 1);
    w.calls[0].finish(true);
    for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
    assert.equal(w.calls.length, 2);
    w.calls[1].finish(true);
    await w.settle();
    assert.equal(w.calls.length, 2);
});

test('IDE004 two folders of one Jolt workspace share one generation at a time', async () => {
    const w = setup({ run: controlledRun, folders: ['/ws/app', '/ws/lib'] });
    w.vscode.commands.executeCommand(GENERATE);
    await new Promise((r) => setImmediate(r));
    assert.deepEqual(w.calls.map((c) => c.cwd), ['/ws/app']);
    w.calls[0].finish(true);
    for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
    assert.deepEqual(w.calls.map((c) => c.cwd), ['/ws/app', '/ws/lib']);
    w.calls[1].finish(true);
    await w.settle();
});

test('IDE004_S06 a failed generation is shown in the status bar only; clicking shows jolt generate compdb\'s output', async () => {
    const w = setup({ run: controlledRun });
    const item = w.statusBarItems[0];
    assert.equal(item.visible, false);
    w.vscode.commands.executeCommand(GENERATE);
    await new Promise((r) => setImmediate(r));
    assert.ok(item.visible);
    assert.match(item.text, /sync~spin.*Compilation database/);
    w.calls[0].finish(false, 'msgs@linux-amd64-gcc protoc: msgs.proto:2:44: Expected ";".\n');
    await w.settle();
    assert.ok(item.visible);
    assert.match(item.text, /error.*Compilation database failed/);
    assert.deepEqual(w.messages, []);
    assert.equal(item.command, SHOW_OUTPUT);
    const out = w.outputChannels[0];
    assert.equal(out.shown, false);
    await w.vscode.commands.executeCommand(item.command);
    assert.ok(out.shown);
    assert.match(out.text, /msgs\.proto:2:44/);
    // It stays failed until the next generation succeeds.
    w.vscode.commands.executeCommand(GENERATE);
    await new Promise((r) => setImmediate(r));
    assert.match(item.text, /sync~spin/);
    w.calls[1].finish(true, 'wrote compile_commands.json\n');
    await w.settle();
    assert.equal(item.visible, false);
    assert.doesNotMatch(out.text, /msgs\.proto/, 'the output is the last generation\'s');
});

test('IDE004 a jolt that can\'t run fails the same way, with no message', async () => {
    const w = setup({ run: () => async () => { throw new Error('spawn /opt/jolt ENOENT'); } });
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.match(w.statusBarItems[0].text, /failed/);
    assert.deepEqual(w.messages, []);
    assert.match(w.outputChannels[0].text, /ENOENT/);
});

test('IDE004_S07 automatic generation can be turned off', async () => {
    const w = setup({ files: ['/ws/jolt.workspace'] });
    await w.settings.configuration('jolt').update('compdb.auto', false, 1);
    w.clock.advance(2000);   // the trigger of opening the folder was already waiting
    await w.settle();
    w.calls.length = 0;
    w.user.save('/ws/app/jolt.build');
    w.watchers[0].create('/ws/app/util.cpp');
    const t = w.buildTask('app');
    w.user.startTask(t);
    w.user.endTask(t);
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 0);
    await w.vscode.commands.executeCommand(GENERATE);
    assert.deepEqual(argsOf(w.calls), [`generate compdb ${O} app`], 'the command runs whatever the setting');
});

test('IDE004 with jolt.compdb.auto false, opening a folder without a database generates nothing', async () => {
    const fake = fakeVscode(['/ws']);
    await fake.settings.configuration('jolt').update('compdb.auto', false, 1);
    const clock = new FakeClock();
    const calls = [];
    createCompdb({ vscode: fake.vscode, program: () => 'jolt', run: immediateRun(calls), state: new Memento(), isFile: (p) => p === '/ws/jolt.workspace', timers: clock }).register();
    clock.advance(10000);
    assert.equal(calls.length, 0);
});

test('IDE004_S08 C/C++ is offered the database once', async () => {
    const w = setup();
    w.extensions.add(CPPTOOLS);
    w.answers.push('Yes');
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
    assert.match(w.messages[0].text, /C\/C\+\+.*compilation database/);
    assert.deepEqual(w.messages[0].items, ['Yes', 'No']);
    assert.deepEqual(w.settings.writes, [{
        key: 'C_Cpp.default.compileCommands', value: '${workspaceFolder}/.jolt/compdb/compile_commands.json',
        target: w.vscode.ConfigurationTarget.WorkspaceFolder, folder: '/ws',
    }]);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
});

test('IDE004 No or dismissing the question changes nothing, and it is not asked again', async () => {
    for (const answer of ['No', undefined]) {
        const w = setup();
        w.extensions.add(CPPTOOLS);
        w.answers.push(answer);
        await w.vscode.commands.executeCommand(GENERATE);
        await w.settle();
        await w.vscode.commands.executeCommand(GENERATE);
        await w.settle();
        assert.equal(w.messages.length, 1);
        assert.deepEqual(w.settings.writes, []);
    }
});

test('IDE004 the question waits for a successful generation and is not asked when the setting is set', async () => {
    const failing = setup({ run: (calls) => immediateRun(calls, () => ({ ok: false })) });
    failing.extensions.add(CPPTOOLS);
    await failing.vscode.commands.executeCommand(GENERATE);
    await failing.settle();
    assert.deepEqual(failing.messages, []);
    for (const scope of ['user', 'workspace']) {
        const w = setup();
        w.extensions.add(CPPTOOLS);
        w.settings[scope].set('C_Cpp.default.compileCommands', '/elsewhere/compile_commands.json');
        await w.vscode.commands.executeCommand(GENERATE);
        await w.settle();
        assert.deepEqual(w.messages, [], scope);
        assert.deepEqual(w.settings.writes, []);
    }
});

test('IDE004 the question is asked once per workspace, also after reopening it', async () => {
    const state = new Memento();
    const first = setup({ state });
    first.extensions.add(CPPTOOLS);
    await first.vscode.commands.executeCommand(GENERATE);
    await first.settle();
    const second = setup({ state });
    second.extensions.add(CPPTOOLS);
    await second.vscode.commands.executeCommand(GENERATE);
    await second.settle();
    assert.equal(first.messages.length + second.messages.length, 1);
});

test('IDE004_S09 clangd is offered the database once', async () => {
    const w = setup({ settings: { 'clangd.arguments': ['--background-index'] } });
    w.extensions.add(CLANGD);
    w.answers.push('Yes');
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
    assert.match(w.messages[0].text, /clangd.*compilation database/);
    assert.deepEqual(w.messages[0].items, ['Yes', 'No']);
    assert.deepEqual(w.settings.writes, [{
        key: 'clangd.arguments', value: ['--background-index', '--compile-commands-dir=${workspaceFolder}/.jolt/compdb'],
        target: w.vscode.ConfigurationTarget.WorkspaceFolder, folder: '/ws',
    }]);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
});

test('IDE004 rule 7: No or dismissing the clangd question changes nothing, and it is not asked again', async () => {
    for (const answer of ['No', undefined]) {
        const state = new Memento();
        const w = setup({ state });
        w.extensions.add(CLANGD);
        w.answers.push(answer);
        await w.vscode.commands.executeCommand(GENERATE);
        await w.settle();
        const again = setup({ state });
        again.extensions.add(CLANGD);
        await again.vscode.commands.executeCommand(GENERATE);
        await again.settle();
        assert.equal(w.messages.length + again.messages.length, 1);
        assert.deepEqual(w.settings.writes, []);
    }
});

test('IDE004 rule 7: clangd isn\'t asked when it isn\'t enabled or has a --compile-commands-dir already', async () => {
    const none = setup();
    await none.vscode.commands.executeCommand(GENERATE);
    await none.settle();
    assert.deepEqual(none.messages, []);
    for (const scope of ['user', 'workspace']) {
        for (const args of [['--compile-commands-dir=/elsewhere'], ['--compile-commands-dir', '/elsewhere']]) {
            const w = setup();
            w.extensions.add(CLANGD);
            w.settings[scope].set('clangd.arguments', args);
            await w.vscode.commands.executeCommand(GENERATE);
            await w.settle();
            assert.deepEqual(w.messages, [], `${scope} ${args}`);
            assert.deepEqual(w.settings.writes, []);
        }
    }
});

test('IDE004 C/C++ and clangd are both asked, one after the other', async () => {
    const w = setup();
    w.extensions.add(CPPTOOLS);
    w.extensions.add(CLANGD);
    w.answers.push('Yes', 'Yes');
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 2);
    assert.deepEqual(w.settings.writes.map((x) => x.key), ['C_Cpp.default.compileCommands', 'clangd.arguments']);
});

test('IDE004_S14 the database can be kept at the workspace root', async () => {
    const w = setup({ files: ['/ws/jolt.workspace', '/ws/compile_commands.json'], settings: { 'jolt.compdb.path': 'compile_commands.json' } });
    w.extensions.add(CLANGD);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.deepEqual(w.calls.map((c) => [c.args, c.cwd]), [[['generate', 'compdb', '-o', 'compile_commands.json'], '/ws']]);
    assert.deepEqual(w.messages, []);
    assert.deepEqual(w.settings.writes, []);
    // And it is the database the watcher leaves out.
    w.calls.length = 0;
    w.watchers[0].create('/ws/compile_commands.json');
    w.watchers[0].create('/ws/compile_commands.json.5f3a.tmp');
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 0);
});

test('IDE004 rule 7: with the root database, a --compile-commands-dir elsewhere isn\'t asked about', async () => {
    const w = setup({ settings: { 'jolt.compdb.path': 'compile_commands.json' } });
    w.extensions.add(CLANGD);
    w.settings.folder.set('/ws\0clangd.arguments', ['--compile-commands-dir=${workspaceFolder}/.jolt/compdb']);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.deepEqual(w.messages, []);
});

test('IDE004_S15 a path outside the workspace folder isn\'t used', async () => {
    for (const v of ['../compile_commands.json', '/tmp/compile_commands.json']) {
        const w = setup({ settings: { 'jolt.compdb.path': v } });
        await w.vscode.commands.executeCommand(GENERATE);
        await w.settle();
        assert.equal(w.calls.length, 0, v);
        assert.deepEqual(w.mkdirs, []);
        assert.match(w.statusBarItems[0].text, /Compilation database failed/);
        assert.ok(w.outputChannels[0].text.includes('jolt.compdb.path'), w.outputChannels[0].text);
        assert.ok(w.outputChannels[0].text.includes(v), w.outputChannels[0].text);
        assert.deepEqual(w.messages, []);
    }
});

test('IDE004_S17 a workspace set up for the root database is asked to move C/C++', async () => {
    const w = setup({ files: ['/ws/jolt.workspace', '/ws/compile_commands.json'] });
    w.extensions.add(CPPTOOLS);
    w.settings.folder.set('/ws\0C_Cpp.default.compileCommands', '${workspaceFolder}/compile_commands.json');
    w.answers.push('Yes');
    w.clock.advance(2000);
    await w.settle();
    assert.equal(w.messages.length, 1);
    assert.match(w.messages[0].text, /C\/C\+\+/);
    assert.match(w.messages[0].text, /\.jolt\/compdb\/compile_commands\.json/);
    assert.deepEqual(w.settings.writes, [{
        key: 'C_Cpp.default.compileCommands', value: '${workspaceFolder}/.jolt/compdb/compile_commands.json',
        target: w.vscode.ConfigurationTarget.WorkspaceFolder, folder: '/ws',
    }]);
    // Asked once; the extension deletes nothing (it has no way to).
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
});

test('IDE004 rule 10: No changes nothing; a setting already at the database or outside the folder isn\'t asked about', async () => {
    const no = setup();
    no.extensions.add(CPPTOOLS);
    no.settings.folder.set('/ws\0C_Cpp.default.compileCommands', '/ws/compile_commands.json');
    no.answers.push('No');
    await no.vscode.commands.executeCommand(GENERATE);
    await no.settle();
    assert.equal(no.messages.length, 1);
    assert.deepEqual(no.settings.writes, []);
    for (const v of ['${workspaceFolder}/.jolt/compdb/compile_commands.json', '/elsewhere/compile_commands.json', '${workspaceFolder}/../compile_commands.json']) {
        const w = setup();
        w.extensions.add(CPPTOOLS);
        w.settings.folder.set('/ws\0C_Cpp.default.compileCommands', v);
        await w.vscode.commands.executeCommand(GENERATE);
        await w.settle();
        assert.deepEqual(w.messages, [], v);
    }
});

test('IDE004 rule 10: a clangd --compile-commands-dir of another directory of the folder is asked about, and Yes replaces it', async () => {
    for (const [args, expected] of [
        [['--background-index', '--compile-commands-dir=${workspaceFolder}', '-j=4'], ['--background-index', '--compile-commands-dir=${workspaceFolder}/.jolt/compdb', '-j=4']],
        [['--compile-commands-dir', '/ws/build'], ['--compile-commands-dir=${workspaceFolder}/.jolt/compdb']],
    ]) {
        const w = setup();
        w.extensions.add(CLANGD);
        w.settings.folder.set('/ws\0clangd.arguments', args);
        w.answers.push('Yes');
        await w.vscode.commands.executeCommand(GENERATE);
        await w.settle();
        assert.equal(w.messages.length, 1);
        assert.match(w.messages[0].text, /clangd/);
        assert.deepEqual(w.settings.writes, [{ key: 'clangd.arguments', value: expected, target: w.vscode.ConfigurationTarget.WorkspaceFolder, folder: '/ws' }]);
        await w.vscode.commands.executeCommand(GENERATE);
        await w.settle();
        assert.equal(w.messages.length, 1);
    }
    for (const args of [['--compile-commands-dir=${workspaceFolder}/.jolt/compdb'], ['--compile-commands-dir=/elsewhere']]) {
        const w = setup();
        w.extensions.add(CLANGD);
        w.settings.folder.set('/ws\0clangd.arguments', args);
        await w.vscode.commands.executeCommand(GENERATE);
        await w.settle();
        assert.deepEqual(w.messages, [], String(args));
    }
});

test('IDE004_S18 after jolt clean, saving a recipe generates the database again', async () => {
    const w = setup();
    w.exists.delete(DB);   // jolt clean removed .jolt
    w.user.save('/ws/app/jolt.build');
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(w.mkdirs, ['/ws/.jolt/compdb']);
    assert.deepEqual(argsOf(w.calls), [`generate compdb ${O}`]);
});

test('IDE004_S12 a new, renamed or deleted file regenerates the database once, 2 seconds after the last', async () => {
    const w = setup();
    const watcher = w.watchers[0];
    assert.equal(watcher.pattern.base, w.folder);
    assert.equal(watcher.ignoreChange, true, 'a change to a file\'s contents is no trigger');
    watcher.create('/ws/app/util.cpp');
    w.clock.advance(300);
    watcher.rename('/ws/app/old.cpp', '/ws/app/new.cpp');
    w.clock.advance(300);
    watcher.remove('/ws/app/gone.cpp');
    w.clock.advance(1999);
    await w.settle();
    assert.equal(w.calls.length, 0);
    w.clock.advance(1);
    await w.settle();
    assert.deepEqual(argsOf(w.calls), [`generate compdb ${O}`]);
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 1);
});

test('IDE004_S13 files under .jolt and the database itself don\'t regenerate it', async () => {
    const w = setup();
    const watcher = w.watchers[0];
    watcher.create('/ws/.jolt/out/linux-amd64-gcc/app/bin/app');
    watcher.create('/ws/.jolt/compdb/linux-amd64-gcc/app/x.h');
    watcher.remove('/ws/.jolt/compdb.1234.new');
    watcher.create('/ws/.jolt/compdb/compile_commands.json.5f3a.tmp');
    watcher.remove('/ws/.jolt/compdb/compile_commands.json.5f3a.tmp');
    watcher.create(DB);
    watcher.create('/ws/.git/index.lock');
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 0);
});

test('IDE004 nothing is written into the workspace: state is VS Code\'s storage', async () => {
    const w = setup();
    w.user.startTask(w.buildTask('app'));
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.deepEqual(w.settings.writes, []);
    assert.ok([...w.state.values.keys()].every((k) => k.startsWith('jolt.compdb.')));
});

test('IDE004 a folder outside a Jolt workspace gets no automatic generation', async () => {
    const w = setup({ folders: ['/plain'], files: [] });
    w.user.save('/plain/jolt.build');
    w.watchers[0].create('/plain/a.cpp');
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 0);
});

test('IDE004 disposing stops the watchers', () => {
    const w = setup();
    for (const s of w.subs) s.dispose();
    assert.ok(w.watchers.every((x) => x.disposed));
});

test('IDE004 rule 10: the move questions are asked only with the extension installed', async () => {
    const w = setup({ files: ['/ws/jolt.workspace', '/ws/compile_commands.json'] });
    w.settings.folder.set('/ws\0C_Cpp.default.compileCommands', '${workspaceFolder}/compile_commands.json');
    w.settings.folder.set('/ws\0clangd.arguments', ['--compile-commands-dir=${workspaceFolder}']);
    w.clock.advance(2000);
    await w.settle();
    assert.equal(w.messages.length, 0);
    assert.deepEqual(w.settings.writes, []);
});
