#include "dsl/lexer.hpp"

#include <cctype>
#include <format>

namespace jolt::dsl {

std::string Describe(Tok kind) {
    switch (kind) {
    case Tok::eof: return "the end of the file";
    case Tok::ident: return "a name";
    case Tok::integer: return "a number";
    case Tok::string: return "a string";
    case Tok::lbrace: return "\"{\"";
    case Tok::rbrace: return "\"}\"";
    case Tok::lbracket: return "\"[\"";
    case Tok::rbracket: return "\"]\"";
    case Tok::lparen: return "\"(\"";
    case Tok::rparen: return "\")\"";
    case Tok::comma: return "\",\"";
    case Tok::dot: return "\".\"";
    case Tok::colon: return "\":\"";
    case Tok::question: return "\"?\"";
    case Tok::assign: return "\"=\"";
    case Tok::plus_assign: return "\"+=\"";
    case Tok::plus: return "\"+\"";
    case Tok::slash: return "\"/\"";
    case Tok::eq: return "\"==\"";
    case Tok::ne: return "\"!=\"";
    case Tok::and_: return "\"&&\"";
    case Tok::or_: return "\"||\"";
    case Tok::at: return "\"@\"";
    case Tok::not_: return "\"!\"";
    case Tok::lt: return "\"<\"";
    case Tok::gt: return "\">\"";
    }
    return "a token";
}

namespace {

bool isIdentStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool isIdentChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

class Lexer {
public:
    Lexer(std::string_view text, Pos base) : s_(text), pos_(base) {}

    LexResult Run() {
        LexResult r;
        bool newline = false;
        int newlines = 0;  // since the previous token or comment
        std::vector<Comment> comments;
        auto anythingBefore = [&] { return !r.tokens.empty() || !comments.empty(); };
        for (;;) {
            // White space, newlines and comments.
            while (i_ < s_.size()) {
                char c = s_[i_];
                if (c == '\n') {
                    newline = true;
                    ++newlines;
                    advance();
                } else if (c == ' ' || c == '\t' || c == '\r') {
                    advance();
                } else if (c == '#') {
                    Comment cm;
                    cm.pos = pos_;
                    advance();
                    std::size_t start = i_;
                    while (i_ < s_.size() && s_[i_] != '\n') advance();
                    cm.text = std::string(s_.substr(start, i_ - start));
                    while (!cm.text.empty() && (cm.text.back() == ' ' || cm.text.back() == '\t' || cm.text.back() == '\r')) cm.text.pop_back();
                    if (!newline && !r.tokens.empty() && comments.empty()) {
                        r.tokens.back().trailing = std::move(cm);
                    } else {
                        cm.blank_before = newlines >= 2 && anythingBefore();
                        comments.push_back(std::move(cm));
                    }
                    newlines = 0;
                } else {
                    break;
                }
            }
            Token t;
            t.pos = pos_;
            t.newline_before = newline;
            t.blank_before = newlines >= 2 && anythingBefore();
            t.comments_before = std::move(comments);
            comments.clear();
            newline = false;
            newlines = 0;
            if (i_ >= s_.size()) {
                t.kind = Tok::eof;
                t.end = pos_;
                r.tokens.push_back(std::move(t));
                return r;
            }
            if (auto err = next(t)) {
                r.error = std::move(err);
                Token e;
                e.kind = Tok::eof;
                e.pos = e.end = pos_;
                r.tokens.push_back(std::move(e));
                return r;
            }
            t.end = pos_;
            r.tokens.push_back(std::move(t));
        }
    }

private:
    std::string_view s_;
    std::size_t i_ = 0;
    Pos pos_;

    void advance() {
        if (s_[i_] == '\n') {
            ++pos_.line;
            pos_.col = 1;
        } else {
            ++pos_.col;
        }
        ++i_;
    }

    char peek(std::size_t ahead = 0) const { return i_ + ahead < s_.size() ? s_[i_ + ahead] : '\0'; }

    // Scans a ${...} segment, with i_ at its '$'. Braces and strings inside
    // are balanced, so "${f("}")}" is one segment.
    std::optional<std::pair<Pos, std::string>> scanInterp() {
        Pos start = pos_;
        advance();  // $
        advance();  // {
        int depth = 1;
        while (i_ < s_.size()) {
            char c = s_[i_];
            if (c == '\n') break;
            if (c == '"') {
                if (auto err = scanString()) return err;
                continue;
            }
            advance();
            if (c == '{') ++depth;
            if (c == '}' && --depth == 0) return std::nullopt;
        }
        return std::pair{start, std::string("unterminated \"${\": expected \"}\"")};
    }

    // Scans a string, with i_ at its opening quote, to just past its closing
    // quote. A string ends at the end of its line.
    std::optional<std::pair<Pos, std::string>> scanString() {
        Pos start = pos_;
        advance();  // "
        while (i_ < s_.size() && s_[i_] != '\n') {
            char c = s_[i_];
            if (c == '\\') {
                advance();
                if (i_ < s_.size() && s_[i_] != '\n') advance();
                continue;
            }
            if (c == '$' && peek(1) == '{') {
                if (auto err = scanInterp()) return err;
                continue;
            }
            advance();
            if (c == '"') return std::nullopt;
        }
        return std::pair{start, std::string("unterminated string: expected a closing \"\\\"\" on the same line")};
    }

    std::optional<std::pair<Pos, std::string>> next(Token& t) {
        char c = s_[i_];
        std::size_t start = i_;
        if (isIdentStart(c) || (c == '$' && peek(1) == '{')) {
            for (;;) {
                char d = peek();
                if (isIdentChar(d)) {
                    advance();
                } else if (d == '-' && isIdentChar(peek(1)) && i_ > start) {
                    advance();
                } else if (d == '$' && peek(1) == '{') {
                    if (auto err = scanInterp()) return err;
                } else {
                    break;
                }
            }
            t.kind = Tok::ident;
            t.text = std::string(s_.substr(start, i_ - start));
            return std::nullopt;
        }
        if (std::isdigit(static_cast<unsigned char>(c))) {
            while (std::isdigit(static_cast<unsigned char>(peek()))) advance();
            if (isIdentStart(peek())) {
                // A name that starts with a digit, as 2d or 64bit-gcc: the
                // parser reports it as a name that breaks the naming rule
                // where a definition is named (DSL-004, DSL-005), and as
                // a number followed by a letter anywhere else.
                for (;;) {
                    char d = peek();
                    if (isIdentChar(d)) {
                        advance();
                    } else if (d == '-' && isIdentChar(peek(1))) {
                        advance();
                    } else {
                        break;
                    }
                }
                t.kind = Tok::ident;
                t.text = std::string(s_.substr(start, i_ - start));
                return std::nullopt;
            }
            t.kind = Tok::integer;
            t.text = std::string(s_.substr(start, i_ - start));
            return std::nullopt;
        }
        if (c == '"') {
            if (auto err = scanString()) return err;
            t.kind = Tok::string;
            t.text = std::string(s_.substr(start + 1, i_ - start - 2));
            return std::nullopt;
        }
        auto two = [&](char second, Tok both, Tok one) {
            advance();
            if (peek() == second) {
                advance();
                t.kind = both;
            } else {
                t.kind = one;
            }
        };
        switch (c) {
        case '{': advance(); t.kind = Tok::lbrace; return std::nullopt;
        case '}': advance(); t.kind = Tok::rbrace; return std::nullopt;
        case '[': advance(); t.kind = Tok::lbracket; return std::nullopt;
        case ']': advance(); t.kind = Tok::rbracket; return std::nullopt;
        case '(': advance(); t.kind = Tok::lparen; return std::nullopt;
        case ')': advance(); t.kind = Tok::rparen; return std::nullopt;
        case ',': advance(); t.kind = Tok::comma; return std::nullopt;
        case '.': advance(); t.kind = Tok::dot; return std::nullopt;
        case ':': advance(); t.kind = Tok::colon; return std::nullopt;
        case '?': advance(); t.kind = Tok::question; return std::nullopt;
        case '<': advance(); t.kind = Tok::lt; return std::nullopt;
        case '>': advance(); t.kind = Tok::gt; return std::nullopt;
        case '@': advance(); t.kind = Tok::at; return std::nullopt;
        case '/': advance(); t.kind = Tok::slash; return std::nullopt;
        case '=': two('=', Tok::eq, Tok::assign); return std::nullopt;
        case '+': two('=', Tok::plus_assign, Tok::plus); return std::nullopt;
        case '!': two('=', Tok::ne, Tok::not_); return std::nullopt;
        case '&':
            if (peek(1) == '&') { advance(); advance(); t.kind = Tok::and_; return std::nullopt; }
            break;
        case '|':
            if (peek(1) == '|') { advance(); advance(); t.kind = Tok::or_; return std::nullopt; }
            break;
        case ';':
            return std::pair{pos_, std::string("unexpected \";\": statements are separated by newlines, without semicolons")};
        default:
            break;
        }
        if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7f) {
            return std::pair{pos_, std::format("unexpected character 0x{:02x}", static_cast<unsigned char>(c))};
        }
        return std::pair{pos_, std::format("unexpected \"{}\"", c)};
    }
};

}  // namespace

LexResult Lex(std::string_view text, Pos base) { return Lexer(text, base).Run(); }

std::optional<std::string> BadNamePart(std::string_view name, bool hyphens) {
    auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    std::size_t at = 0;
    for (;;) {
        std::size_t dot = name.find('.', at);
        std::string_view part = name.substr(at, dot == std::string_view::npos ? std::string_view::npos : dot - at);
        bool ok = !part.empty() && letter(part[0]);
        for (char c : part) ok = ok && (letter(c) || digit(c) || (hyphens && c == '-'));
        if (!ok) return std::string(part);
        if (dot == std::string_view::npos) return std::nullopt;
        at = dot + 1;
    }
}

std::string BadNameMessage(std::string_view what, std::string_view name, std::string_view part, bool hyphens) {
    std::string how = part.empty() ? std::string("has an empty part") : std::format("breaks the naming rule in its part \"{}\"", part);
    return std::format("the {} name \"{}\" {}: a name is parts joined by \".\", each starting with a letter or _ and holding only letters, "
                       "digits{}",
                       what, name, how, hyphens ? ", _ and -" : " and _");
}

}  // namespace jolt::dsl
