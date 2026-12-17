// The read-only view of a builtin rules file (DSL-032 rule 6, IDE-001 rule 7).
'use strict';

const test = require('node:test');
const assert = require('node:assert');
const { SCHEME, createBuiltinProvider } = require('../builtin');

test('DSL032: a builtin file is read from the language server', async () => {
    const sent = [];
    const provider = createBuiltinProvider(() => async (method, params) => {
        sent.push([method, params]);
        return 'preset release {\n}\n';
    });
    const text = await provider.provideTextDocumentContent({ toString: () => 'jolt-builtin:/presets.rules' });
    assert.strictEqual(SCHEME, 'jolt-builtin');
    assert.strictEqual(text, 'preset release {\n}\n');
    assert.deepStrictEqual(sent, [['jolt/builtinSource', { uri: 'jolt-builtin:/presets.rules' }]]);
});

test('DSL032: without a language server the view is empty', async () => {
    const provider = createBuiltinProvider(() => null);
    assert.strictEqual(await provider.provideTextDocumentContent({ toString: () => 'jolt-builtin:/presets.rules' }), '');
});
