#include "coverage/coverage.hpp"

#include "dsl/rules.hpp"
#include "files/paths.hpp"

#include <gopp/encoding/json.hpp>

#include <cxxabi.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <format>
#include <memory>
#include <set>

namespace jolt::coverage {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

constexpr std::string_view header = "jolt coverage 1";

// A path or name in a line of the data: '%', space, tab, CR and LF
// percent-encoded, so that a field never holds a separator.
std::string escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '%' || c == ' ' || c == '\t' || c == '\n' || c == '\r') out += std::format("%{:02X}", static_cast<unsigned char>(c));
        else out += c;
    }
    return out;
}

std::optional<std::string> unescape(std::string_view s) {
    std::string out;
    for (std::size_t k = 0; k < s.size(); ++k) {
        if (s[k] != '%') {
            out += s[k];
            continue;
        }
        if (k + 2 >= s.size()) return std::nullopt;
        unsigned v = 0;
        auto [p, ec] = std::from_chars(s.data() + k + 1, s.data() + k + 3, v, 16);
        if (ec != std::errc() || p != s.data() + k + 3) return std::nullopt;
        out += static_cast<char>(v);
        k += 2;
    }
    return out;
}

std::vector<std::string_view> fields(std::string_view line) {
    std::vector<std::string_view> out;
    std::size_t k = 0;
    while (k <= line.size()) {
        std::size_t sp = line.find(' ', k);
        if (sp == std::string_view::npos) sp = line.size();
        out.push_back(line.substr(k, sp - k));
        k = sp + 1;
    }
    return out;
}

std::optional<std::int64_t> number(std::string_view s) {
    std::int64_t v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

// A C++ symbol demangled; as it is if it isn't one.
std::string demangle(const std::string& name) {
    if (!name.starts_with("_Z")) return name;
    int status = 0;
    std::unique_ptr<char, void (*)(void*)> d(abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status), std::free);
    return status == 0 && d ? std::string(d.get()) : name;
}

std::string html(std::string_view s) {
    std::string out;
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }
    return out;
}

// A path in an href: each part percent-encoded where a URL needs it.
std::string href(std::string_view s) {
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '/' || c == '.' || c == '-' || c == '_' || c == '~' ||
            c == '+') {
            out += static_cast<char>(c);
        } else {
            out += std::format("%{:02X}", c);
        }
    }
    return out;
}

}  // namespace

std::string Encode(const Data& d) {
    std::string out(header);
    out += '\n';
    for (const auto& [path, f] : d.files) {
        out += "F " + escape(path) + "\n";
        for (const auto& [line, n] : f.lines) out += std::format("L {} {}\n", line, n);
        for (const auto& [key, n] : f.functions) out += std::format("N {} {} {}\n", key.first, n, escape(key.second));
        for (const auto& [key, taken] : f.branches) out += std::format("B {} {} {}\n", key.first, key.second, taken ? 1 : 0);
    }
    return out;
}

std::variant<Data, std::string> Decode(std::string_view text) {
    Data d;
    FileData* file = nullptr;
    std::size_t k = 0, lineNo = 0;
    bool first = true;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(k, nl - k);
        k = nl + 1;
        ++lineNo;
        if (first) {
            if (line != header) return std::string("it isn't Jolt's coverage data");
            first = false;
            continue;
        }
        if (line.empty()) continue;
        auto bad = [&] { return std::format("line {} can't be read", lineNo); };
        auto f = fields(line);
        if (f[0] == "F" && f.size() == 2) {
            auto p = unescape(f[1]);
            if (!p) return bad();
            file = &d.files[*p];
            continue;
        }
        if (!file) return bad();
        if (f[0] == "L" && f.size() == 3) {
            auto l = number(f[1]), n = number(f[2]);
            if (!l || !n) return bad();
            file->lines[*l] += *n;
        } else if (f[0] == "N" && f.size() == 4) {
            auto l = number(f[1]), n = number(f[2]);
            auto name = unescape(f[3]);
            if (!l || !n || !name) return bad();
            file->functions[{*l, *name}] += *n;
        } else if (f[0] == "B" && f.size() == 4) {
            auto l = number(f[1]), i = number(f[2]), t = number(f[3]);
            if (!l || !i || !t || (*t != 0 && *t != 1)) return bad();
            bool& taken = file->branches[{*l, *i}];
            taken = taken || *t == 1;
        } else {
            return bad();
        }
    }
    if (first) return std::string("it is empty");
    return d;
}

void Merge(Data& into, const Data& from) {
    for (const auto& [path, f] : from.files) {
        FileData& to = into.files[path];
        for (const auto& [line, n] : f.lines) to.lines[line] += n;
        for (const auto& [key, n] : f.functions) to.functions[key] += n;
        for (const auto& [key, taken] : f.branches) {
            bool& t = to.branches[key];
            t = t || taken;
        }
    }
}

std::optional<std::string> WorkspacePath(const std::string& file, const std::string& cwd, const std::string& root) {
    if (file.empty()) return std::nullopt;
    std::string abs = filepath::IsAbs(file) ? file : filepath::Join(cwd, file).str();
    abs = filepath::Clean(abs).str();
    const std::string r = filepath::Clean(root).str();
    if (!abs.starts_with(r + "/")) return std::nullopt;
    return abs.substr(r.size() + 1);
}

namespace {

std::string prefixed(const std::string& prefix, const std::string& p) { return prefix.empty() ? p : prefix + "/" + p; }

}  // namespace

std::variant<Data, std::string> FromGcovJson(std::string_view json_lines, const std::string& root, const std::string& prefix) {
    Data out;
    std::size_t k = 0, doc = 0;
    while (k < json_lines.size()) {
        std::size_t nl = json_lines.find('\n', k);
        if (nl == std::string_view::npos) nl = json_lines.size();
        std::string_view line = json_lines.substr(k, nl - k);
        k = nl + 1;
        if (line.find_first_not_of(" \t\r") == std::string_view::npos) continue;
        ++doc;
        gopp::json::Value v;
        if (gopp::json::Unmarshal(line, &v) || !v.IsObject()) return std::format("gcov's JSON document {} can't be read", doc);
        const std::string cwd = v["current_working_directory"].IsString() ? std::string(v["current_working_directory"].AsString().view()) : root;
        if (!v["files"].IsArray()) return std::format("gcov's JSON document {} has no files", doc);
        // Each document is the data of one object file, merged like any
        // data: an inline function's lines, in several objects, are summed.
        Data one;
        for (const auto& f : v["files"].AsArray()) {
            if (!f["file"].IsString()) continue;
            auto rel = WorkspacePath(std::string(f["file"].AsString().view()), cwd, root);
            if (!rel) continue;
            Data part;
            FileData& fd = part.files[prefixed(prefix, *rel)];
            if (f["functions"].IsArray()) {
                for (const auto& fn : f["functions"].AsArray()) {
                    std::string name = fn["demangled_name"].IsString() ? std::string(fn["demangled_name"].AsString().view())
                                       : fn["name"].IsString()        ? demangle(std::string(fn["name"].AsString().view()))
                                                                      : std::string();
                    std::int64_t line = fn["start_line"].IsNumber() ? static_cast<std::int64_t>(fn["start_line"].AsNumber()) : 0;
                    std::int64_t n = fn["execution_count"].IsNumber() ? static_cast<std::int64_t>(fn["execution_count"].AsNumber()) : 0;
                    fd.functions[{line, name}] += n;
                }
            }
            if (f["lines"].IsArray()) {
                // A line listed again, for another instance of a template
                // or inline function, is merged as other data are.
                for (const auto& l : f["lines"].AsArray()) {
                    if (!l["line_number"].IsNumber()) continue;
                    std::int64_t line = static_cast<std::int64_t>(l["line_number"].AsNumber());
                    std::int64_t n = l["count"].IsNumber() ? static_cast<std::int64_t>(l["count"].AsNumber()) : 0;
                    Data inst;
                    FileData& id = inst.files[prefixed(prefix, *rel)];
                    id.lines[line] = n;
                    if (l["branches"].IsArray()) {
                        std::int64_t index = 0;
                        for (const auto& b : l["branches"].AsArray()) {
                            if (b["throw"].IsBool() && b["throw"].AsBool()) continue;  // exception handling's only
                            id.branches[{line, index++}] = b["count"].IsNumber() && b["count"].AsNumber() > 0;
                        }
                    }
                    Merge(part, inst);
                }
            }
            Merge(one, part);
        }
        Merge(out, one);
    }
    return out;
}

std::variant<Data, std::string> FromLcov(std::string_view lcov, const std::string& root, const std::string& prefix) {
    Data out;
    FileData* fd = nullptr;
    std::map<std::string, std::int64_t> firstLine;  // the current file's functions, by name
    std::map<std::int64_t, std::int64_t> branchIndex;  // the next index of a line's branches
    std::size_t k = 0, lineNo = 0;
    while (k < lcov.size()) {
        std::size_t nl = lcov.find('\n', k);
        if (nl == std::string_view::npos) nl = lcov.size();
        std::string_view line = lcov.substr(k, nl - k);
        k = nl + 1;
        ++lineNo;
        while (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        auto colon = line.find(':');
        std::string_view tag = line.substr(0, colon), rest = colon == std::string_view::npos ? std::string_view() : line.substr(colon + 1);
        auto bad = [&] { return std::format("llvm-cov's line {} can't be read", lineNo); };
        auto split = [&](std::size_t n) {
            std::vector<std::string> parts;
            std::size_t a = 0;
            while (parts.size() + 1 < n) {
                std::size_t c = rest.find(',', a);
                if (c == std::string_view::npos) break;
                parts.emplace_back(rest.substr(a, c - a));
                a = c + 1;
            }
            parts.emplace_back(rest.substr(a));
            return parts;
        };
        if (tag == "SF") {
            firstLine.clear();
            branchIndex.clear();
            auto rel = WorkspacePath(std::string(rest), root, root);
            fd = rel ? &out.files[prefixed(prefix, *rel)] : nullptr;
            continue;
        }
        if (tag == "end_of_record") {
            fd = nullptr;
            continue;
        }
        if (!fd) continue;
        if (tag == "FN") {
            auto p = split(2);
            if (p.size() != 2) return bad();
            auto l = number(p[0]);
            if (!l) return bad();
            firstLine[p[1]] = *l;
            fd->functions[{*l, demangle(p[1])}] += 0;
        } else if (tag == "FNDA") {
            auto p = split(2);
            if (p.size() != 2) return bad();
            auto n = number(p[0]);
            if (!n) return bad();
            auto it = firstLine.find(p[1]);
            if (it == firstLine.end()) continue;
            fd->functions[{it->second, demangle(p[1])}] += *n;
        } else if (tag == "DA") {
            auto p = split(3);
            if (p.size() < 2) return bad();
            auto l = number(p[0]), n = number(p[1]);
            if (!l || !n) return bad();
            fd->lines[*l] += *n;
        } else if (tag == "BRDA") {
            auto p = split(4);
            if (p.size() != 4) return bad();
            auto l = number(p[0]);
            if (!l) return bad();
            const bool taken = p[3] != "-" && p[3] != "0";
            bool& t = fd->branches[{*l, branchIndex[*l]++}];
            t = t || taken;
        }
    }
    return out;
}

Data Listed(const Data& d, const std::string& dir, const std::vector<std::string>& included, const std::vector<std::string>& exclude) {
    Data out;
    const std::string base = dir.empty() || dir == "." ? std::string() : filepath::Clean(dir).str();
    for (const auto& [path, f] : d.files) {
        if (!base.empty() && !path.starts_with(base + "/")) continue;
        bool inIncluded = false;
        for (const auto& i : included) {
            const std::string c = filepath::Clean(i).str();
            if (c.empty() || c == "." || c == base) continue;
            // Only a workspace below this one: one that includes it holds it.
            if (!base.empty() && !c.starts_with(base + "/")) continue;
            if (path.starts_with(c + "/")) inIncluded = true;
        }
        if (inIncluded) continue;
        const std::string rel = base.empty() ? path : path.substr(base.size() + 1);
        // A pattern that ends with ** matches every file below, as
        // glob("tests/**") finds them (DSL-003).
        if (std::any_of(exclude.begin(), exclude.end(),
                        [&](const std::string& p) { return dsl::GlobMatch(p, rel) || (p.ends_with("**") && dsl::GlobMatch(p + "/*", rel)); })) {
            continue;
        }
        out.files[rel] = f;
    }
    return out;
}

std::string Percent(std::int64_t covered, std::int64_t total) {
    if (total <= 0) return "–";
    const std::int64_t tenths = covered * 1000 / total;
    return std::format("{}.{}", tenths / 10, tenths % 10);
}

Totals TotalsOf(const FileData& f) {
    Totals t;
    t.lines = static_cast<std::int64_t>(f.lines.size());
    for (const auto& [l, n] : f.lines) t.lines_hit += n > 0;
    t.functions = static_cast<std::int64_t>(f.functions.size());
    for (const auto& [k, n] : f.functions) t.functions_hit += n > 0;
    t.branches = static_cast<std::int64_t>(f.branches.size());
    for (const auto& [k, taken] : f.branches) t.branches_taken += taken;
    return t;
}

namespace {

constexpr std::string_view style = R"(body { font-family: sans-serif; margin: 1.5em; color: #222; }
table { border-collapse: collapse; }
th, td { padding: 0.2em 0.6em; text-align: right; border-bottom: 1px solid #ddd; }
th:first-child, td:first-child { text-align: left; }
tr.total td { font-weight: bold; }
pre { margin: 0; }
table.source td { border: none; padding: 0 0.5em; font-family: monospace; white-space: pre; text-align: right; }
table.source td.text { text-align: left; }
tr.miss td { background: #fdd; }
tr.partial td { background: #ffd; }
)";

// The cells of covered, total and percentage of one measure; "–" for each
// where there is nothing to measure and dash is set (branches, rule 12).
std::string cells(std::int64_t covered, std::int64_t total, bool dash) {
    if (dash && total == 0) return "<td>–</td><td>–</td><td>–</td>";
    const std::string pct = Percent(covered, total);
    return std::format("<td>{}</td><td>{}</td><td>{}</td>", covered, total, total > 0 ? pct + " %" : pct);
}

std::string row(const std::string& first, const Totals& t, const std::string& cls) {
    return std::format("<tr{}><td>{}</td>{}{}{}</tr>\n", cls.empty() ? "" : " class=\"" + cls + "\"", first, cells(t.lines_hit, t.lines, false),
                       cells(t.functions_hit, t.functions, false), cells(t.branches_taken, t.branches, true));
}

std::string page(const std::string& title, const std::string& body) {
    return std::format("<!DOCTYPE html>\n<html>\n<head>\n<meta charset=\"utf-8\">\n<title>{}</title>\n<style>\n{}</style>\n</head>\n<body>\n{}</body>\n</html>\n",
                       html(title), style, body);
}

constexpr std::string_view headings =
    "<tr><th>File</th><th colspan=\"3\">Lines</th><th colspan=\"3\">Functions</th><th colspan=\"3\">Branches</th></tr>\n";

}  // namespace

std::vector<std::pair<std::string, std::string>> Report(const Data& listed, const std::function<std::optional<std::string>(const std::string&)>& source) {
    std::vector<std::pair<std::string, std::string>> out;
    Totals all;
    std::string rows;
    for (const auto& [path, f] : listed.files) {
        Totals t = TotalsOf(f);
        all.lines += t.lines;
        all.lines_hit += t.lines_hit;
        all.functions += t.functions;
        all.functions_hit += t.functions_hit;
        all.branches += t.branches;
        all.branches_taken += t.branches_taken;
        rows += row(std::format("<a href=\"files/{}.html\">{}</a>", href(path), html(path)), t, "");
    }
    std::string body = "<h1>Coverage</h1>\n<table>\n" + std::string(headings) + row("Total", all, "total") + rows + "</table>\n";
    out.emplace_back("index.html", page("Coverage", body));

    for (const auto& [path, f] : listed.files) {
        // From files/<path>.html back to index.html.
        std::string up = "../";
        for (char c : path) up += c == '/' ? "../" : "";
        Totals t = TotalsOf(f);
        std::string b = std::format("<p><a href=\"{}index.html\">Coverage</a></p>\n<h1>{}</h1>\n<table>\n{}{}</table>\n", up, html(path), headings,
                                    row(html(path), t, "total"));
        // Its lines: hit count where executable, branches not all taken.
        std::map<std::int64_t, std::pair<std::int64_t, std::int64_t>> branches;  // line -> (taken, total)
        for (const auto& [key, taken] : f.branches) {
            auto& [tk, tot] = branches[key.first];
            tk += taken;
            ++tot;
        }
        auto text = source ? source(path) : std::nullopt;
        std::vector<std::string> lines;
        if (text) {
            std::size_t k = 0;
            while (k < text->size()) {
                std::size_t nl = text->find('\n', k);
                if (nl == std::string::npos) nl = text->size();
                lines.push_back(text->substr(k, nl - k));
                k = nl + 1;
            }
        }
        std::int64_t last = static_cast<std::int64_t>(lines.size());
        if (!f.lines.empty()) last = std::max(last, f.lines.rbegin()->first);
        b += "<h2>Source</h2>\n";
        if (!text) b += "<p>The source can't be read.</p>\n";
        b += "<table class=\"source\">\n<tr><th>Line</th><th>Hits</th><th>Branches</th><th>Source</th></tr>\n";
        for (std::int64_t n = 1; n <= last; ++n) {
            auto hit = f.lines.find(n);
            auto br = branches.find(n);
            std::string cls;
            if (hit != f.lines.end() && hit->second == 0) cls = "miss";
            else if (br != branches.end() && br->second.first < br->second.second) cls = "partial";
            std::string count = hit == f.lines.end() ? "" : std::to_string(hit->second);
            std::string bt = br != branches.end() && br->second.first < br->second.second ? std::format("{}/{}", br->second.first, br->second.second) : "";
            std::string src = n - 1 < static_cast<std::int64_t>(lines.size()) ? lines[static_cast<std::size_t>(n - 1)] : std::string();
            b += std::format("<tr id=\"L{}\"{}><td>{}</td><td>{}</td><td>{}</td><td class=\"text\">{}</td></tr>\n", n,
                             cls.empty() ? "" : " class=\"" + cls + "\"", n, count, bt, html(src));
        }
        b += "</table>\n<h2>Functions</h2>\n<table>\n<tr><th>Function</th><th>Line</th><th>Calls</th></tr>\n";
        for (const auto& [key, calls] : f.functions) {
            b += std::format("<tr{}><td>{}</td><td><a href=\"#L{}\">{}</a></td><td>{}</td></tr>\n", calls == 0 ? " class=\"miss\"" : "", html(key.second),
                             key.first, key.first, calls);
        }
        b += "</table>\n";
        out.emplace_back("files/" + path + ".html", page(path, b));
    }
    return out;
}

}  // namespace jolt::coverage
