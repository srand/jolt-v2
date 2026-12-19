#include "cmake/template.hpp"

#include <algorithm>
#include <format>

namespace jolt::cmake::tmpl {

using dsl::ValueType;

namespace {

bool isNameChar(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '/' || c == '.' || c == '+' || c == '-';
}

// A character of a #cmakedefine name: A-Z, a-z, 0-9 and _ (rules 6, 7).
bool isDefineChar(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; }

bool isBlank(char c) { return c == ' ' || c == '\t'; }

std::string_view baseName(std::string_view p) {
    while (p.ends_with('/')) p.remove_suffix(1);
    auto slash = p.rfind('/');
    return slash == std::string_view::npos ? p : p.substr(slash + 1);
}

bool equalFold(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t k = 0; k < a.size(); ++k) {
        char x = a[k], y = b[k];
        if (x >= 'a' && x <= 'z') x = static_cast<char>(x - 'a' + 'A');
        if (y >= 'a' && y <= 'z') y = static_cast<char>(y - 'a' + 'A');
        if (x != y) return false;
    }
    return true;
}

// The first #<spaces>cmakedefine<word> <name> of the line, as CMake's
// regular expression #([ \t]*)<word>[ \t]+([A-Za-z_0-9]*) finds it: its
// indentation and its name.
struct Define {
    std::string indent;
    std::string name;
};

std::optional<Define> findDefine(std::string_view line, std::string_view word) {
    for (std::size_t at = line.find('#'); at != std::string_view::npos; at = line.find('#', at + 1)) {
        std::size_t k = at + 1;
        while (k < line.size() && isBlank(line[k])) ++k;
        const std::size_t indentEnd = k;
        if (line.substr(k, word.size()) != word) continue;
        k += word.size();
        if (k >= line.size() || !isBlank(line[k])) continue;
        while (k < line.size() && isBlank(line[k])) ++k;
        const std::size_t nameStart = k;
        // The name may be empty, as in CMake's regular expression: such
        // a line's name has no entry in values (rules 6, 7).
        while (k < line.size() && isDefineChar(line[k])) ++k;
        return Define{std::string(line.substr(at + 1, indentEnd - at - 1)), std::string(line.substr(nameStart, k - nameStart))};
    }
    return std::nullopt;
}

// line with each occurrence of from replaced by to, left to right, as
// CMake's ReplaceString does.
std::string replaceAll(std::string_view line, std::string_view from, std::string_view to) {
    std::string out;
    std::size_t at = 0;
    for (std::size_t f = line.find(from); f != std::string_view::npos; f = line.find(from, at)) {
        out.append(line.substr(at, f - at));
        out.append(to);
        at = f + from.size();
    }
    out.append(line.substr(at));
    return out;
}

// The line's @-references replaced, appended to out (rule 4).
void expandAt(std::string_view line, int lineNo, const std::map<std::string, std::string>& values, std::string& out, std::vector<Missing>& missing) {
    std::size_t at = 0;
    while (at < line.size()) {
        std::size_t open = line.find('@', at);
        if (open == std::string_view::npos) break;
        std::size_t k = open + 1;
        while (k < line.size() && isNameChar(line[k])) ++k;
        if (k == open + 1 || k >= line.size() || line[k] != '@') {
            // Not a reference: the @ is kept, and the search goes on after it.
            out.append(line.substr(at, open + 1 - at));
            at = open + 1;
            continue;
        }
        out.append(line.substr(at, open - at));
        const std::string name(line.substr(open + 1, k - open - 1));
        if (auto v = values.find(name); v != values.end()) {
            out.append(v->second);
        } else {
            missing.push_back(Missing{lineNo, name});
        }
        at = k + 1;
    }
    out.append(line.substr(at));
}

}  // namespace

const std::vector<cxx::FieldDecl>& Fields() {
    static const std::vector<cxx::FieldDecl> fields = [] {
        auto field = [](std::string name, ValueType type, bool required) {
            cxx::FieldDecl d;
            d.name = std::move(name);
            d.type = std::move(type);
            d.required = required;
            return d;
        };
        const ValueType str = ValueType::Of(ValueType::Kind::string);
        return std::vector<cxx::FieldDecl>{
            field("template", ValueType::Of(ValueType::Kind::path), true),
            field("values", ValueType::MapOf(str), false),
            field("template_dir", str, false),
        };
    }();
    return fields;
}

std::variant<cxx::Command, std::string> Translate(const cxx::FieldValues& fields) {
    auto t = fields.find("template");
    if (t == fields.end() || t->second.kind != dsl::Value::Kind::path) return std::string("a cmake.template job needs its template");
    std::string dir;
    if (auto d = fields.find("template_dir"); d != fields.end()) dir = d->second.Plain();
    // A template's name and template_dir are checked when the task is
    // evaluated (rules 2 and 3); a name that ends in neither suffix gives
    // its own name here, so that its error names it.
    const std::string name = OutputName(t->second.text).value_or(std::string(baseName(t->second.text)));
    cxx::Command c;
    c.inputs.push_back(t->second);
    c.outputs.push_back(OutputPath(DirError(dir) ? std::string() : dir, name));
    return c;
}

std::optional<std::string> OutputName(std::string_view fileName) {
    fileName = baseName(fileName);
    for (std::string_view suffix : {std::string_view(".in"), std::string_view(".cmake")}) {
        if (fileName.ends_with(suffix)) {
            if (fileName.size() == suffix.size()) return std::nullopt;
            return std::string(fileName.substr(0, fileName.size() - suffix.size()));
        }
    }
    return std::nullopt;
}

std::optional<std::string> DirError(std::string_view dir) {
    if (dir.empty()) return std::nullopt;
    if (dir.front() == '/') return std::string("is absolute");
    if (dir.find('\\') != std::string_view::npos) return std::string("holds \\, where / separates its parts");
    if (dir.size() >= 2 && dir[1] == ':') return std::string("is absolute");
    std::size_t at = 0;
    while (true) {
        std::size_t slash = dir.find('/', at);
        std::string_view part = dir.substr(at, slash == std::string_view::npos ? std::string_view::npos : slash - at);
        if (part.empty()) return std::string("has an empty part");
        if (part == "." || part == "..") return std::format("has the part \"{}\"", part);
        if (slash == std::string_view::npos) break;
        at = slash + 1;
    }
    return std::nullopt;
}

bool IsName(std::string_view name) { return !name.empty() && std::all_of(name.begin(), name.end(), isNameChar); }

std::string OutputPath(const std::string& templateDir, const std::string& name) { return templateDir.empty() ? name : templateDir + "/" + name; }

bool IsOff(std::string_view v) {
    if (v.empty()) return true;
    for (std::string_view off : {"0", "N", "NO", "OFF", "FALSE", "IGNORE"}) {
        if (equalFold(v, off)) return true;
    }
    return v == "NOTFOUND" || v.ends_with("-NOTFOUND");
}

Expanded Expand(std::string_view input, const std::map<std::string, std::string>& values) {
    Expanded r;
    auto isOff = [&](const std::string& name) {
        if (name.empty()) return true;
        auto v = values.find(name);
        return v == values.end() || IsOff(v->second);
    };
    int lineNo = 0;
    std::size_t at = 0;
    while (at < input.size()) {
        // A line as CMake reads it: up to its \n, or the end of the file,
        // without one \r at its end; CMake writes each line with \n, the
        // last one too.
        std::size_t nl = input.find('\n', at);
        const bool newline = nl != std::string_view::npos;
        std::string_view line = input.substr(at, newline ? nl - at : std::string_view::npos);
        at = newline ? nl + 1 : input.size();
        if (line.ends_with('\r')) line.remove_suffix(1);
        ++lineNo;
        if (auto d = findDefine(line, "cmakedefine")) {
            // rule 6
            if (!isOff(d->name)) {
                expandAt(replaceAll(line, "#" + d->indent + "cmakedefine", "#" + d->indent + "define"), lineNo, values, r.text, r.missing);
            } else {
                r.text += std::format("/* #undef {} */", d->name);
            }
        } else if (auto d01 = findDefine(line, "cmakedefine01")) {
            // rule 7
            std::string kept = replaceAll(line, "#" + d01->indent + "cmakedefine01", "#" + d01->indent + "define");
            kept += isOff(d01->name) ? " 0" : " 1";
            expandAt(kept, lineNo, values, r.text, r.missing);
        } else {
            expandAt(line, lineNo, values, r.text, r.missing);
        }
        r.text += '\n';
    }
    return r;
}

}  // namespace jolt::cmake::tmpl
