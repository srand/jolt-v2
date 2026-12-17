// The Jolt extension (IDE-001, ADR-0012): highlighting comes from the
// TextMate grammar; everything else from the installed jolt's language
// server, jolt lsp. Jolt is not bundled. Run Build Task offers the
// workspace's tasks and build requests (IDE-003, tasks.js).
'use strict';

const vscode = require('vscode');
const { execFile } = require('child_process');
const { LanguageClient } = require('vscode-languageclient/node');
const { createTasks, TYPE } = require('./tasks');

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
