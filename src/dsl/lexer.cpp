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
    case Tok::dotdot: return "\"..\"";
    case Tok::colon: return "\":\"";
    case Tok::question: return "\"?\"";
    case Tok::coalesce: return "\"??\"";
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
    case Tok::python_code: return "Python code";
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
            if (auto err = pythonBlock(r.tokens)) {
                r.error = std::move(err);
                Token e;
                e.kind = Tok::eof;
                e.pos = e.end = pos_;
                r.tokens.push_back(std::move(e));
                return r;
            }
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

    // After run = python, a "{" on the same line starts Python code, which
    // ends at the "}" that closes it (DSL-025): it becomes one token of
    // kind python_code instead of tokens of the language.
    std::optional<std::pair<Pos, std::string>> pythonBlock(std::vector<Token>& tokens) {
        const std::size_t n = tokens.size();
        if (n < 3 || tokens[n - 1].kind != Tok::ident || tokens[n - 1].text != "python" || tokens[n - 2].kind != Tok::assign ||
            tokens[n - 3].kind != Tok::ident || tokens[n - 3].text != "run") {
            return std::nullopt;
        }
        std::size_t k = i_;
        while (k < s_.size() && (s_[k] == ' ' || s_[k] == '\t')) ++k;
        if (k >= s_.size() || s_[k] != '{') return std::nullopt;
        while (i_ < k) advance();
        Token t;
        t.kind = Tok::python_code;
        t.pos = pos_;
        advance();  // {
        auto close = ScanPython(s_, i_);
        if (!close) {
            return std::pair{t.pos, std::string("the python block that starts here isn't closed: expected the \"}\" that ends its Python code")};
        }
        t.text = std::string(s_.substr(i_, *close - i_));
        while (i_ <= *close) advance();
        t.end = pos_;
        tokens.push_back(std::move(t));
        return std::nullopt;
    }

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
        case '.': two('.', Tok::dotdot, Tok::dot); return std::nullopt;
        case ':': advance(); t.kind = Tok::colon; return std::nullopt;
        case '?': two('?', Tok::coalesce, Tok::question); return std::nullopt;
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

namespace {

// Python's lexical structure, as far as finding the end of a python { ... }
// block needs it (DSL-025).
class PythonScanner {
public:
    PythonScanner(std::string_view s, std::size_t i) : s_(s), i_(i) {}

    // The offset of the "}" that closes the block, outside strings and
    // comments; nothing at the end of the text.
    std::optional<std::size_t> Block() {
        int depth = 1;
        while (i_ < s_.size()) {
            char c = s_[i_];
            if (c == '#') {
                while (i_ < s_.size() && s_[i_] != '\n') ++i_;
            } else if (identChar(c)) {
                if (!word()) return std::nullopt;
            } else if (c == '"' || c == '\'') {
                if (!string({})) return std::nullopt;
            } else if (c == '\\') {
                i_ += 2;  // a line continuation, or a stray backslash
            } else if (c == '{') {
                ++depth;
                ++i_;
            } else if (c == '}') {
                if (--depth == 0) return i_;
                ++i_;
            } else {
                ++i_;
            }
        }
        return std::nullopt;
    }

private:
    std::string_view s_;
    std::size_t i_;

    static bool identChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 0x80; }

    // A string's prefix, in any case: r, u, f, b, t (PEP 750) and the
    // combinations Python accepts.
    static bool prefix(std::string_view w) {
        if (w.empty() || w.size() > 2) return false;
        std::string l;
        for (char c : w) l += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const char* p : {"r", "u", "f", "b", "t", "br", "rb", "fr", "rf", "tr", "rt"}) {
            if (l == p) return true;
        }
        return false;
    }

    // A name or a number, and the string that follows it if it is a
    // string's prefix. False at the end of the text inside a string.
    bool word() {
        std::size_t start = i_;
        while (i_ < s_.size() && identChar(s_[i_])) ++i_;
        if (i_ < s_.size() && (s_[i_] == '"' || s_[i_] == '\'') && prefix(s_.substr(start, i_ - start))) return string(s_.substr(start, i_ - start));
        return true;
    }

    // A string literal, with i_ at its opening quote, to just past its
    // closing quote. A string that isn't triple quoted ends at the end of
    // its line, as Python's error would. In an f-string or a t-string,
    // a replacement field is Python code, which may hold strings of its own
    // (PEP 701). False at the end of the text.
    bool string(std::string_view pre) {
        const char q = s_[i_];
        const bool triple = i_ + 2 < s_.size() && s_[i_ + 1] == q && s_[i_ + 2] == q;
        bool fields = false;
        for (char c : pre) fields = fields || c == 'f' || c == 'F' || c == 't' || c == 'T';
        i_ += triple ? 3 : 1;
        while (i_ < s_.size()) {
            char c = s_[i_];
            if (c == '\\') {
                i_ += 2;
            } else if (!triple && c == '\n') {
                return true;
            } else if (c == q && (!triple || (i_ + 2 < s_.size() && s_[i_ + 1] == q && s_[i_ + 2] == q))) {
                i_ += triple ? 3 : 1;
                return true;
            } else if (fields && c == '{') {
                if (i_ + 1 < s_.size() && s_[i_ + 1] == '{') {
                    i_ += 2;
                } else {
                    ++i_;
                    if (!field()) return false;
                }
            } else {
                ++i_;
            }
        }
        return false;
    }

    // A replacement field of an f-string, with i_ just after its "{", to
    // just past its "}": an expression, then perhaps a format spec, which
    // may hold replacement fields of its own. False at the end of the text.
    bool field() {
        int depth = 0;
        while (i_ < s_.size()) {
            char c = s_[i_];
            if (identChar(c)) {
                if (!word()) return false;
            } else if (c == '"' || c == '\'') {
                if (!string({})) return false;
            } else if (c == '(' || c == '[' || c == '{') {
                ++depth;
                ++i_;
            } else if (c == ')' || c == ']') {
                --depth;
                ++i_;
            } else if (c == '}') {
                ++i_;
                if (depth-- == 0) return true;
            } else if (c == ':' && depth == 0) {
                ++i_;
                return spec();
            } else {
                ++i_;
            }
        }
        return false;
    }

    // A format spec, with i_ just after its ":", to just past the "}" that
    // ends its replacement field.
    bool spec() {
        while (i_ < s_.size()) {
            char c = s_[i_];
            if (c == '{') {
                ++i_;
                if (!field()) return false;
            } else if (c == '}') {
                ++i_;
                return true;
            } else {
                ++i_;
            }
        }
        return false;
    }
};

bool blank(std::string_view line) { return line.find_first_not_of(" \t\r\f") == std::string_view::npos; }

}  // namespace

std::optional<std::size_t> ScanPython(std::string_view text, std::size_t start) { return PythonScanner(text, start).Block(); }

std::vector<std::string> DedentPython(std::string_view raw) {
    std::vector<std::string> lines;
    for (std::size_t at = 0;;) {
        std::size_t nl = raw.find('\n', at);
        std::string line(raw.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at));
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (nl == std::string_view::npos) break;
        at = nl + 1;
    }
    // The "{" line: left out if blank, else its code from its first character.
    bool first = !blank(lines.front());
    if (first) {
        lines.front().erase(0, lines.front().find_first_not_of(" \t\f"));
    } else {
        lines.erase(lines.begin());
    }
    // The "}" line, if it is another line: left out if blank.
    if (!lines.empty() && (lines.size() > 1 || !first) && blank(lines.back())) lines.pop_back();
    // The white space that the lines after the "{" line all begin with.
    std::optional<std::string> common;
    for (std::size_t k = first ? 1 : 0; k < lines.size(); ++k) {
        if (blank(lines[k])) continue;
        std::string lead = lines[k].substr(0, lines[k].find_first_not_of(" \t\f"));
        if (!common) {
            common = lead;
            continue;
        }
        std::size_t n = 0;
        while (n < common->size() && n < lead.size() && (*common)[n] == lead[n]) ++n;
        common->resize(n);
    }
    for (std::size_t k = 0; k < lines.size(); ++k) {
        if (blank(lines[k])) {
            lines[k].clear();
        } else if (common && (k > 0 || !first)) {
            lines[k].erase(0, common->size());
        }
    }
    // A one-line block's code ends before the white space before its "}".
    if (lines.size() == 1 && first) {
        while (!lines[0].empty() && (lines[0].back() == ' ' || lines[0].back() == '\t')) lines[0].pop_back();
    }
    return lines;
}

std::optional<std::string> BadNamePart(std::string_view name, bool hyphens) {
    auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    std::size_t at = 0;
    for (;;) {
        std::size_t dot = name.find('.', at);
        std::string_view part = name.substr(at, dot == std::string_view::npos ? std::string_view::npos : dot - at);
        bool ok = !part.empty() && letter(part[0]);
        for (char c : part) ok = ok && (letter(c) || digit(c) || (hyphens && c == '-'));
        // none is a reserved word, the literal none (DSL-033).
        if (!ok || part == "none") return std::string(part);
        if (dot == std::string_view::npos) return std::nullopt;
        at = dot + 1;
    }
}

std::string BadNameMessage(std::string_view what, std::string_view name, std::string_view part, bool hyphens) {
    if (part == "none") {
        return std::format("the {} name \"{}\" has the part none, a reserved word: none is the literal of no value (DSL-033); give the {} another "
                           "name",
                           what, name, what);
    }
    std::string how = part.empty() ? std::string("has an empty part") : std::format("breaks the naming rule in its part \"{}\"", part);
    return std::format("the {} name \"{}\" {}: a name is parts joined by \".\", each starting with a letter or _ and holding only letters, "
                       "digits{}",
                       what, name, how, hyphens ? ", _ and -" : " and _");
}

}  // namespace jolt::dsl
