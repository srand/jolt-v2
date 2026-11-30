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
    assign,       // =
    plus_assign,  // +=
    plus,         // +
    slash,        // /, the path operator (DSL-002)
    eq, ne,       // == !=
    and_, or_,    // && ||
    not_,         // !
    lt, gt,       // < > (only in types: list<path>)
    at,           // @, before a configuration: firmware@cortex-m4-gcc (DSL-007)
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

// The naming rule of task, preset, rule, class and component names
// (DSL-004): parts joined by ".", each starting with an ASCII letter or _
// and holding only ASCII letters, digits and _. Configuration names
// (DSL-005) may also hold - (hyphens = true). Returns the first part that
// breaks the rule, which may be empty, or nothing if the name follows it.
std::optional<std::string> BadNamePart(std::string_view name, bool hyphens = false);

// The error message for a name that breaks the naming rule at part: what
// is "task", "preset", "rule", "class", "component" or "configuration".
std::string BadNameMessage(std::string_view what, std::string_view name, std::string_view part, bool hyphens = false);

}  // namespace jolt::dsl
