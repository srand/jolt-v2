// End-to-end tests of IDE-003's and IDE-004's scenarios: the extension's
// task provider, request input and compilation database upkeep against a
// real jolt in a real workspace. VS Code itself is the stand-in of
// fake-vscode.js. The jolt is $JOLT_TEST_JOLT; the tests skip without it.
// IDE-003 S07 and the IDE-004 tests build or discover gcc, so they skip
// unless gcc is on PATH, and IDE-004 S06 also needs protoc and protobuf
// (run inside nix-shell).
'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { execFile, execFileSync } = require('node:child_process');
const { createTasks, BUILD_REQUEST } = require('../tasks');
const { createCompdb, GENERATE, CPPTOOLS } = require('../compdb');
const { fakeVscode, Memento, FakeClock } = require('./fake-vscode');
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

// IDE-004: the Background's workspace: tasks default and app, app requiring
// dep of the included workspace third_party/dep, whose header main.cpp
// includes.
function onPath(program) {
    try {
        execFileSync(program, ['--version'], { stdio: 'ignore' });
        return true;
    } catch {
        return false;
    }
}

const skipCompdb = skip || (hasGcc() ? false : 'no gcc on PATH');

// extension.js's runStreaming.
function runStreaming(program, args, cwd, onOutput) {
    return new Promise((resolve) => {
        execFile(program, args, { cwd, maxBuffer: 64 * 1024 * 1024 }, (err, stdout, stderr) => {
            onOutput((stdout || '') + (stderr || ''));
            resolve({ ok: !err });
        });
    });
}

function compdbWorkspace({ database = false } = {}) {
    const ws = fs.realpathSync(fs.mkdtempSync(path.join(os.tmpdir(), 'jolt-ide004-')));
    const write = (rel, text) => {
        fs.mkdirSync(path.dirname(path.join(ws, rel)), { recursive: true });
        fs.writeFileSync(path.join(ws, rel), text);
    };
    write('jolt.workspace', 'workspace {\n  default_config = linux-amd64-gcc\n  include        = ["third_party/dep"]\n  rules          = "build/rules"\n}\n\n' +
        'config linux-amd64-gcc {\n  os        = "linux"\n  arch      = "amd64"\n  toolchain = "gcc"\n}\n');
    write('build/rules/test.rules', 'syslib protobuf { pkgconfig = "protobuf" }\n');
    write('third_party/dep/jolt.workspace', 'workspace {\n}\n');
    write('third_party/dep/jolt.build', 'task dep {\n  use rule.cxx.library\n  cxx.sources = ["dep.cpp"]\n  cxx.headers = ["include/dep.h"]\n' +
        '  export headers { incpaths = ["include"] }\n}\n');
    write('third_party/dep/dep.cpp', 'int dep() { return 1; }\n');
    write('third_party/dep/include/dep.h', 'int dep();\n');
    write('app/jolt.build', 'task app {\n  use rule.cxx.executable\n  requires    = [dep]\n  cxx.sources = ["main.cpp"]\n}\n\n' +
        'task default {\n  use rule.cxx.executable\n  cxx.sources = ["d.cpp"]\n}\n');
    write('app/main.cpp', '#include "dep.h"\nint main() { return dep(); }\n');
    write('app/d.cpp', 'int main() { return 0; }\n');
    if (database) write('compile_commands.json', '[]\n');
    const fake = fakeVscode([ws]);
    const clock = new FakeClock();
    const calls = [];
    const state = new Memento();
    const compdb = createCompdb({
        vscode: fake.vscode,
        program: () => jolt,
        run: (program, args, cwd, onOutput) => {
            calls.push({ program, args, cwd });
            return runStreaming(program, args, cwd, onOutput);
        },
        state,
        isFile: (p) => {
            try {
                return fs.statSync(p).isFile();
            } catch {
                return false;
            }
        },
        timers: clock,
    });
    const subs = compdb.register();
    const folder = fake.vscode.workspace.workspaceFolders[0];
    const db = path.join(ws, 'compile_commands.json');
    const entries = () => JSON.parse(fs.readFileSync(db, 'utf8'));
    const files = () => entries().map((e) => path.relative(ws, e.file)).sort();
    const settle = async () => {
        for (let i = 0; i < 5; i++) await new Promise((r) => setImmediate(r));
        await compdb.idle();
    };
    const buildTask = (request) => new fake.vscode.Task({ type: 'jolt', request }, folder, request, 'jolt');
    return {
        ws, write, db, entries, files, settle, buildTask, clock, calls, compdb, folder, state, ...fake,
        cleanup: () => {
            for (const s of subs) s.dispose();
            fs.rmSync(ws, { recursive: true, force: true });
        },
    };
}

test('IDE004_S01 opening a folder without a database generates one', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace();
    t.after(w.cleanup);
    assert.ok(!fs.existsSync(w.db));
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(w.calls.map((c) => [c.args, c.cwd]), [[['compdb'], w.ws]]);
    assert.deepEqual(w.files(), ['app/d.cpp'], w.outputChannels[0].text);
    assert.equal(w.statusBarItems[0].visible, false);
});

test('IDE004_S02 the database reflects the last built task', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace({ database: true });
    t.after(w.cleanup);
    const task = w.buildTask('app@linux-amd64-gcc');
    w.user.startTask(task);
    w.user.endTask(task);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.deepEqual(w.calls[0].args, ['compdb', 'app@linux-amd64-gcc']);
    assert.equal(w.calls[0].cwd, w.ws);
    assert.deepEqual(w.files(), ['app/main.cpp', 'third_party/dep/dep.cpp'], w.outputChannels[0].text);
    // The included workspace's header resolves.
    const main = w.entries().find((e) => e.file.endsWith('app/main.cpp'));
    assert.ok(main.arguments.includes(`-I${path.join(w.ws, 'third_party/dep/include')}`), JSON.stringify(main.arguments));
});

test('IDE004_S10 before any build, the database is the default task\'s', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace({ database: true });
    t.after(w.cleanup);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.deepEqual(w.calls[0].args, ['compdb']);
    assert.deepEqual(w.files(), ['app/d.cpp'], w.outputChannels[0].text);
});

test('IDE004_S04 building another task regenerates the database after the build', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace({ database: true });
    t.after(w.cleanup);
    w.user.startTask(w.buildTask('app'));
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.deepEqual(w.files(), ['app/main.cpp', 'third_party/dep/dep.cpp']);
    const task = w.buildTask('default');
    w.user.startTask(task);
    // The build itself, failing: d.cpp doesn't compile.
    w.write('app/d.cpp', 'int main() { return y; }\n');
    const built = await run(jolt, ['build', 'default'], w.ws);
    assert.equal(built.ok, false);
    w.clock.advance(5000);
    await w.settle();
    assert.equal(w.calls.length, 1, 'jolt compdb ran while the build ran');
    w.user.endTask(task);
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(w.calls.map((c) => c.args), [['compdb', 'app'], ['compdb', 'default']]);
    assert.deepEqual(w.files(), ['app/d.cpp']);
});

test('IDE004_S06 a failed generation is shown in the status bar only', {
    skip: skipCompdb || (onPath('protoc') ? false : 'no protoc on PATH'),
}, async (t) => {
    const w = compdbWorkspace({ database: true });
    t.after(w.cleanup);
    try {
        execFileSync('pkg-config', ['--exists', 'protobuf'], { stdio: 'ignore' });
    } catch {
        t.skip('no pkg-config module protobuf (nix-shell provides it)');
        return;
    }
    w.write('msgs/jolt.build', 'task msgs {\n  pb = use rule.protobuf.cxx { protos = ["msgs.proto"] }\n  use rule.cxx.library { use pb }\n' +
        '  requires = [syslib.protobuf]\n  export headers { incpaths += pb.incpaths }\n}\n');
    w.write('msgs/msgs.proto', 'syntax = "proto3";\npackage msgs;\nmessage Hello { string name = 1; }\n');
    w.write('app/jolt.build', 'task app {\n  use rule.cxx.executable\n  requires    = [dep, msgs]\n  cxx.sources = ["main.cpp"]\n}\n\n' +
        'task default {\n  use rule.cxx.executable\n  cxx.sources = ["d.cpp"]\n}\n');
    w.write('app/main.cpp', '#include "dep.h"\n#include "msgs.pb.h"\nint main() { msgs::Hello h; return dep(); }\n');
    w.user.startTask(w.buildTask('app'));
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    const item = w.statusBarItems[0];
    assert.equal(item.visible, false, w.outputChannels[0].text);
    const before = fs.readFileSync(w.db, 'utf8');
    w.write('msgs/msgs.proto', 'syntax = "proto3";\npackage msgs;\nmessage Hello { string name = 1 }\n');
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.ok(item.visible);
    assert.match(item.text, /Compilation database failed/);
    assert.deepEqual(w.messages, []);
    await w.vscode.commands.executeCommand(item.command);
    assert.ok(w.outputChannels[0].shown);
    assert.match(w.outputChannels[0].text, /msgs\.proto/);
    assert.equal(fs.readFileSync(w.db, 'utf8'), before);
});

test('IDE004_S08 C/C++ is offered the database once', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace({ database: true });
    t.after(w.cleanup);
    w.extensions.add(CPPTOOLS);
    w.answers.push('Yes');
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
    assert.deepEqual(w.settings.writes.map((x) => [x.key, x.value]), [['C_Cpp.default.compileCommands', '${workspaceFolder}/compile_commands.json']]);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
});

// Every file a build and jolt compdb create, rename or delete in the
// workspace, as the OS reports them, goes to the extension's watcher.
test('IDE004_S13 files under .jolt and the database itself don\'t regenerate it', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace({ database: true });
    t.after(w.cleanup);
    const seen = new Set();
    const fsw = fs.watch(w.ws, { recursive: true }, (event, name) => {
        if (name) seen.add(path.join(w.ws, name.toString()));
    });
    t.after(() => fsw.close());
    const built = await run(jolt, ['build', 'app'], w.ws);
    assert.ok(built.ok, built.stdout + built.stderr);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.calls.length, 1);
    await new Promise((r) => setTimeout(r, 300));
    assert.ok([...seen].some((p) => p.includes(`${path.sep}.jolt${path.sep}out`)), [...seen].join('\n'));
    assert.ok([...seen].some((p) => path.basename(p).startsWith('compile_commands.json')), [...seen].join('\n'));
    for (const p of seen) {
        if (fs.existsSync(p)) w.watchers[0].create(p);
        else w.watchers[0].remove(p);
    }
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 1);
});
