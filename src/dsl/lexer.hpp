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
    ident,     // a name; may contain '-' and ${...} segments, as in linux-amd64-gcc or ${name}
    integer,
    string,    // text is the raw content between the quotes, escapes and ${...} unresolved
    lbrace, rbrace, lbracket, rbracket, lparen, rparen,
    comma, dot, colon, question,
    assign,       // =
    plus_assign,  // +=
    plus,         // +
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

}  // namespace jolt::dsl
