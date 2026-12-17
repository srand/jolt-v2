// The Jolt extension (IDE-001, ADR-0012): highlighting comes from the
// TextMate grammar; everything else from the installed jolt's language
// server, jolt lsp. Jolt is not bundled. Run Build Task offers the
// workspace's tasks and build requests (IDE-003, tasks.js); jolt compdb
// keeps the compilation database current (IDE-004, compdb.js). A builtin
// rule or preset's definition opens read-only (DSL-032, builtin.js).
'use strict';

const vscode = require('vscode');
const fs = require('fs');
const { execFile, spawn } = require('child_process');
const { LanguageClient } = require('vscode-languageclient/node');
const { createTasks, TYPE } = require('./tasks');
const { createCompdb } = require('./compdb');
const { SCHEME, createBuiltinProvider } = require('./builtin');

let client;

// The jolt program: the jolt.path setting, or jolt on PATH.
function joltPath() {
    const configured = vscode.workspace.getConfiguration('jolt').get('path');
    return configured && configured.trim() !== '' ? configured.trim() : 'jolt';
}

// Whether that jolt runs and has jolt lsp: legacy Jolt is also called jolt.
function runs(program) {
    return new Promise((resolve) => {
        execFile(program, ['lsp', '--help'], { timeout: 10000 }, (err) => resolve(!err));
    });
}

// Runs program with args in cwd. spawnFailed: the program couldn't be run
// at all (missing, not executable), rather than exiting with an error.
function run(program, args, cwd) {
    return new Promise((resolve) => {
        execFile(program, args, { cwd, timeout: 60000, maxBuffer: 64 * 1024 * 1024 }, (err, stdout) => {
            resolve({
                ok: !err,
                stdout: stdout || '',
                spawnFailed: !!err && typeof err.code === 'string',
            });
        });
    });
}

// Runs program with args in cwd, with no time limit, passing what it
// prints to onOutput as it prints it. ok: it exited with code 0.
function runStreaming(program, args, cwd, onOutput) {
    return new Promise((resolve) => {
        let child;
        try {
            child = spawn(program, args, { cwd, windowsHide: true });
        } catch (e) {
            onOutput(`couldn't run ${program}: ${e.message}\n`);
            resolve({ ok: false });
            return;
        }
        child.stdout.on('data', (d) => onOutput(d.toString()));
        child.stderr.on('data', (d) => onOutput(d.toString()));
        child.on('error', (e) => {
            onOutput(`couldn't run ${program}: ${e.message}\n`);
            resolve({ ok: false });
        });
        child.on('close', (code) => resolve({ ok: code === 0 }));
    });
}

function isFile(p) {
    try {
        return fs.statSync(p).isFile();
    } catch {
        return false;
    }
}

async function start() {
    const program = joltPath();
    if (!(await runs(program))) {
        // One error; highlighting still works without jolt.
        vscode.window.showErrorMessage(
            `Jolt must be installed for diagnostics, completion and formatting: ` +
            `couldn't run "${program} lsp". Put jolt on PATH or set the jolt.path setting.`);
        return;
    }
    const serverOptions = { command: program, args: ['lsp'] };
    const clientOptions = {
        documentSelector: [{ scheme: 'file', language: 'jolt' }],
    };
    client = new LanguageClient('jolt', 'Jolt', serverOptions, clientOptions);
    await client.start();
}

async function stop() {
    if (client) {
        const c = client;
        client = undefined;
        await c.stop();
    }
}

function activate(context) {
    const tasks = createTasks({ vscode, program: joltPath, run, state: context.workspaceState });
    context.subscriptions.push(vscode.tasks.registerTaskProvider(TYPE, tasks));
    const mkdir = (dir) => fs.mkdirSync(dir, { recursive: true });
    const compdb = createCompdb({ vscode, program: joltPath, run: runStreaming, state: context.workspaceState, isFile, mkdir });
    context.subscriptions.push(...compdb.register());
    // Builtin rules and presets, shown read-only (DSL-032, builtin.js).
    const request = () => (client ? (method, params) => client.sendRequest(method, params) : null);
    context.subscriptions.push(vscode.workspace.registerTextDocumentContentProvider(SCHEME, createBuiltinProvider(request)));
    context.subscriptions.push(vscode.workspace.onDidChangeConfiguration(async (e) => {
        if (e.affectsConfiguration('jolt.path')) {
            await stop();
            await start();
        }
    }));
    return start();
}

function deactivate() {
    return stop();
}

module.exports = { activate, deactivate };
