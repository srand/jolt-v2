// The lexer of the recipe syntax (DSL-001).
#pragma once

#include "dsl/source.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::dsl {

enum class Tok {
    eof,
    ident,     // a name; may contain '-' and ${...} segments, as in linux-amd64-gcc or ${name},
               // and may start with digits, as in 2d, which only a definition's name accepts (DSL-004)
    integer,
    string,    // text is the raw content between the quotes, escapes and ${...} unresolved
    lbrace, rbrace, lbracket, rbracket, lparen, rparen,
    comma, dot, colon, question,
    dotdot,       // .., between the bounds of a param's range: in 1..64 (DSL-043)
    coalesce,     // ??, x ?? y: x unless it is none, then y (DSL-033)
    assign,       // =
    plus_assign,  // +=
    plus,         // +
    slash,        // /, the path operator (DSL-002)
    eq, ne,       // == !=
    and_, or_,    // && ||
    not_,         // !
    lt, gt,       // < > (only in types: list<path>)
    at,           // @, before a configuration: firmware@cortex-m4-gcc (DSL-007)
    // The Python code of run = python { ... } (DSL-025): text is the code
    // between the braces as written, pos is where its "{" is and end just
    // after its "}".
    python_code,
};

// A short description of a token kind for error messages, as "\"]\"".
std::string Describe(Tok kind);

// A comment, without its "#" and the line's end.
struct Comment {
    std::string text;  // what follows "#", as written, without trailing white space
    Pos pos;           // of the "#"
    bool blank_before = false;  // a blank line comes before it (own-line comments only)
};

struct Token {
    Tok kind = Tok::eof;
    std::string text;
    Pos pos;               // where the token starts
    Pos end;               // just after the token's last byte
    bool newline_before = false;  // a newline separates it from the previous token
    // Comments on lines of their own between the previous token and this one.
    std::vector<Comment> comments_before;
    // A blank line comes directly before this token, after the previous token
    // or the last of comments_before. Not set for the file's first token.
    bool blank_before = false;
    // A comment that follows this token on its line.
    std::optional<Comment> trailing;
};

// Splits text into tokens. White space is skipped, and comments (# to the
// end of the line) are attached to the tokens around them. base is the
// position of the text's first byte, so that text taken from inside a string
// or a name reports positions in the file.
// On an error, it returns the tokens before it and sets error.
struct LexResult {
    std::vector<Token> tokens;  // ends with an eof token
    std::optional<std::pair<Pos, std::string>> error;
};
LexResult Lex(std::string_view text, Pos base = {});

// Scans the Python code of a python { ... } block (DSL-025) that starts at
// text[start], just after its "{", to the "}" that closes it: braces count
// outside Python's string literals (single, double and triple quoted, with
// any prefix such as f, r, b or rb, and the replacement fields of f-strings)
// and comments. Returns the offset of that "}", or nothing if the block
// isn't closed.
std::optional<std::size_t> ScanPython(std::string_view text, std::size_t start = 0);

// The lines of a python { ... } block's code, raw as written between its
// braces, without their common leading indentation (DSL-025): a first line
// that is blank after the "{" and a last line that is blank before the "}"
// are left out, code on the "{" line starts at its first character that
// isn't white space, and the other lines lose the white space that all of
// them that aren't blank begin with. Blank lines are empty, and no line
// ends with "\r".
std::vector<std::string> DedentPython(std::string_view raw);

// The naming rule of task, preset, rule, class and component names
// (DSL-004): parts joined by ".", each starting with an ASCII letter or _
// and holding only ASCII letters, digits and _, and none of them the
// reserved word none (DSL-033). Configuration names
// (DSL-005) may also hold - (hyphens = true). Returns the first part that
// breaks the rule, which may be empty, or nothing if the name follows it.
std::optional<std::string> BadNamePart(std::string_view name, bool hyphens = false);

// The error message for a name that breaks the naming rule at part: what
// is "task", "preset", "rule", "class", "component" or "configuration".
std::string BadNameMessage(std::string_view what, std::string_view name, std::string_view part, bool hyphens = false);

}  // namespace jolt::dsl
