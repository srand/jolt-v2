// End-to-end tests of IDE-003's and IDE-004's scenarios: the extension's
// task provider, request input and compilation database upkeep against a
// real jolt in a real workspace. VS Code itself is the stand-in of
// fake-vscode.js. The jolt is $JOLT_TEST_JOLT; the tests skip without it.
// IDE-003 S07 and the IDE-004 tests build or discover gcc, so they skip
// unless gcc is on PATH, and IDE-004 S06 and S16 also need protoc and protobuf
// (run inside nix-shell).
'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { execFile, execFileSync } = require('node:child_process');
const { createTasks, BUILD_REQUEST } = require('../tasks');
const { createCompdb, GENERATE, CPPTOOLS, CLANGD } = require('../compdb');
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

// The database at the default jolt.compdb.path (rule 9), and jolt generate compdb's
// arguments for it.
const DB = '.jolt/compdb/compile_commands.json';
const O = ['-o', DB];

// database: a database at jolt.compdb.path; rootDatabase: one at the
// workspace root, from before jolt.compdb.path; settings: user settings.
function compdbWorkspace({ database = false, rootDatabase = false, settings = {} } = {}) {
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
    if (database) write(DB, '[]\n');
    if (rootDatabase) write('compile_commands.json', '[]\n');
    const fake = fakeVscode([ws]);
    for (const [k, v] of Object.entries(settings)) fake.settings.user.set(k, v);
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
        mkdir: (dir) => fs.mkdirSync(dir, { recursive: true }),
        timers: clock,
    });
    const subs = compdb.register();
    const folder = fake.vscode.workspace.workspaceFolders[0];
    const db = path.join(ws, ...(settings['jolt.compdb.path'] || DB).split('/'));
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
    assert.ok(!fs.existsSync(path.join(w.ws, '.jolt')));
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(w.calls.map((c) => [c.args, c.cwd]), [[['generate', 'compdb', ...O], w.ws]]);
    assert.equal(w.db, path.join(w.ws, '.jolt', 'compdb', 'compile_commands.json'));
    assert.deepEqual(w.files(), ['app/d.cpp'], w.outputChannels[0].text);
    assert.ok(!fs.existsSync(path.join(w.ws, 'compile_commands.json')), 'a file was written at the workspace root');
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
    assert.deepEqual(w.calls[0].args, ['generate', 'compdb', ...O, 'app@linux-amd64-gcc']);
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
    assert.deepEqual(w.calls[0].args, ['generate', 'compdb', ...O]);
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
    assert.equal(w.calls.length, 1, 'jolt generate compdb ran while the build ran');
    w.user.endTask(task);
    w.clock.advance(2000);
    await w.settle();
    assert.deepEqual(w.calls.map((c) => c.args), [['generate', 'compdb', ...O, 'app'], ['generate', 'compdb', ...O, 'default']]);
    assert.deepEqual(w.files(), ['app/d.cpp']);
});

test('IDE004_S06 a failed generation is shown in the status bar only', {
    skip: skipCompdb || (onPath('protoc') ? false : 'no protoc on PATH'),
}, async (t) => {
    const w = compdbWorkspace({ database: true });
    t.after(w.cleanup);
    if (!withMsgs(t, w)) return;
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

// S06's and S16's task msgs, whose header protoc generates, required by
// app; false (and t skipped) without protobuf's pkg-config module.
function withMsgs(t, w) {
    try {
        execFileSync('pkg-config', ['--exists', 'protobuf'], { stdio: 'ignore' });
    } catch {
        t.skip('no pkg-config module protobuf (nix-shell provides it)');
        return false;
    }
    w.write('msgs/jolt.build', 'task msgs {\n  pb = use rule.protobuf.cxx { protos = ["msgs.proto"] }\n  use rule.cxx.library { use pb }\n' +
        '  requires = [syslib.protobuf]\n  export headers { incpaths += pb.incpaths }\n}\n');
    w.write('msgs/msgs.proto', 'syntax = "proto3";\npackage msgs;\nmessage Hello { string name = 1; }\n');
    w.write('app/jolt.build', 'task app {\n  use rule.cxx.executable\n  requires    = [dep, msgs]\n  cxx.sources = ["main.cpp"]\n}\n\n' +
        'task default {\n  use rule.cxx.executable\n  cxx.sources = ["d.cpp"]\n}\n');
    w.write('app/main.cpp', '#include "dep.h"\n#include "msgs.pb.h"\nint main() { msgs::Hello h; return dep(); }\n');
    return true;
}

test('IDE004_S08 C/C++ is offered the database once', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace({ database: true });
    t.after(w.cleanup);
    w.extensions.add(CPPTOOLS);
    w.answers.push('Yes');
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
    assert.deepEqual(w.settings.writes.map((x) => [x.key, x.value]), [['C_Cpp.default.compileCommands', '${workspaceFolder}/.jolt/compdb/compile_commands.json']]);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
});

// Every file a build and jolt generate compdb create, rename or delete in the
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
    assert.ok(!fs.existsSync(path.join(w.ws, 'compile_commands.json')));
    for (const p of seen) {
        if (fs.existsSync(p)) w.watchers[0].create(p);
        else w.watchers[0].remove(p);
    }
    w.clock.advance(10000);
    await w.settle();
    assert.equal(w.calls.length, 1);
});

test('IDE004_S09 clangd is offered the database once', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace({ database: true, settings: { 'clangd.arguments': ['--background-index'] } });
    t.after(w.cleanup);
    w.extensions.add(CLANGD);
    w.answers.push('Yes');
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1, w.outputChannels[0].text);
    assert.deepEqual(w.settings.writes.map((x) => [x.key, x.value, x.target]),
        [['clangd.arguments', ['--background-index', '--compile-commands-dir=${workspaceFolder}/.jolt/compdb'], w.vscode.ConfigurationTarget.WorkspaceFolder]]);
    // The directory it names holds the database clangd reads.
    assert.ok(fs.statSync(path.join(w.ws, '.jolt/compdb/compile_commands.json')).isFile());
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.messages.length, 1);
});

test('IDE004_S14 the database can be kept at the workspace root', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace({ settings: { 'jolt.compdb.path': 'compile_commands.json' } });
    t.after(w.cleanup);
    w.extensions.add(CLANGD);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.deepEqual(w.calls.map((c) => [c.args, c.cwd]), [[['generate', 'compdb', '-o', 'compile_commands.json'], w.ws]]);
    assert.equal(w.db, path.join(w.ws, 'compile_commands.json'));
    assert.deepEqual(w.files(), ['app/d.cpp'], w.outputChannels[0].text);
    assert.deepEqual(w.messages, []);
    assert.deepEqual(w.settings.writes, []);
});

test('IDE004_S15 a path outside the workspace folder isn\'t used', { skip }, async (t) => {
    const w = compdbWorkspace({ settings: { 'jolt.compdb.path': '../compile_commands.json' } });
    t.after(w.cleanup);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.deepEqual(w.calls, []);
    assert.match(w.statusBarItems[0].text, /Compilation database failed/);
    const out = w.outputChannels[0].text;
    assert.ok(out.includes('jolt.compdb.path') && out.includes('../compile_commands.json'), out);
    assert.ok(!fs.existsSync(path.join(path.dirname(w.ws), 'compile_commands.json')));
    assert.deepEqual(w.messages, []);
});

// IDE-002 rule 12, as the extension uses it: the database in .jolt/compdb
// is never missing while jolt generate compdb replaces it and the files it names.
test('IDE004_S16 jolt generate compdb keeps the database it writes in .jolt/compdb', {
    skip: skipCompdb || (onPath('protoc') ? false : 'no protoc on PATH'),
}, async (t) => {
    const w = compdbWorkspace();
    t.after(w.cleanup);
    if (!withMsgs(t, w)) return;
    w.user.startTask(w.buildTask('app'));
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.equal(w.statusBarItems[0].visible, false, w.outputChannels[0].text);
    const pb = w.entries().find((e) => e.file.endsWith('msgs.pb.cc'));
    assert.ok(pb && pb.file.startsWith(path.join(w.ws, '.jolt', 'compdb', 'linux-amd64-gcc') + path.sep), JSON.stringify(pb));
    assert.ok(fs.statSync(pb.file).isFile());
    fs.writeFileSync(pb.file, 'stale\n');
    const stale = path.join(w.ws, '.jolt', 'compdb', 'linux-amd64-gcc', 'stale');
    fs.writeFileSync(stale, 'x');
    // Look for the database as often as the event loop lets us while jolt
    // compdb runs.
    let missing = 0;
    let looks = 0;
    let looking = true;
    const look = () => {
        if (!looking) return;
        looks++;
        if (!fs.existsSync(w.db)) missing++;
        setImmediate(look);
    };
    look();
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    looking = false;
    assert.equal(w.statusBarItems[0].visible, false, w.outputChannels[0].text);
    assert.ok(looks > 10, `${looks}`);
    assert.equal(missing, 0, `the database was missing ${missing} of ${looks} times`);
    assert.notEqual(fs.readFileSync(pb.file, 'utf8'), 'stale\n');
    assert.ok(!fs.existsSync(stale));
    assert.ok(w.files().includes('app/main.cpp'));
});

test('IDE004_S17 a workspace set up for the root database is asked to move', { skip: skipCompdb }, async (t) => {
    const w = compdbWorkspace({ rootDatabase: true });
    t.after(w.cleanup);
    w.extensions.add(CPPTOOLS);
    w.settings.folder.set(`${w.ws}\0C_Cpp.default.compileCommands`, '${workspaceFolder}/compile_commands.json');
    w.answers.push('Yes');
    w.clock.advance(2000);   // opening the folder: no database at jolt.compdb.path
    await w.settle();
    assert.equal(w.messages.length, 1, w.outputChannels[0].text);
    assert.match(w.messages[0].text, /C\/C\+\+/);
    assert.deepEqual(w.settings.writes.map((x) => [x.key, x.value]),
        [['C_Cpp.default.compileCommands', '${workspaceFolder}/.jolt/compdb/compile_commands.json']]);
    assert.equal(fs.readFileSync(path.join(w.ws, 'compile_commands.json'), 'utf8'), '[]\n');
    assert.deepEqual(w.files(), ['app/d.cpp']);
});

// jolt clean without a request removes the whole local cache: this test
// gives jolt a local cache of its own.
test('IDE004_S18 after jolt clean, the database is generated again', { skip: skipCompdb }, async (t) => {
    const cacheHome = fs.mkdtempSync(path.join(os.tmpdir(), 'jolt-ide004-cache-'));
    const saved = process.env.XDG_CACHE_HOME;
    process.env.XDG_CACHE_HOME = cacheHome;
    t.after(() => {
        if (saved === undefined) delete process.env.XDG_CACHE_HOME;
        else process.env.XDG_CACHE_HOME = saved;
        fs.rmSync(cacheHome, { recursive: true, force: true });
    });
    const w = compdbWorkspace();
    t.after(w.cleanup);
    await w.vscode.commands.executeCommand(GENERATE);
    await w.settle();
    assert.ok(fs.existsSync(w.db), w.outputChannels[0].text);
    const cleaned = await run(jolt, ['clean', '--yes'], w.ws);
    assert.ok(cleaned.ok, cleaned.stdout + cleaned.stderr);
    assert.ok(!fs.existsSync(path.join(w.ws, '.jolt', 'compdb')));
    w.calls.length = 0;
    w.user.save(path.join(w.ws, 'app', 'jolt.build'));
    w.clock.advance(1999);
    await w.settle();
    assert.equal(w.calls.length, 0);
    w.clock.advance(1);
    await w.settle();
    assert.deepEqual(w.calls.map((c) => c.args), [['generate', 'compdb', ...O]]);
    assert.deepEqual(w.files(), ['app/d.cpp'], w.outputChannels[0].text);
});
