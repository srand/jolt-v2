// Go to definition of a builtin rule or preset (IDE-001 rule 7, DSL-032
// rule 6): jolt lsp answers with a jolt-builtin: URI, such as
// jolt-builtin:///presets.rules, and this provider shows that file's text,
// which jolt/builtinSource gives, as a read-only document.
'use strict';

const SCHEME = 'jolt-builtin';

// A content provider for the scheme: request(method, params) sends a
// request to the language server; null while none runs.
function createBuiltinProvider(request) {
    return {
        async provideTextDocumentContent(uri) {
            const send = request();
            if (!send) return '';
            return send('jolt/builtinSource', { uri: uri.toString() });
        },
    };
}

module.exports = { SCHEME, createBuiltinProvider };
