#include "dsl/format.hpp"

#include "dsl/parser.hpp"

#include <format>

namespace jolt::dsl {

namespace {

std::string indentOf(int level) { return std::string(static_cast<std::size_t>(level) * 2, ' '); }

std::string comment(const Comment& c) { return "#" + c.text; }

std::string joined(const std::vector<std::string>& parts) {
    std::string s;
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k) s += ".";
        s += parts[k];
    }
    return s;
}

// enum { a, b, c } (DSL-041 rule 12): a space inside each brace, as maps
// have; a type without names is enum {}.
std::string enumText(const Type& t) {
    std::string s = "enum {";
    for (std::size_t k = 0; k < t.names.size(); ++k) {
        s += k ? ", " : " ";
        s += t.names[k].quoted ? "\"" + t.names[k].text + "\"" : t.names[k].text;
    }
    return s + (t.names.empty() ? "}" : " }") + (t.optional ? "?" : "");
}

// The ? of an optional type directly after it, path? (DSL-033).
std::string typeText(const Type& t) {
    if (t.is_enum) return enumText(t);
    if (t.args.empty()) return t.name + (t.optional ? "?" : "");
    std::string s = t.name + "<";
    for (std::size_t k = 0; k < t.args.size(); ++k) {
        if (k) s += ", ";
        s += typeText(t.args[k]);
    }
    return s + ">" + (t.optional ? "?" : "");
}

class Formatter {
public:
    std::string Expression(const Expr& e) { return expr(e, 0); }
    std::string FormatFile(const File& f) {
        stmts(f.stmts, 0, /*top=*/true);
        closingComments(f.closing, 0, !f.stmts.empty());
        // Exactly one newline at the end, none at the start.
        while (!out_.empty() && out_.back() == '\n') out_.pop_back();
        std::size_t start = out_.find_first_not_of('\n');
        out_ = start == std::string::npos ? std::string() : out_.substr(start);
        if (!out_.empty()) out_ += '\n';
        return out_;
    }

private:
    std::string out_;

    void line(int level, const std::string& text) { out_ += indentOf(level) + text + "\n"; }

    void leadingTrivia(const Trivia& tr, int level, bool first) {
        bool blank = tr.blank_before && !first;
        for (const auto& c : tr.comments) {
            if ((c.blank_before && !first) || blank) out_ += "\n";
            blank = false;
            line(level, comment(c));
            first = false;
        }
        if (blank || tr.blank_after_comments) out_ += "\n";
    }

    void closingComments(const Trivia& tr, int level, bool after_stmts) {
        bool first = !after_stmts;
        for (const auto& c : tr.comments) {
            if (c.blank_before && !first) out_ += "\n";
            line(level, comment(c));
            first = false;
        }
        // A blank line before a closing brace or the end of the file isn't kept.
    }

    static bool isAssign(const Stmt& s) { return s.kind == Stmt::Kind::assign; }

    // What an assignment assigns to, with its type if it declares one, as
    // incpaths: list<path> in a rule's export block (DSL-009).
    static std::string lhs(const Stmt& s) {
        std::string t = joined(s.target);
        if (!s.type.name.empty()) t += ": " + typeText(s.type);
        return t;
    }

    // Statements of one block, with runs of assignments aligned on "=".
    void stmts(const std::vector<Stmt>& list, int level, bool top) {
        (void)top;
        std::size_t k = 0;
        while (k < list.size()) {
            // A run: consecutive assignments, none after a blank or comment line.
            std::size_t end = k + 1;
            if (isAssign(list[k])) {
                while (end < list.size() && isAssign(list[end]) && !list[end].trivia.blank_before &&
                       list[end].trivia.comments.empty()) {
                    ++end;
                }
            }
            std::size_t width = 0;
            if (isAssign(list[k])) {
                for (std::size_t j = k; j < end; ++j) {
                    width = std::max(width, lhs(list[j]).size() + 1 + list[j].op.size());
                }
            }
            for (std::size_t j = k; j < end; ++j) stmt(list[j], level, j == 0, width);
            k = end;
        }
    }

    // One statement on its own line(s). width aligns an assignment's "=".
    void stmt(const Stmt& s, int level, bool first, std::size_t width) {
        leadingTrivia(s.trivia, level, first);
        std::string head = stmtText(s, level, width);
        std::string tail = s.trivia.trailing ? " " + comment(*s.trivia.trailing) : "";
        out_ += indentOf(level) + head + tail + "\n";
    }

    // A statement's text, starting at the current indentation; lines after
    // its first are indented themselves.
    std::string stmtText(const Stmt& s, int level, std::size_t width) {
        switch (s.kind) {
        case Stmt::Kind::assign: {
            std::string target = lhs(s);
            std::size_t pad = width > target.size() + s.op.size() ? width - target.size() - s.op.size() : 1;
            return target + std::string(pad, ' ') + s.op + " " + expr(*s.value, level);
        }
        case Stmt::Kind::block: {
            std::string head = s.abstract_ ? "abstract " + s.keyword : s.keyword;  // DSL-019
            if (!s.name.empty()) head += " " + s.name;  // override task <task> (DSL-028)
            if (s.label) head += (head.empty() ? "" : " ") + expr(*s.label, level);  // "<host>" { ... } (DOWNLOAD-003)
            if (s.base) head += " : " + expr(*s.base, level);
            if (s.session) head += " session";  // ENGINE-016
            return head + " " + body(*s.body, level);
        }
        case Stmt::Kind::param: {
            std::string t = "param " + s.name + ": " + typeText(s.type);
            if (s.address) t += " from " + *s.address;
            if (s.allowed) t += " in " + expr(*s.allowed, level);
            if (s.range) t += " in " + s.range->Text();  // DSL-043
            if (s.value) t += " = " + expr(*s.value, level);
            if (s.per_file) t += " per_file";
            return t;
        }
        case Stmt::Kind::use:
            return (s.result.empty() ? "" : s.result + " = ") + (s.final_ ? "use final " : "use ") + joined(s.target) + (s.body ? " " + body(*s.body, level) : "");
        case Stmt::Kind::let_:
            // A let line isn't an assignment line: it isn't padded (DSL-029).
            return "let " + s.name + (s.type.name.empty() ? "" : ": " + typeText(s.type)) + " = " + expr(*s.value, level);
        case Stmt::Kind::tool:
            return "tool " + s.name + " = task " + expr(*s.value, level);
        case Stmt::Kind::provides:
            return "provide " + s.name + " " + s.op + " " + expr(*s.value, level);
        case Stmt::Kind::for_each:
            return "for each " + s.name + " in " + expr(*s.value, level) + " " + body(*s.body, level);
        case Stmt::Kind::inherit: {
            if (!s.names) return "inherit none";
            std::string t = "inherit [";
            for (std::size_t k = 0; k < s.names->size(); ++k) t += (k ? ", " : "") + (*s.names)[k];
            return t + "]";
        }
        case Stmt::Kind::host:
            return "host " + s.name + (s.body ? " " + body(*s.body, level) : "");
        case Stmt::Kind::switch_: {
            std::string t = "switch " + expr(*s.value, level) + " {\n";
            Formatter inner;
            for (std::size_t k = 0; k < s.cases.size(); ++k) {
                const auto& c = s.cases[k];
                inner.leadingTrivia(c.trivia, level + 1, k == 0);
                std::string head;
                if (c.is_default) {
                    head = "default";
                } else {
                    head = "case ";
                    for (std::size_t v = 0; v < c.values.size(); ++v) {
                        if (v) head += ", ";
                        head += expr(*c.values[v], level + 1);
                    }
                }
                std::string tail = c.trivia.trailing ? " " + comment(*c.trivia.trailing) : "";
                inner.out_ += indentOf(level + 1) + head + " " + inner.body(c.body, level + 1) + tail + "\n";
            }
            return t + inner.out_ + indentOf(level) + "}";
        }
        }
        return {};
    }

    // { ... } of a block at level: on one line if it was written so and holds
    // one statement, otherwise one statement per line.
    std::string body(const Body& b, int level) {
        if (b.one_line && b.stmts.size() == 1 && !b.open_trailing && b.closing.comments.empty() &&
            b.stmts[0].trivia.comments.empty() && !b.stmts[0].trivia.trailing) {
            return "{ " + stmtText(b.stmts[0], level, 0) + " }";
        }
        Formatter inner;
        inner.stmts(b.stmts, level + 1, false);
        inner.closingComments(b.closing, level + 1, !b.stmts.empty());
        std::string open = b.open_trailing ? "{ " + comment(*b.open_trailing) : "{";
        return open + "\n" + inner.out_ + indentOf(level) + "}";
    }

    // ---- expressions

    std::string expr(const Expr& e, int level) {
        switch (e.kind) {
        case Expr::Kind::integer:
        case Expr::Kind::boolean:
        case Expr::Kind::none_:
        case Expr::Kind::name:
            return e.text;
        case Expr::Kind::quantity:
            return e.text + " " + e.unit;
        case Expr::Kind::string:
            return "\"" + e.raw + "\"";
        case Expr::Kind::member:
            return expr(*e.args[0], level) + "." + e.text;
        case Expr::Kind::call: {
            std::string s = expr(*e.args[0], level) + "(";
            for (std::size_t k = 1; k < e.args.size(); ++k) {
                if (k > 1) s += ", ";
                s += expr(*e.args[k], level);
            }
            // Named arguments, as strip = 1 (DSL-037).
            for (std::size_t k = 0; k < e.entries.size(); ++k) {
                if (k > 0 || e.args.size() > 1) s += ", ";
                s += e.entries[k].key + " = " + expr(*e.entries[k].value, level);
            }
            return s + ")";
        }
        case Expr::Kind::binding:
            return expr(*e.args[0], level) + " " + entries(e, "{", "}", level);
        case Expr::Kind::at_config:
            return expr(*e.args[0], level) + "@" + e.text;
        case Expr::Kind::private_:
            return "private " + expr(*e.args[0], level);
        case Expr::Kind::task_ref:
            return "task " + expr(*e.args[0], level);
        case Expr::Kind::not_:
            return "!" + expr(*e.args[0], level);
        case Expr::Kind::binary:
            return expr(*e.args[0], level) + " " + e.op + " " + expr(*e.args[1], level);
        case Expr::Kind::conditional:
            return expr(*e.args[0], level) + " ? " + expr(*e.args[1], level) + " : " + expr(*e.args[2], level);
        case Expr::Kind::list:
            return list(e, level);
        case Expr::Kind::comprehension: {
            std::string s = "[for " + e.text + " in " + expr(*e.args[0], level);
            if (e.args[1]) s += " if " + expr(*e.args[1], level);
            return s + ": " + expr(*e.args[2], level) + "]";
        }
        case Expr::Kind::map:
            return entries(e, "{", "}", level);
        case Expr::Kind::index:
            return expr(*e.args[0], level) + "[" + expr(*e.args[1], level) + "]";
        case Expr::Kind::map_comprehension: {
            std::string s = "{for " + e.text + " in " + expr(*e.args[0], level);
            if (e.args[1]) s += " if " + expr(*e.args[1], level);
            return s + ": " + expr(*e.args[2], level) + " = " + expr(*e.args[3], level) + "}";
        }
        case Expr::Kind::paren:
            return "(" + expr(*e.args[0], level) + ")";
        case Expr::Kind::python_script:
            return "python " + expr(*e.args[0], level);
        case Expr::Kind::python_code:
            // Python code as written: the canonical format leaves it as it is (DSL-025).
            return "python {" + e.raw + "}";
        }
        return {};
    }

    std::string list(const Expr& e, int level) {
        if (!e.multiline) {
            std::string s = "[";
            for (std::size_t k = 0; k < e.args.size(); ++k) {
                if (k) s += ", ";
                s += expr(*e.args[k], level);
            }
            return s + "]";
        }
        Formatter inner;
        for (std::size_t k = 0; k < e.args.size(); ++k) {
            const Trivia& tr = e.item_trivia[k];
            inner.leadingTrivia(tr, level + 1, k == 0);
            std::string tail = tr.trailing ? " " + comment(*tr.trailing) : "";
            inner.out_ += indentOf(level + 1) + expr(*e.args[k], level + 1) + "," + tail + "\n";
        }
        inner.closingComments(e.closing, level + 1, !e.args.empty());
        return "[\n" + inner.out_ + indentOf(level) + "]";
    }

    // A map or a binding: { k = v, ... }.
    std::string entries(const Expr& e, const char* open, const char* close, int level) {
        bool brace = std::string_view(open) == "{";
        auto entryText = [&](const Entry& en, int lvl) {
            std::string key = en.key_is_string ? "\"" + en.raw_key + "\"" : en.key;
            return key + " = " + expr(*en.value, lvl);
        };
        if (!e.multiline) {
            if (e.entries.empty()) return std::string(open) + close;
            std::string s = open;
            if (brace) s += " ";
            for (std::size_t k = 0; k < e.entries.size(); ++k) {
                if (k) s += ", ";
                s += entryText(e.entries[k], level);
            }
            if (brace) s += " ";
            return s + close;
        }
        Formatter inner;
        for (std::size_t k = 0; k < e.entries.size(); ++k) {
            const Entry& en = e.entries[k];
            inner.leadingTrivia(en.trivia, level + 1, k == 0);
            std::string tail = en.trivia.trailing ? " " + comment(*en.trivia.trailing) : "";
            inner.out_ += indentOf(level + 1) + entryText(en, level + 1) + "," + tail + "\n";
        }
        inner.closingComments(e.closing, level + 1, !e.entries.empty());
        return std::string(open) + "\n" + inner.out_ + indentOf(level) + close;
    }
};

}  // namespace

std::variant<std::string, SyntaxError> Format(const File& f) {
    if (!f.stray.empty()) {
        return SyntaxError{f.path, f.stray.front().pos,
                           "jolt fmt can't keep a comment here, inside a statement; move it to a line of its own "
                           "before the statement"};
    }
    return Formatter().FormatFile(f);
}

std::string FormatExpr(const Expr& e) { return Formatter().Expression(e); }

std::string FormatType(const Type& t) { return typeText(t); }

std::variant<std::string, SyntaxError> Format(const SourceFile& src) {
    ParseResult r = Parse(src);
    if (r.error) return *r.error;
    return Format(*r.file);
}

std::optional<SyntaxError> CheckFormat(const SourceFile& src) {
    auto res = Format(src);
    if (auto* err = std::get_if<SyntaxError>(&res)) return *err;
    const std::string& want = std::get<std::string>(res);
    if (want == src.text) return std::nullopt;
    // The first line that differs.
    int lineNo = 1;
    std::size_t k = 0;
    for (; k < want.size() && k < src.text.size() && want[k] == src.text[k]; ++k) {
        if (want[k] == '\n') ++lineNo;
    }
    return SyntaxError{src.path, Pos{lineNo, 1}, "not in canonical format: run \"jolt fmt\""};
}

}  // namespace jolt::dsl
