#include "dsl/ast.hpp"

#include <format>

namespace jolt::dsl {

namespace {

// enum { a, b, c } (DSL-041 rule 12): a space inside each brace, as maps
// have; a type without names is enum {}.
std::string dumpEnum(const Type& t) {
    std::string s = "enum {";
    for (std::size_t k = 0; k < t.names.size(); ++k) {
        s += k ? ", " : " ";
        s += t.names[k].quoted ? "\"" + t.names[k].text + "\"" : t.names[k].text;
    }
    return s + (t.names.empty() ? "}" : " }") + (t.optional ? "?" : "");
}

std::string dumpType(const Type& t) {
    if (t.is_enum) return dumpEnum(t);
    if (t.args.empty()) return t.name + (t.optional ? "?" : "");
    std::string s = t.name + "<";
    for (std::size_t k = 0; k < t.args.size(); ++k) {
        if (k) s += ", ";
        s += dumpType(t.args[k]);
    }
    return s + ">" + (t.optional ? "?" : "");
}

std::string dumpEntries(const std::vector<Entry>& es) {
    std::string s;
    for (const auto& e : es) {
        s += std::format(" ({} {})", e.key_is_string ? "\"" + e.raw_key + "\"" : e.key, Dump(*e.value));
    }
    return s;
}

std::string dumpStmt(const Stmt& s);

std::string dumpBody(const Body& b) {
    std::string out;
    for (const auto& st : b.stmts) out += " " + dumpStmt(st);
    return out;
}

std::string joined(const std::vector<std::string>& parts) {
    std::string s;
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k) s += ".";
        s += parts[k];
    }
    return s;
}

std::string dumpStmt(const Stmt& s) {
    switch (s.kind) {
    case Stmt::Kind::assign:
        return std::format("({} {} {})", s.op, joined(s.target), Dump(*s.value));
    case Stmt::Kind::block:
        return std::format("({}{}{}{}{}{}{})", s.abstract_ ? "abstract " : "", s.keyword, s.name.empty() ? "" : " " + s.name, s.label ? " " + Dump(*s.label) : "",
                           s.base ? " : " + Dump(*s.base) : "", s.session ? " session" : "", dumpBody(*s.body));
    case Stmt::Kind::param: {
        std::string out = std::format("(param {} {}", s.name, dumpType(s.type));
        if (s.address) out += " from " + *s.address;
        if (s.allowed) out += " in " + Dump(*s.allowed);
        if (s.range) out += " in " + s.range->Text();
        if (s.value) out += " = " + Dump(*s.value);
        if (s.per_file) out += " per_file";
        return out + ")";
    }
    case Stmt::Kind::use:
        return std::format("(use {}{}{}{})", s.final_ ? "final " : "", s.result.empty() ? "" : s.result + " ", joined(s.target), s.body ? dumpBody(*s.body) : "");
    case Stmt::Kind::tool:
        return std::format("(tool {} {})", s.name, Dump(*s.value));
    case Stmt::Kind::provides:
        return std::format("(provide {} {} {})", s.name, s.op, Dump(*s.value));
    case Stmt::Kind::for_each:
        return std::format("(for {} {}{})", s.name, Dump(*s.value), dumpBody(*s.body));
    case Stmt::Kind::switch_: {
        std::string out = "(switch " + Dump(*s.value);
        for (const auto& c : s.cases) {
            out += c.is_default ? " (default" : " (case";
            for (const auto& v : c.values) out += " " + Dump(*v);
            out += dumpBody(c.body) + ")";
        }
        return out + ")";
    }
    case Stmt::Kind::inherit: {
        if (!s.names) return "(inherit none)";
        std::string out = "(inherit";
        for (const auto& n : *s.names) out += " " + n;
        return out + ")";
    }
    case Stmt::Kind::host:
        return std::format("(host {}{})", s.name, s.body ? dumpBody(*s.body) : "");
    case Stmt::Kind::let_:
        return std::format("(let {}{} {})", s.name, s.type.name.empty() ? "" : " " + dumpType(s.type), Dump(*s.value));
    }
    return "?";
}

}  // namespace

std::string Dump(const Expr& e) {
    auto arg = [&](std::size_t k) { return e.args[k] ? Dump(*e.args[k]) : std::string("-"); };
    switch (e.kind) {
    case Expr::Kind::integer:
    case Expr::Kind::boolean:
    case Expr::Kind::none_:
    case Expr::Kind::name:
        return e.text;
    case Expr::Kind::quantity:
        return std::format("(qty {} {})", e.text, e.unit);
    case Expr::Kind::string:
        return "\"" + e.raw + "\"";
    case Expr::Kind::member:
        return std::format("(. {} {})", arg(0), e.text);
    case Expr::Kind::call: {
        std::string s = "(call " + arg(0);
        for (std::size_t k = 1; k < e.args.size(); ++k) s += " " + arg(k);
        return s + dumpEntries(e.entries) + ")";
    }
    case Expr::Kind::binding:
        return "(bind " + arg(0) + dumpEntries(e.entries) + ")";
    case Expr::Kind::at_config:
        return "(at " + arg(0) + " " + e.text + ")";
    case Expr::Kind::private_:
        return "(private " + arg(0) + ")";
    case Expr::Kind::task_ref:
        return "(task " + arg(0) + ")";
    case Expr::Kind::not_:
        return "(! " + arg(0) + ")";
    case Expr::Kind::binary:
        return std::format("({} {} {})", e.op, arg(0), arg(1));
    case Expr::Kind::conditional:
        return std::format("(? {} {} {})", arg(0), arg(1), arg(2));
    case Expr::Kind::list: {
        std::string s = "(list";
        for (std::size_t k = 0; k < e.args.size(); ++k) s += " " + arg(k);
        return s + ")";
    }
    case Expr::Kind::comprehension:
        return std::format("(for {} {} {} {})", e.text, arg(0), arg(1), arg(2));
    case Expr::Kind::map:
        return "(map" + dumpEntries(e.entries) + ")";
    case Expr::Kind::index:
        return std::format("(index {} {})", arg(0), arg(1));
    case Expr::Kind::map_comprehension:
        return std::format("(mapfor {} {} {} {} {})", e.text, arg(0), arg(1), arg(2), arg(3));
    case Expr::Kind::paren:
        return "(paren " + arg(0) + ")";
    case Expr::Kind::python_script:
        return "(python " + arg(0) + ")";
    case Expr::Kind::python_code: {
        std::string code;
        for (const auto& l : DedentPython(e.raw)) code += (code.empty() ? "" : "\\n") + l;
        return "(python-code \"" + code + "\")";
    }
    }
    return "?";
}

std::string Dump(const File& f) {
    std::string out;
    for (std::size_t k = 0; k < f.stmts.size(); ++k) {
        if (k) out += "\n";
        out += dumpStmt(f.stmts[k]);
    }
    return out;
}

std::string DottedName(const Expr& e) {
    if (e.kind == Expr::Kind::name && e.parts.empty()) return e.text;
    if (e.kind == Expr::Kind::member) {
        std::string base = DottedName(*e.args[0]);
        return base.empty() ? base : base + "." + e.text;
    }
    return {};
}

}  // namespace jolt::dsl
