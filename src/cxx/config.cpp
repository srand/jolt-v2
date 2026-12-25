#include "cxx/config.hpp"

#include <algorithm>
#include <format>
#include <set>

namespace jolt::cxx::config {

using dsl::ValueType;

namespace {

bool isLetter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isBlank(char c) { return c == ' ' || c == '\t'; }

// A character of the name of an @<name>@ of a Meson template: A-Z, a-z,
// 0-9, _ and -, as Meson's regular expression has it.
bool isReferenceChar(char c) { return isLetter(c) || isDigit(c) || c == '-'; }

const char* const Params[] = {"defines", "defines01", "values", "strings"};

// The name of a line that holds, after optional spaces and tabs, #
// followed by optional spaces and tabs, word, spaces or tabs, one name of
// characters other than spaces and tabs, and nothing else but spaces and
// tabs.
std::optional<std::string_view> directive(std::string_view line, std::string_view word) {
    std::size_t k = 0;
    while (k < line.size() && isBlank(line[k])) ++k;
    if (k >= line.size() || line[k] != '#') return std::nullopt;
    ++k;
    while (k < line.size() && isBlank(line[k])) ++k;
    if (line.substr(k, word.size()) != word) return std::nullopt;
    k += word.size();
    if (k >= line.size() || !isBlank(line[k])) return std::nullopt;
    while (k < line.size() && isBlank(line[k])) ++k;
    const std::size_t start = k;
    while (k < line.size() && !isBlank(line[k])) ++k;
    if (k == start) return std::nullopt;
    const std::string_view name = line.substr(start, k - start);
    while (k < line.size() && isBlank(line[k])) ++k;
    if (k != line.size()) return std::nullopt;
    return name;
}

// A line of a Meson template that isn't a #mesondefine line, with its
// @<name>@ replaced and its escapes read as Meson's regular expression
// reads them, appended to out (rule 6).
void references(std::string_view line, int lineNo, const Entries& entries, std::set<std::string>& used, std::string& out, std::vector<Problem>& problems) {
    const std::size_t n = line.size();
    std::size_t i = 0;
    while (i < n) {
        const char c = line[i];
        if (c == '\\') {
            std::size_t j = i;
            while (j < n && line[j] == '\\') ++j;
            const std::size_t run = j - i;
            if (j < n && line[j] == '@' && run >= 2) {
                // Pairs of \ before an @ or a \@: each pair gives one \.
                out.append(run / 2, '\\');
                i += (run / 2) * 2;
                continue;
            }
            if (j < n && line[j] == '@') {
                // \@<name>\@ gives @<name>@.
                std::size_t k = j + 1;
                while (k < n && isReferenceChar(line[k])) ++k;
                if (k > j + 1 && k + 1 < n && line[k] == '\\' && line[k + 1] == '@') {
                    out.append(line.substr(j, k - j));
                    out += '@';
                    i = k + 2;
                    continue;
                }
            }
            out += c;
            ++i;
            continue;
        }
        // An @<name>@ after a \ is no reference.
        if (c == '@' && (i == 0 || line[i - 1] != '\\')) {
            std::size_t k = i + 1;
            while (k < n && isReferenceChar(line[k])) ++k;
            if (k > i + 1 && k < n && line[k] == '@') {
                const std::string name(line.substr(i + 1, k - i - 1));
                if (auto e = entries.find(name); e == entries.end()) {
                    problems.push_back(Problem{Problem::Kind::missing, lineNo, name});
                } else if (e->second.param == Param::defines) {
                    used.insert(name);
                    problems.push_back(Problem{Problem::Kind::define, lineNo, name});
                } else {
                    used.insert(name);
                    // The value as it is: of values and strings the value,
                    // of defines01 1 or 0.
                    out += e->second.param == Param::defines01 ? std::string(e->second.on ? "1" : "0") : e->second.value;
                }
                i = k + 1;
                continue;
            }
        }
        out += c;
        ++i;
    }
}

}  // namespace

const std::vector<FieldDecl>& Fields() {
    static const std::vector<FieldDecl> fields = [] {
        auto field = [](std::string name, ValueType type) {
            FieldDecl d;
            d.name = std::move(name);
            d.type = std::move(type);
            return d;
        };
        const ValueType str = ValueType::Of(ValueType::Kind::string);
        const ValueType boolean = ValueType::Of(ValueType::Kind::boolean);
        return std::vector<FieldDecl>{
            field("output", str),
            field("defines", ValueType::MapOf(boolean)),
            field("defines01", ValueType::MapOf(boolean)),
            field("values", ValueType::MapOf(str)),
            field("strings", ValueType::MapOf(str)),
            field("template", ValueType::Optional(ValueType::Of(ValueType::Kind::path))),
            field("template_format", ValueType::EnumOf({"meson", "autoheader"})),
        };
    }();
    return fields;
}

std::variant<Command, std::string> Translate(const FieldValues& fields) {
    std::string output = "config.h";
    if (auto o = fields.find("output"); o != fields.end()) output = o->second.Plain();
    // output is checked when the task is evaluated (rule 4).
    if (auto e = OutputError(output)) return std::format("the output \"{}\" of a cxx.config job {}", output, *e);
    Command c;
    if (auto t = fields.find("template"); t != fields.end() && t->second.kind == dsl::Value::Kind::path) c.inputs.push_back(t->second);
    c.outputs.push_back(std::move(output));
    return c;
}

bool IsIdentifier(std::string_view name) {
    if (name.empty() || !isLetter(name.front())) return false;
    return std::all_of(name.begin(), name.end(), [](char c) { return isLetter(c) || isDigit(c); });
}

std::optional<std::string> OutputError(std::string_view output) {
    if (output.empty()) return std::string("is empty");
    if (output.front() == '/' || output.front() == '\\') return std::string("is absolute");
    if (output.size() >= 2 && output[1] == ':' && ((output[0] >= 'A' && output[0] <= 'Z') || (output[0] >= 'a' && output[0] <= 'z'))) return std::string("is absolute");
    std::size_t at = 0;
    while (true) {
        const std::size_t sep = output.find_first_of("/\\", at);
        const std::string_view part = output.substr(at, sep == std::string_view::npos ? std::string_view::npos : sep - at);
        if (part == "..") return std::string("holds a .. part");
        if (sep == std::string_view::npos) break;
        at = sep + 1;
    }
    if (output.back() == '/' || output.back() == '\\') return std::string("names a directory");
    return std::nullopt;
}

const char* ParamName(Param p) { return Params[static_cast<int>(p)]; }

Entries EntriesOf(const FieldValues& fields) {
    Entries out;
    for (int p = 0; p < 4; ++p) {
        auto f = fields.find(Params[p]);
        if (f == fields.end()) continue;
        for (const auto& [name, value] : f->second.entries) {
            Entry e;
            e.param = static_cast<Param>(p);
            if (e.param == Param::defines || e.param == Param::defines01) {
                e.on = value.b;
            } else {
                e.value = value.Plain();
            }
            out.emplace(name, std::move(e));
        }
    }
    return out;
}

std::optional<FieldError> Check(const FieldValues& fields, const std::string& task) {
    std::string output = "config.h";
    if (auto o = fields.find("output"); o != fields.end()) output = o->second.Plain();
    if (auto e = OutputError(output)) {
        return FieldError{"output", {},
                          std::format("the task \"{}\": the output \"{}\" of rule.cxx.config {}: it is the header's path in the job's output, as "
                                      "\"config.h\" or \"calc/config.h\"",
                                      task, output, *e)};
    }
    std::map<std::string, const char*> seen;  // the param that has each name
    for (const char* param : Params) {
        auto f = fields.find(param);
        if (f == fields.end()) continue;
        for (const auto& [name, value] : f->second.entries) {
            if (!IsIdentifier(name)) {
                return FieldError{param, name,
                                  std::format("the task \"{}\": {} of rule.cxx.config has the name \"{}\", which isn't a C identifier: a name is a "
                                              "letter or _ followed by letters, digits and _",
                                              task, param, name)};
            }
            if (auto [it, added] = seen.emplace(name, param); !added) {
                return FieldError{param, name,
                                  std::format("the task \"{}\": {} and {} of rule.cxx.config both have the name \"{}\": a name is in one of defines, "
                                              "defines01, values and strings, which says how its macro is defined",
                                              task, it->second, param, name)};
            }
            if (std::string_view(param) == "values" && value.Plain().find('\n') != std::string::npos) {
                return FieldError{param, name,
                                  std::format("the task \"{}\": values of rule.cxx.config gives \"{}\" a value that holds a newline, which a #define "
                                              "can't hold; strings writes one as \\n in a string literal",
                                              task, name)};
            }
        }
    }
    return std::nullopt;
}

std::string Quoted(std::string_view value) {
    std::string out = "\"";
    for (char c : value) {
        if (c == '\\' || c == '"') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out += c;
        }
    }
    out += '"';
    return out;
}

std::string Line(const std::string& name, const Entry& entry) {
    switch (entry.param) {
    case Param::defines: return std::format("{} {}", entry.on ? "#define" : "#undef", name);
    case Param::defines01: return std::format("#define {} {}", name, entry.on ? "1" : "0");
    case Param::values: return entry.value.empty() ? std::format("#define {}", name) : std::format("#define {} {}", name, entry.value);
    case Param::strings: return std::format("#define {} {}", name, Quoted(entry.value));
    }
    return {};
}

std::string Header(const Entries& entries) {
    std::string out = "/* Generated by Jolt (rule.cxx.config). Do not edit. */\n\n#pragma once\n\n";
    for (const auto& [name, entry] : entries) {
        out += Line(name, entry);
        out += '\n';
    }
    return out;
}

Filled Fill(std::string_view input, Format format, const Entries& entries) {
    Filled r;
    std::set<std::string> used;
    int lineNo = 0;
    std::size_t at = 0;
    while (at < input.size()) {
        // A line and its ending: up to its \n, which one \r may precede,
        // and in a Meson template, as Meson reads lines, also up to a \r
        // alone; the last line may have none.
        std::size_t end = input.find_first_of(format == Format::meson ? std::string_view("\r\n") : std::string_view("\n"), at);
        std::size_t next = input.size();
        if (end == std::string_view::npos) {
            end = input.size();
        } else if (input[end] == '\r' && end + 1 < input.size() && input[end + 1] == '\n') {
            next = end + 2;
        } else {
            next = end + 1;
        }
        if (format == Format::autoheader && end > at && end < input.size() && input[end - 1] == '\r') --end;
        const std::string_view line = input.substr(at, end - at);
        const std::string_view ending = input.substr(end, next - end);
        at = next;
        ++lineNo;
        if (format == Format::meson) {
            if (auto name = directive(line, "mesondefine")) {
                const std::string n(*name);
                if (auto e = entries.find(n); e != entries.end()) {
                    used.insert(n);
                    r.text += Line(n, e->second);
                } else {
                    r.text += std::format("/* undef {} */", n);
                }
                r.text += '\n';
                continue;
            }
            references(line, lineNo, entries, used, r.text, r.problems);
            r.text += ending;
            continue;
        }
        if (auto name = directive(line, "undef"); name && IsIdentifier(*name)) {
            const std::string n(*name);
            auto e = entries.find(n);
            if (e != entries.end()) used.insert(n);
            if (e != entries.end() && !(e->second.param == Param::defines && !e->second.on)) {
                r.text += Line(n, e->second);
            } else {
                r.text += std::format("/* #undef {} */", n);
            }
            r.text += '\n';
            continue;
        }
        r.text += line;
        r.text += ending;
    }
    for (const auto& [name, entry] : entries) {
        if (!used.contains(name)) r.problems.push_back(Problem{Problem::Kind::unused, 0, name});
    }
    return r;
}

std::string Message(const Problem& p, const std::string& tmpl, Format format, const Entries& entries) {
    switch (p.kind) {
    case Problem::Kind::missing: return std::format("{}:{}: no value for {}", tmpl, p.line, p.name);
    case Problem::Kind::define:
        return std::format("{}:{}: @{}@ names an entry of defines, which has no value; a line #mesondefine {} takes it", tmpl, p.line, p.name, p.name);
    case Problem::Kind::unused: break;
    }
    const auto e = entries.find(p.name);
    return std::format("{}: no line uses {}, an entry of {}: the template takes it with {}", tmpl, p.name,
                       e == entries.end() ? "the params" : ParamName(e->second.param),
                       format == Format::meson ? std::format("#mesondefine {} or @{}@", p.name, p.name) : std::format("#undef {}", p.name));
}

}  // namespace jolt::cxx::config
