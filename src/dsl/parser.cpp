#include "dsl/parser.hpp"

#include <array>
#include <cctype>
#include <format>
#include <set>
#include <string_view>
#include <utility>

namespace jolt::dsl {

namespace {

// Units of quantities (DSL-014). Decimal sizes and m are accepted here and
// refused during evaluation, which can then suggest the right unit.
constexpr std::array units = {
    std::string_view("B"),  std::string_view("KiB"), std::string_view("MiB"), std::string_view("GiB"),
    std::string_view("TiB"), std::string_view("KB"),  std::string_view("MB"),  std::string_view("GB"),
    std::string_view("TB"), std::string_view("s"),   std::string_view("min"), std::string_view("h"),
    std::string_view("m"),
};

bool isUnit(std::string_view s) {
    for (auto u : units) {
        if (u == s) return true;
    }
    return false;
}

struct ParseError {
    Pos pos;
    std::string message;
};

std::string found(const Token& t) {
    switch (t.kind) {
    case Tok::ident: return std::format("\"{}\"", t.text);
    case Tok::integer: return std::format("\"{}\"", t.text);
    case Tok::string: return "a string";
    default: return Describe(t.kind);
    }
}

// The syntax errors of a range (DSL-043 rule 3).
constexpr const char* RangeBoundMessage = "a bound of a range is an int literal, as in 1..64";
constexpr const char* RangeOnlyInParamMessage = "a range, as 1..9, is written only after in in a param's declaration: param jobs: int in 1..9";

ExprPtr makeExpr(Expr::Kind kind, Pos pos) {
    auto e = std::make_unique<Expr>();
    e->kind = kind;
    e->pos = pos;
    return e;
}

class Parser {
public:
    explicit Parser(std::vector<Token> tokens) : t_(std::move(tokens)), used_(t_.size()) {}

    File ParseFile(const SourceFile& src) {
        File f;
        f.path = src.path;
        f.kind = src.kind;
        kind_ = src.kind;
        f.stmts = parseStmts(Tok::eof, /*first_on_open_line=*/false);
        f.closing = leading(i_);
        for (std::size_t k = 0; k < t_.size(); ++k) {
            if (!used_[k].before) {
                for (auto& c : t_[k].comments_before) f.stray.push_back(c);
            }
            if (!used_[k].trailing && t_[k].trailing) f.stray.push_back(*t_[k].trailing);
        }
        return f;
    }

    // Parses a whole token list as one expression: the inside of a ${...}.
    ExprPtr ParseWholeExpr() {
        if (at(Tok::eof)) fail(peek().pos, "expected an expression inside \"${...}\"");
        auto e = parseExpr(true);
        if (!at(Tok::eof)) fail(peek().pos, std::format("expected \"}}\" to end \"${{...}}\", found {}", found(peek())));
        return e;
    }

private:
    struct Used {
        bool before = false;
        bool trailing = false;
    };
    std::vector<Token> t_;
    std::vector<Used> used_;
    std::size_t i_ = 0;
    // The blocks the parser is inside: a block's keyword, "use" or "host".
    // Switches and loops add none, so inherit is checked against the
    // block around it (DSL-008).
    std::vector<std::string> ctx_;
    // Set while a definition's name is parsed: its parts may start with a
    // digit, which evaluation reports as breaking the naming rule (DSL-004).
    bool digit_names_ = false;
    FileKind kind_ = FileKind::build;  // of the file being parsed

    [[noreturn]] void fail(Pos pos, std::string msg) { throw ParseError{pos, std::move(msg)}; }

    const Token& peek(std::size_t ahead = 0) const {
        std::size_t k = i_ + ahead;
        return k < t_.size() ? t_[k] : t_.back();
    }
    const Token& next() {
        const Token& t = t_[i_];
        // A name that starts with a digit is accepted only as a part of a
        // definition's name, which evaluation checks against the naming
        // rule (DSL-004, DSL-005); anywhere else it is a number followed
        // by a letter.
        if (t.kind == Tok::ident && !digit_names_ && !t.text.empty() && std::isdigit(static_cast<unsigned char>(t.text[0]))) {
            std::size_t k = 0;
            while (k < t.text.size() && std::isdigit(static_cast<unsigned char>(t.text[k]))) ++k;
            fail(Pos{t.pos.line, t.pos.col + static_cast<int>(k)}, std::format("unexpected \"{}\" after a number: expected a space", t.text[k]));
        }
        if (i_ + 1 < t_.size()) ++i_;
        return t;
    }
    bool at(Tok k) const { return peek().kind == k; }
    bool atWord(std::string_view w) const { return peek().kind == Tok::ident && peek().text == w; }

    // Where an error about the next token is reported: just after the
    // previous token if the next one is on a later line, so that a missing
    // "]" is reported on the line it is missing from.
    Pos errorPos() const {
        if (peek().newline_before && i_ > 0) return t_[i_ - 1].end;
        return peek().pos;
    }

    [[noreturn]] void expected(std::string what) {
        fail(errorPos(), std::format("expected {}, found {}", what, found(peek())));
    }

    const Token& expect(Tok k, std::string what = {}) {
        if (!at(k)) expected(what.empty() ? Describe(k) : what);
        return next();
    }

    const Token& expectWord(std::string_view w) {
        if (!atWord(w)) expected(std::format("\"{}\"", w));
        return next();
    }

    const Token& expectName(std::string_view what) {
        if (!at(Tok::ident)) expected(std::string(what));
        return next();
    }

    Trivia leading(std::size_t k) {
        Trivia tr;
        if (k >= t_.size()) return tr;
        tr.comments = t_[k].comments_before;
        tr.blank_before = t_[k].comments_before.empty() ? t_[k].blank_before : t_[k].comments_before.front().blank_before;
        tr.blank_after_comments = !t_[k].comments_before.empty() && t_[k].blank_before;
        used_[k].before = true;
        return tr;
    }

    std::optional<Comment> trailingOf(std::size_t k) {
        if (k >= t_.size() || !t_[k].trailing) return std::nullopt;
        used_[k].trailing = true;
        return t_[k].trailing;
    }

    // ---- statements

    // Parses statements up to a token of kind end, which is not consumed.
    // Each statement starts on its own line; with first_on_open_line, the
    // first one may follow the "{" on its line, if it is the only one.
    std::vector<Stmt> parseStmts(Tok end, bool first_on_open_line) {
        std::vector<Stmt> out;
        while (!at(end)) {
            if (at(Tok::eof)) expected(Describe(end));
            if (!peek().newline_before && !(out.empty() && (first_on_open_line || i_ == 0))) {
                fail(peek().pos, "each statement needs its own line");
            }
            std::size_t start = i_;
            Stmt s = parseStmt();
            s.trivia = leading(start);
            s.trivia.trailing = trailingOf(i_ - 1);
            out.push_back(std::move(s));
        }
        return out;
    }

    bool atAssignment() const {
        std::size_t k = 0;
        if (peek(k).kind != Tok::ident) return false;
        ++k;
        while (peek(k).kind == Tok::dot && peek(k + 1).kind == Tok::ident) k += 2;
        return peek(k).kind == Tok::assign || peek(k).kind == Tok::plus_assign;
    }

    // name: type = value, a typed field in a rule's export block (DSL-009).
    bool atTypedAssignment() const { return peek(0).kind == Tok::ident && peek(1).kind == Tok::colon && !peek(1).newline_before; }

    Stmt parseStmt() {
        Stmt s;
        s.pos = peek().pos;
        // "<host>" { ... }: an entry of the credentials block of client.conf
        // and worker.conf (DOWNLOAD-003 rule 1), a block whose label is a
        // string and which has no keyword.
        if (at(Tok::string) && !ctx_.empty() && ctx_.back() == "credentials" && peek(1).kind == Tok::lbrace && !peek(1).newline_before) {
            s.kind = Stmt::Kind::block;
            s.label = parseString(next());
            s.body = parseBody("credential");
            return s;
        }
        if (!at(Tok::ident)) expected("a statement");
        // sym = use rule.x { ... }: a use whose result is named (DSL-008).
        if (peek(1).kind == Tok::assign && peek(2).kind == Tok::ident && peek(2).text == "use" && peek(3).kind == Tok::ident &&
            !peek(3).newline_before) {
            std::string result = next().text;
            next();  // =
            Stmt u = parseUse();
            u.pos = s.pos;
            u.result = std::move(result);
            return u;
        }
        if (atAssignment()) {
            s.kind = Stmt::Kind::assign;
            s.target.push_back(next().text);
            while (at(Tok::dot)) {
                next();
                s.target.push_back(next().text);
            }
            s.op = next().kind == Tok::assign ? "=" : "+=";
            // run = python [...] or run = python { ... } (DSL-025).
            if (s.target.size() == 1 && s.target[0] == "run" && s.op == "=" && atWord("python")) {
                if (peek(1).kind == Tok::python_code) {
                    Pos p = next().pos;
                    const Token& code = next();
                    s.value = makeExpr(Expr::Kind::python_code, p);
                    s.value->raw = code.text;
                    s.value->op_pos = code.pos;
                    return s;
                }
                if (peek(1).kind == Tok::lbracket && !peek(1).newline_before) {
                    Pos p = next().pos;
                    s.value = makeExpr(Expr::Kind::python_script, p);
                    s.value->args.push_back(parseList());
                    if (s.value->args[0]->kind != Expr::Kind::list || s.value->args[0]->args.empty()) {
                        fail(s.value->args[0]->pos, "python [...] lists the script and its arguments, as python [\"gen.py\", \"--upper\"]");
                    }
                    return s;
                }
            }
            s.value = parseExpr(true);
            return s;
        }
        if (atTypedAssignment() && peek().text != "param") {
            s.kind = Stmt::Kind::assign;
            s.target.push_back(next().text);
            next();  // :
            s.type = parseType();
            expect(Tok::assign, "\"=\" and the field's value");
            s.op = "=";
            s.value = parseExpr(true);
            return s;
        }
        const std::string word = peek().text;
        // let <name>[: <type>] = <value> (DSL-029).
        if (word == "let" && peek(1).kind == Tok::ident && !peek(1).newline_before) return parseLet();
        // abstract task <name> [: <base>] { ... } (DSL-019).
        if (word == "abstract" && peek(1).kind == Tok::ident && !peek(1).newline_before) {
            Pos p = next().pos;
            if (!ctx_.empty() || kind_ != FileKind::build || !atWord("task")) {
                fail(p, "only a task defined at the top level of a jolt.build file can be abstract");
            }
            Stmt t = parseStmt();
            t.abstract_ = true;
            t.pos = p;
            return t;
        }
        if (word == "param") return parseParam();
        if (word == "use") return parseUse();
        if (word == "inherit") return parseInherit();
        if (word == "tool") return parseTool();
        // provide (DSL-008); provides, its earlier spelling, still parses
        // with the same meaning, and jolt fmt rewrites it (DSL-017).
        if (word == "provide" || word == "provides") return parseProvides();
        if (word == "for") return parseForEach();
        if (word == "switch") return parseSwitch();
        if (word == "host") return parseHost();

        // A block: keyword [label] { body }.
        s.kind = Stmt::Kind::block;
        s.keyword = next().text;
        // The name of a definition, which evaluation checks against the
        // naming rule (DSL-004, DSL-005), may have parts that start with a
        // digit, so that the error names it and the part.
        const bool definition = s.keyword == "task" || s.keyword == "preset" || s.keyword == "rule" || s.keyword == "class" ||
                                s.keyword == "component" || s.keyword == "config";
        if (s.keyword == "override" && (at(Tok::ident) || at(Tok::integer)) && !peek().newline_before) {
            // override task <task> { ... } (DSL-028): the word after override
            // names the kind of definition it amends, kept in name, which
            // evaluation checks; override <name> { ... } names none.
            ExprPtr first = parseDottedName(true);
            if ((at(Tok::ident) || at(Tok::integer)) && !peek().newline_before) {
                s.name = dottedText(*first);
                s.label = parseDottedName(true);
            } else {
                s.label = std::move(first);
            }
        } else if ((at(Tok::ident) || (definition && at(Tok::integer))) && !peek().newline_before) {
            s.label = parseDottedName(definition);
            // task <name> : <base> { ... } (DSL-019),
            // toolchain <name> : <base> { ... } (DSL-023), and
            // config <name> : <base> { ... } (DSL-035).
            if ((s.keyword == "task" || s.keyword == "toolchain" || s.keyword == "config") && at(Tok::colon) && !peek().newline_before) {
                next();
                s.base = parseDottedName(s.keyword == "config");
            }
        } else if (at(Tok::string) && !peek().newline_before) {
            const Token& t = next();
            s.label = parseString(t);
        }
        // export <name> session { ... }: a session artifact (ENGINE-016).
        if (s.keyword == "export" && s.label && atWord("session") && !peek().newline_before && peek(1).kind == Tok::lbrace) {
            next();
            s.session = true;
        }
        if (!at(Tok::lbrace)) {
            expected(s.label ? Describe(Tok::lbrace) : std::format("\"=\", \"+=\" or \"{{\" after \"{}\"", s.keyword));
        }
        s.body = parseBody(s.keyword);
        return s;
    }

    // The text of a dotted name as written, as zlib.src.
    static std::string dottedText(const Expr& e) {
        if (e.kind == Expr::Kind::member) return dottedText(*e.args[0]) + "." + e.text;
        return e.text;
    }

    // name or a.b.c, where each part may be a pattern such as ${name}.
    // With definition, a part may also start with a digit, as 2d or 2.
    ExprPtr parseDottedName(bool definition = false) {
        digit_names_ = definition;
        struct Reset {
            bool& b;
            ~Reset() { b = false; }
        } reset{digit_names_};
        auto part = [&](const char* what) -> const Token& {
            if (definition && at(Tok::integer)) return next();
            return expectName(what);
        };
        const Token& t = part("a name");
        ExprPtr e = makeName(t);
        while (at(Tok::dot) && !peek().newline_before) {
            Pos p = next().pos;
            const Token& m = part("a name after \".\"");
            auto mem = makeExpr(Expr::Kind::member, p);
            mem->text = m.text;
            // A later part may be a pattern too, as ${name}.links.${d.name} (DSL-038).
            if (m.text.find("${") != std::string::npos) mem->parts = parseTemplate(m.text, m.pos, false);
            mem->args.push_back(std::move(e));
            e = std::move(mem);
        }
        return e;
    }

    // A name of identifiers joined by ".", as cxx.std, as one string: the
    // name of a param or of what provides adds to (DSL-008).
    std::string parseDottedText(const char* what) {
        std::string name = expectName(what).text;
        while (at(Tok::dot) && !peek().newline_before) {
            next();
            name += "." + expectName("a name after \".\"").text;
        }
        return name;
    }

    Body parseBody(const std::string& context = {}) {
        struct Scope {
            std::vector<std::string>& v;
            bool pushed;
            Scope(std::vector<std::string>& v, const std::string& c) : v(v), pushed(!c.empty()) { if (pushed) v.push_back(c); }
            ~Scope() { if (pushed) v.pop_back(); }
        } scope(ctx_, context);
        Body b;
        std::size_t open = i_;
        b.open = expect(Tok::lbrace).pos;
        b.open_trailing = trailingOf(open);
        bool shares = !at(Tok::rbrace) && !peek().newline_before;
        b.stmts = parseStmts(Tok::rbrace, shares);
        if (shares && (b.stmts.size() > 1 || peek().newline_before)) {
            fail(b.stmts.front().pos, "each statement needs its own line");
        }
        b.closing = leading(i_);
        b.close = expect(Tok::rbrace).pos;
        b.one_line = shares;
        return b;
    }

    Stmt parseParam() {
        Stmt s;
        s.kind = Stmt::Kind::param;
        s.pos = next().pos;  // param
        s.name = parseDottedText("the name of the parameter");
        expect(Tok::colon, "\":\" and the parameter's type");
        s.type = parseType();
        if (atWord("from") && !peek().newline_before) {
            // A rule param's task-scope address (DSL-008).
            Pos at = next().pos;
            if (ctx_.empty() || ctx_.back() != "rule") fail(at, "from <address> belongs to a rule's param, as param defines: list<string> from cxx.defines");
            s.address = parseDottedText("a task-scope address, as cxx.defines");
        }
        if (atWord("in") && !peek().newline_before) {
            next();
            // A range, 1..64, 1.. or ..9 (DSL-043), or a list of allowed values.
            const bool bound = !at(Tok::dotdot) && !peek().newline_before && peek(1).kind == Tok::dotdot && !peek(1).newline_before;
            if (bound && !at(Tok::integer)) fail(peek(1).pos, RangeBoundMessage);
            if (at(Tok::dotdot) || bound) {
                s.range = parseRange();
            } else {
                s.allowed = parseExpr(true);
            }
        }
        if (at(Tok::assign) && !peek().newline_before) {
            next();
            s.value = parseExpr(true);
        }
        if (atWord("per_file") && !peek().newline_before) {
            next();
            s.per_file = true;
        }
        return s;
    }

    // <min>..<max>, <min>.. or ..<max> after in in a param's declaration
    // (DSL-043): each bound an int literal on the declaration's line.
    ParamRange parseRange() {
        ParamRange r;
        r.pos = peek().pos;
        if (at(Tok::integer)) {
            r.min_pos = peek().pos;
            r.min = next().text;
        }
        expect(Tok::dotdot);
        if (!peek().newline_before && at(Tok::integer)) {
            r.max_pos = peek().pos;
            r.max = next().text;
        } else if (!peek().newline_before && !at(Tok::assign) && !atWord("per_file") && !at(Tok::rbrace) && !at(Tok::eof)) {
            fail(peek().pos, RangeBoundMessage);
        }
        if (!r.min && !r.max) fail(r.pos, "a range needs a bound: <min>..<max>, <min>.. or ..<max>, as in 1..64, 1.. or ..64");
        return r;
    }

    Type parseType() {
        Type ty;
        ty.pos = peek().pos;
        ty.name = expectName("a type").text;
        // enum { a, b, c } (DSL-041). What isn't an identifier, a string
        // or a dotted name, is kept as written for evaluation to name.
        if (ty.name == "enum" && at(Tok::lbrace) && !peek().newline_before) {
            next();
            ty.is_enum = true;
            while (!at(Tok::rbrace)) {
                EnumName n;
                n.pos = peek().pos;
                if (at(Tok::string)) {
                    n.text = next().text;
                    n.quoted = true;
                } else {
                    if (!at(Tok::ident) && !at(Tok::integer)) expected("a name of the enum type, as in enum { debug, release }");
                    n.text = next().text;
                    while (at(Tok::dot) && !peek().newline_before) {
                        next();
                        if (!at(Tok::ident) && !at(Tok::integer)) expected("a name after \".\"");
                        n.text += "." + next().text;
                    }
                }
                ty.names.push_back(std::move(n));
                if (!at(Tok::comma)) break;
                next();
            }
            expect(Tok::rbrace, "\"}\" after the names of the enum type");
        }
        if (at(Tok::lt)) {
            next();
            ty.args.push_back(parseType());
            while (at(Tok::comma)) {
                next();
                ty.args.push_back(parseType());
            }
            expect(Tok::gt);
        }
        // T?: an optional type (DSL-033).
        if (at(Tok::question) && !peek().newline_before) {
            next();
            ty.optional = true;
        }
        return ty;
    }

    Stmt parseUse() {
        Stmt s;
        s.kind = Stmt::Kind::use;
        s.pos = next().pos;  // use
        // use final preset.<name> (DSL-020).
        if (atWord("final") && peek(1).kind == Tok::ident && !peek(1).newline_before && !peek().newline_before) {
            next();
            s.final_ = true;
        }
        s.target.push_back(expectName("what to use, such as rule.cxx.library").text);
        while (at(Tok::dot) && !peek().newline_before) {
            next();
            s.target.push_back(expectName("a name after \".\"").text);
        }
        if (s.final_ && (s.target.size() < 2 || s.target[0] != "preset")) {
            std::string what;
            for (std::size_t k = 0; k < s.target.size(); ++k) what += (k ? "." : "") + s.target[k];
            fail(s.pos, std::format("only a preset can be final, as use final preset.abi, not use final {}", what));
        }
        if (at(Tok::lbrace)) s.body = parseBody("use");
        return s;
    }

    // let <name> = <value> and let <name>: <type> = <value> (DSL-029). A
    // let stands in a block that holds statements of a task, a rule, a
    // preset, a component or a class; not at the top level of a file, in
    // jolt.workspace, or in a resources, host, syslib or toolchain block.
    Stmt parseLet() {
        Stmt s;
        s.kind = Stmt::Kind::let_;
        s.pos = next().pos;  // let
        static const std::set<std::string> outside = {"resources", "host", "syslib", "toolchain", "workspace", "config", "exec"};
        bool misplaced = ctx_.empty() || kind_ == FileKind::workspace;
        for (const auto& c : ctx_) misplaced = misplaced || outside.contains(c);
        if (misplaced) {
            fail(s.pos, "a let isn't allowed here: a local stands in the body of a task, an override, a preset, a component, a class or a rule, "
                        "or in a block inside one, and not at the top level of a file, in jolt.workspace, or in a resources, host, syslib or "
                        "toolchain block");
        }
        s.name = parseDottedText("the name of the local, as let version = \"1.2.3\"");
        if (at(Tok::colon) && !peek().newline_before) {
            next();
            s.type = parseType();
        }
        expect(Tok::assign, "\"=\" and the local's value");
        s.value = parseExpr(true);
        return s;
    }

    // inherit none | inherit [a, b] in a use block (DSL-008).
    Stmt parseInherit() {
        Stmt s;
        s.kind = Stmt::Kind::inherit;
        s.pos = next().pos;  // inherit
        if (ctx_.empty() || ctx_.back() != "use") fail(s.pos, "\"inherit\" belongs in a rule's use block, as use rule.cxx.library { inherit none }");
        if (atWord("none") && !peek().newline_before) {
            next();
            return s;
        }
        if (!at(Tok::lbracket) || peek().newline_before) expected("\"none\" or a list of names, as inherit [std, warnings]");
        next();
        std::vector<std::string> names;
        while (!at(Tok::rbracket)) {
            names.push_back(expectName("the name of a use to inherit from").text);
            if (!at(Tok::comma)) break;
            next();
        }
        expect(Tok::rbracket);
        s.names = std::move(names);
        return s;
    }

    Stmt parseTool() {
        Stmt s;
        s.kind = Stmt::Kind::tool;
        s.pos = next().pos;  // tool
        s.name = expectName("the name of the tool").text;
        expect(Tok::assign);
        expectWord("task");
        s.value = parseExpr(true);
        return s;
    }

    Stmt parseProvides() {
        Stmt s;
        s.kind = Stmt::Kind::provides;
        s.pos = next().pos;  // provide or provides
        s.name = parseDottedText("the name of the list it adds to");
        if (!at(Tok::assign) && !at(Tok::plus_assign)) expected("\"=\" or \"+=\"");
        s.op = next().kind == Tok::assign ? "=" : "+=";
        s.value = parseExpr(true);
        return s;
    }

    Stmt parseForEach() {
        Stmt s;
        s.kind = Stmt::Kind::for_each;
        s.pos = next().pos;  // for
        expectWord("each");
        s.name = expectName("the name of the loop variable").text;
        expectWord("in");
        s.value = parseExpr(false);
        s.body = parseBody();
        return s;
    }

    Stmt parseSwitch() {
        Stmt s;
        s.kind = Stmt::Kind::switch_;
        s.pos = next().pos;  // switch
        s.value = parseExpr(false);
        std::size_t open = i_;
        expect(Tok::lbrace);
        Body holder;
        holder.open_trailing = trailingOf(open);
        while (!at(Tok::rbrace)) {
            if (at(Tok::eof)) expected(Describe(Tok::rbrace));
            if (!peek().newline_before) fail(peek().pos, "each case needs its own line");
            std::size_t start = i_;
            SwitchCase c;
            c.pos = peek().pos;
            if (atWord("default")) {
                next();
                c.is_default = true;
            } else if (atWord("case")) {
                next();
                c.values.push_back(parseCaseValue());
                while (at(Tok::comma)) {
                    next();
                    c.values.push_back(parseCaseValue());
                }
            } else {
                expected("\"case\" or \"default\"");
            }
            c.body = parseBody();
            c.trivia = leading(start);
            c.trivia.trailing = trailingOf(i_ - 1);
            s.cases.push_back(std::move(c));
        }
        expect(Tok::rbrace);
        return s;
    }

    ExprPtr parseCaseValue() {
        const Token& t = peek();
        if (t.kind == Tok::string) {
            next();
            return parseString(t);
        }
        if (t.kind == Tok::integer) {
            next();
            auto e = makeExpr(Expr::Kind::integer, t.pos);
            e->text = t.text;
            return e;
        }
        if (t.kind == Tok::ident && (t.text == "true" || t.text == "false")) {
            next();
            auto e = makeExpr(Expr::Kind::boolean, t.pos);
            e->text = t.text;
            return e;
        }
        // A name of the subject's enum type (DSL-041 rule 6).
        if (t.kind == Tok::ident && t.text != "none") {
            next();
            auto e = makeExpr(Expr::Kind::name, t.pos);
            e->text = t.text;
            return e;
        }
        expected("a literal value: a string, a number, true or false, or a name of an enum type");
    }

    Stmt parseHost() {
        Stmt s;
        s.kind = Stmt::Kind::host;
        s.pos = next().pos;  // host
        s.name = expectName("the name of the host program").text;
        if (at(Tok::lbrace)) s.body = parseBody("host");
        return s;
    }

    // ---- expressions

    // allow_braces: whether a "{" after a name binds parameters, as in
    // lib { debug = true }. It doesn't where a block's body follows, as in
    // switch x { ... } and for each p in ps { ... }.
    ExprPtr parseExpr(bool allow_braces) {
        auto c = parseCoalesce(allow_braces);
        if (at(Tok::question)) {
            Pos p = next().pos;
            auto e = makeExpr(Expr::Kind::conditional, p);
            e->args.push_back(std::move(c));
            e->args.push_back(parseExpr(allow_braces));
            expect(Tok::colon, "\":\" and the value when the condition is false");
            e->args.push_back(parseExpr(allow_braces));
            e->pos = e->args[0]->pos;
            return e;
        }
        return c;
    }

    ExprPtr binary(std::string op, ExprPtr l, ExprPtr r) {
        auto e = makeExpr(Expr::Kind::binary, l->pos);
        e->op = std::move(op);
        e->args.push_back(std::move(l));
        e->args.push_back(std::move(r));
        return e;
    }

    // x ?? y (DSL-033): looser than ||, tighter than a condition, and
    // right-associative, so a ?? b ?? c is a ?? (b ?? c).
    ExprPtr parseCoalesce(bool b) {
        auto l = parseOr(b);
        if (at(Tok::coalesce)) {
            Pos p = next().pos;
            l = binary("??", std::move(l), parseCoalesce(b));
            l->op_pos = p;
        }
        return l;
    }

    ExprPtr parseOr(bool b) {
        auto l = parseAnd(b);
        while (at(Tok::or_)) {
            next();
            l = binary("||", std::move(l), parseAnd(b));
        }
        return l;
    }

    ExprPtr parseAnd(bool b) {
        auto l = parseEq(b);
        while (at(Tok::and_)) {
            next();
            l = binary("&&", std::move(l), parseEq(b));
        }
        return l;
    }

    ExprPtr parseEq(bool b) {
        auto l = parseIn(b);
        while (at(Tok::eq) || at(Tok::ne)) {
            std::string op = next().kind == Tok::eq ? "==" : "!=";
            l = binary(op, std::move(l), parseIn(b));
        }
        return l;
    }

    ExprPtr parseIn(bool b) {
        auto l = parseAdd(b);
        if (atWord("in") && !peek().newline_before) {
            next();
            l = binary("in", std::move(l), parseAdd(b));
        }
        return l;
    }

    ExprPtr parseAdd(bool b) {
        auto l = parseAs(b);
        while (at(Tok::plus)) {
            Pos p = next().pos;
            l = binary("+", std::move(l), parseAs(b));
            l->op_pos = p;
        }
        return l;
    }

    // <source> as "<dest>" (DSL-037): tighter than +, looser than /, and
    // as a contextual word it reserves no name.
    ExprPtr parseAs(bool b) {
        auto l = parseSlash(b);
        if (atWord("as") && !peek().newline_before) {
            Pos p = next().pos;
            l = binary("as", std::move(l), parseSlash(b));
            l->op_pos = p;
        }
        return l;
    }

    // The path operator p / s (DSL-002): left to right, tighter than +.
    ExprPtr parseSlash(bool b) {
        auto l = parseUnary(b);
        while (at(Tok::slash)) {
            Pos p = next().pos;
            l = binary("/", std::move(l), parseUnary(b));
            l->op_pos = p;
        }
        return l;
    }

    ExprPtr parseUnary(bool b) {
        if (at(Tok::not_)) {
            Pos p = next().pos;
            auto e = makeExpr(Expr::Kind::not_, p);
            e->args.push_back(parseUnary(b));
            return e;
        }
        return parsePostfix(b);
    }

    ExprPtr parsePostfix(bool allow_braces) {
        if (at(Tok::dotdot)) fail(peek().pos, RangeOnlyInParamMessage);
        auto e = parsePrimary(allow_braces);
        for (;;) {
            // The language has no ranges in expressions (DSL-043 rule 3).
            if (at(Tok::dotdot) && !peek().newline_before) fail(peek().pos, RangeOnlyInParamMessage);
            if (at(Tok::dot) && !peek().newline_before) {
                Pos p = next().pos;
                const Token& m = expectName("a name after \".\"");
                auto mem = makeExpr(Expr::Kind::member, p);
                mem->text = m.text;
                // A pattern in a task's name, as ${name}.${d.name} in requires (DSL-038).
                if (m.text.find("${") != std::string::npos) mem->parts = parseTemplate(m.text, m.pos, false);
                mem->args.push_back(std::move(e));
                e = std::move(mem);
            } else if (at(Tok::lparen) && !peek().newline_before) {
                Pos p = next().pos;
                auto call = makeExpr(Expr::Kind::call, p);
                call->args.push_back(std::move(e));
                // An argument, or a named one, name = value, as strip in
                // outputs("html/", strip = 1) (DSL-037), after the others.
                auto argument = [&] {
                    if (at(Tok::ident) && peek(1).kind == Tok::assign) {
                        Entry en;
                        en.pos = peek().pos;
                        en.key = en.raw_key = next().text;
                        next();  // =
                        en.value = parseExpr(true);
                        call->entries.push_back(std::move(en));
                        return;
                    }
                    if (!call->entries.empty()) fail(peek().pos, "an argument without a name comes before the named ones, as in outputs(\"lib/\", strip = 1)");
                    call->args.push_back(parseExpr(true));
                };
                if (!at(Tok::rparen)) {
                    argument();
                    while (at(Tok::comma)) {
                        next();
                        if (at(Tok::rparen)) break;
                        argument();
                    }
                }
                expect(Tok::rparen, "\",\" or \")\"");
                e = std::move(call);
            } else if (at(Tok::at) && !peek().newline_before &&
                       (e->kind == Expr::Kind::name || e->kind == Expr::Kind::member)) {
                // A task in a configuration: firmware@cortex-m4-gcc, protoc@exec (DSL-007).
                Pos p = next().pos;
                auto cfg = makeExpr(Expr::Kind::at_config, p);
                cfg->text = parseDottedText("the name of a configuration after \"@\"");
                cfg->args.push_back(std::move(e));
                e = std::move(cfg);
            } else if (allow_braces && at(Tok::lbrace) && !peek().newline_before &&
                       (e->kind == Expr::Kind::name || e->kind == Expr::Kind::member || e->kind == Expr::Kind::at_config)) {
                Pos p = peek().pos;
                auto bind = makeExpr(Expr::Kind::binding, p);
                bind->args.push_back(std::move(e));
                parseEntries(*bind, Tok::lbrace, Tok::rbrace);
                e = std::move(bind);
            } else if (at(Tok::lbracket) && !peek().newline_before) {
                // An index, as xs[0] or m["key"] (DSL-003).
                Pos p = next().pos;
                auto idx = makeExpr(Expr::Kind::index, p);
                idx->args.push_back(std::move(e));
                idx->args.push_back(parseExpr(true));
                expect(Tok::rbracket, "\"]\" after the index");
                e = std::move(idx);
            } else {
                return e;
            }
        }
    }

    ExprPtr parsePrimary(bool allow_braces) {
        const Token& t = peek();
        switch (t.kind) {
        case Tok::integer: {
            next();
            if (at(Tok::ident) && !peek().newline_before && isUnit(peek().text)) {
                auto e = makeExpr(Expr::Kind::quantity, t.pos);
                e->text = t.text;
                e->unit = next().text;
                return e;
            }
            auto e = makeExpr(Expr::Kind::integer, t.pos);
            e->text = t.text;
            return e;
        }
        case Tok::string:
            next();
            return parseString(t);
        case Tok::ident: {
            if (t.text == "true" || t.text == "false") {
                next();
                auto e = makeExpr(Expr::Kind::boolean, t.pos);
                e->text = t.text;
                return e;
            }
            // The literal none (DSL-033).
            if (t.text == "none") {
                next();
                auto e = makeExpr(Expr::Kind::none_, t.pos);
                e->text = t.text;
                return e;
            }
            if (t.text == "private" && peek(1).kind == Tok::ident && !peek(1).newline_before) {
                next();
                auto e = makeExpr(Expr::Kind::private_, t.pos);
                e->args.push_back(parsePostfix(allow_braces));
                return e;
            }
            // task <task>[@<config>]: the program of a task, as a tool
            // param's value (DSL-008).
            if (t.text == "task" && peek(1).kind == Tok::ident && !peek(1).newline_before) {
                next();
                auto e = makeExpr(Expr::Kind::task_ref, t.pos);
                e->args.push_back(parsePostfix(false));
                return e;
            }
            next();
            return makeName(t);
        }
        case Tok::lbracket:
            return parseList();
        case Tok::lbrace: {
            if (peek(1).kind == Tok::ident && peek(1).text == "for") return parseMapComprehension();
            auto e = makeExpr(Expr::Kind::map, t.pos);
            parseEntries(*e, Tok::lbrace, Tok::rbrace, true);
            return e;
        }
        case Tok::lparen: {
            next();
            auto e = makeExpr(Expr::Kind::paren, t.pos);
            e->args.push_back(parseExpr(true));
            expect(Tok::rparen);
            return e;
        }
        default:
            expected("an expression");
        }
    }

    // {for x in xs if cond: key = value} (DSL-003).
    ExprPtr parseMapComprehension() {
        const Token& open = next();  // {
        auto e = makeExpr(Expr::Kind::map_comprehension, open.pos);
        next();  // for
        e->text = expectName("the name of the loop variable").text;
        expectWord("in");
        e->args.push_back(parseOr(true));
        if (atWord("if")) {
            next();
            e->args.push_back(parseOr(true));
        } else {
            e->args.push_back(nullptr);
        }
        expect(Tok::colon, "\":\" and the key = value of each element");
        e->args.push_back(parseOr(true));
        expect(Tok::assign, "\"=\" after the key");
        e->args.push_back(parseExpr(true));
        expect(Tok::rbrace);
        return e;
    }

    ExprPtr parseList() {
        const Token& open = next();  // [
        auto e = makeExpr(Expr::Kind::list, open.pos);
        e->multiline = peek().newline_before;
        if (atWord("for")) {
            e->kind = Expr::Kind::comprehension;
            next();
            e->text = expectName("the name of the loop variable").text;
            expectWord("in");
            e->args.push_back(parseOr(true));
            if (atWord("if")) {
                next();
                e->args.push_back(parseOr(true));
            } else {
                e->args.push_back(nullptr);
            }
            expect(Tok::colon, "\":\" and the value of each element");
            e->args.push_back(parseExpr(true));
            expect(Tok::rbracket);
            return e;
        }
        while (!at(Tok::rbracket)) {
            std::size_t start = i_;
            e->args.push_back(parseExpr(true));
            Trivia tr = leading(start);
            if (at(Tok::comma)) {
                next();
                tr.trailing = trailingOf(i_ - 1);
            } else {
                tr.trailing = trailingOf(i_ - 1);
                e->item_trivia.push_back(std::move(tr));
                break;
            }
            e->item_trivia.push_back(std::move(tr));
        }
        e->closing = leading(i_);
        expect(Tok::rbracket, "\",\" or \"]\"");
        return e;
    }

    // { key = value, ... } or [key = value, ...]. In a map literal, a key
    // is never interpolated, and a key written as a string has the escapes
    // of any string (DSL-001).
    void parseEntries(Expr& e, Tok open, Tok close, bool map_literal = false) {
        expect(open);
        e.multiline = peek().newline_before;
        while (!at(close)) {
            std::size_t start = i_;
            Entry en;
            en.pos = peek().pos;
            if (at(Tok::ident)) {
                en.key = next().text;
                if (map_literal && en.key.find("${") != std::string::npos) computedKey(en.pos);
            } else if (at(Tok::string)) {
                const Token& t = next();
                en.raw_key = t.text;
                en.key_is_string = true;
                Pos content = t.pos;
                ++content.col;  // the opening quote
                for (const auto& part : parseTemplate(t.text, content, true)) {
                    if (part.expr) {
                        if (map_literal) computedKey(en.pos);
                        en.key = t.text;  // a binding's key, as written
                        break;
                    }
                    en.key += part.text;
                }
            } else {
                expected(std::format("a key or {}", Describe(close)));
            }
            expect(Tok::assign, std::format("\"=\" after \"{}\"", en.key));
            en.value = parseExpr(true);
            en.trivia = leading(start);
            bool more = at(Tok::comma);
            if (more) next();
            en.trivia.trailing = trailingOf(i_ - 1);
            e.entries.push_back(std::move(en));
            if (!more) break;
        }
        e.closing = leading(i_);
        expect(close, std::format("\",\" or {}", Describe(close)));
    }

    // A map literal's key that holds ${...} (DSL-001).
    [[noreturn]] void computedKey(Pos pos) {
        fail(pos, "a map literal's key is never interpolated: a key computed from a value is written with a map comprehension, "
                  "{for x in xs: key = value}");
    }

    // ---- strings and name patterns

    ExprPtr makeName(const Token& t) {
        auto e = makeExpr(Expr::Kind::name, t.pos);
        e->text = t.text;
        if (t.text.find("${") != std::string::npos) e->parts = parseTemplate(t.text, t.pos, false);
        return e;
    }

    ExprPtr parseString(const Token& t) {
        auto e = makeExpr(Expr::Kind::string, t.pos);
        e->raw = t.text;
        Pos content = t.pos;
        ++content.col;  // the opening quote
        e->parts = parseTemplate(t.text, content, true);
        return e;
    }

    // Splits text (on one line, starting at pos) into literal text and
    // ${...} expressions. In strings, \", \\, \n, \t and \$ are escapes.
    std::vector<TemplatePart> parseTemplate(std::string_view s, Pos pos, bool escapes) {
        std::vector<TemplatePart> parts;
        std::string lit;
        auto flush = [&] {
            if (!lit.empty()) {
                parts.push_back(TemplatePart{std::move(lit), nullptr});
                lit.clear();
            }
        };
        auto at = [&](std::size_t k) { return Pos{pos.line, pos.col + static_cast<int>(k)}; };
        for (std::size_t k = 0; k < s.size();) {
            char c = s[k];
            if (escapes && c == '\\') {
                char d = k + 1 < s.size() ? s[k + 1] : '\0';
                switch (d) {
                case '"': lit += '"'; break;
                case '\\': lit += '\\'; break;
                case 'n': lit += '\n'; break;
                case 't': lit += '\t'; break;
                case '$': lit += '$'; break;
                default: fail(at(k), std::format("unknown escape \"\\{}\": expected \\\", \\\\, \\n, \\t or \\$", d));
                }
                k += 2;
                continue;
            }
            if (c == '$' && k + 1 < s.size() && s[k + 1] == '{') {
                std::size_t end = matchingBrace(s, k + 2);
                flush();
                std::string_view inner = s.substr(k + 2, end - (k + 2));
                LexResult lr = Lex(inner, at(k + 2));
                if (lr.error) fail(lr.error->first, lr.error->second);
                Parser sub(std::move(lr.tokens));
                parts.push_back(TemplatePart{{}, sub.ParseWholeExpr()});
                k = end + 1;
                continue;
            }
            lit += c;
            ++k;
        }
        flush();
        return parts;
    }

    // The index of the "}" that ends the ${...} whose content starts at k.
    // The lexer has already checked that it exists.
    static std::size_t matchingBrace(std::string_view s, std::size_t k) {
        int depth = 1;
        bool in_string = false;
        for (; k < s.size(); ++k) {
            char c = s[k];
            if (in_string) {
                if (c == '\\') ++k;
                else if (c == '"') in_string = false;
                continue;
            }
            if (c == '"') in_string = true;
            else if (c == '{') ++depth;
            else if (c == '}' && --depth == 0) return k;
        }
        return s.size();
    }
};

// A jolt.build file may contain task, component, preset and override
// blocks only (DSL-001, DSL-020, DSL-028).
std::optional<SyntaxError> checkBuildFile(const File& f) {
    for (const auto& s : f.stmts) {
        if (s.kind == Stmt::Kind::block && (s.keyword == "task" || s.keyword == "component" || s.keyword == "preset" || s.keyword == "override")) {
            continue;
        }
        std::string msg;
        if (s.kind == Stmt::Kind::block && s.keyword == "rule") {
            msg = "rules belong in a .rules file, not in a jolt.build file";
        } else if (s.kind == Stmt::Kind::block && s.keyword == "class") {
            msg = "classes belong in a .classes file, not in a jolt.build file";
        } else {
            msg = "a jolt.build file may contain only task, component, preset and override blocks";
        }
        return SyntaxError{f.path, s.pos, msg};
    }
    return std::nullopt;
}

}  // namespace

ParseResult Parse(const SourceFile& src) {
    ParseResult r;
    LexResult lr = Lex(src.text);
    if (lr.error) {
        r.error = SyntaxError{src.path, lr.error->first, lr.error->second};
        return r;
    }
    try {
        Parser p(std::move(lr.tokens));
        File f = p.ParseFile(src);
        if (f.kind == FileKind::build) {
            if (auto err = checkBuildFile(f)) {
                r.error = std::move(err);
                return r;
            }
        }
        r.file = std::move(f);
    } catch (const ParseError& e) {
        r.error = SyntaxError{src.path, e.pos, e.message};
    }
    return r;
}

}  // namespace jolt::dsl
