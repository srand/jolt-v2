#include "pkgconfig/pkgconfig.hpp"
#include "files/paths.hpp"
#include "files/sys.hpp"
#include "util/files.hpp"
#include "util/process.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <functional>
#include <set>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

namespace jolt::pkgconfig {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

bool isDigit(char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }
bool isAlpha(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; }
bool isAlnum(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; }
bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

std::string trim(std::string_view s) {
    std::size_t a = 0, b = s.size();
    while (a < b && isSpace(s[a])) ++a;
    while (b > a && isSpace(s[b - 1])) --b;
    return std::string(s.substr(a, b - a));
}

// The directory p is in: "" for a name without one ("t.pc"), as
// std::filesystem's parent_path.
std::string parentPath(const std::string& p) { return p.find('/') == std::string::npos ? std::string() : filepath::Dir(p).str(); }

}  // namespace

// ---- versions

int CompareVersions(std::string_view a, std::string_view b) {
    // rpmvercmp, as pkg-config compares versions.
    if (a == b) return 0;
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        while (i < a.size() && !isAlnum(a[i])) ++i;
        while (j < b.size() && !isAlnum(b[j])) ++j;
        if (i >= a.size() || j >= b.size()) break;
        std::size_t ei = i, ej = j;
        bool num = isDigit(a[i]);
        if (num) {
            while (ei < a.size() && isDigit(a[ei])) ++ei;
            while (ej < b.size() && isDigit(b[ej])) ++ej;
        } else {
            while (ei < a.size() && isAlpha(a[ei])) ++ei;
            while (ej < b.size() && isAlpha(b[ej])) ++ej;
        }
        // A segment of one kind against one of the other: a numeric one is newer.
        if (ej == j) return num ? 1 : -1;
        std::string_view x = a.substr(i, ei - i), y = b.substr(j, ej - j);
        if (num) {
            while (x.size() > 1 && x.front() == '0') x.remove_prefix(1);
            while (y.size() > 1 && y.front() == '0') y.remove_prefix(1);
            if (x.size() != y.size()) return x.size() > y.size() ? 1 : -1;
        }
        if (int c = x.compare(y); c != 0) return c < 0 ? -1 : 1;
        i = ei;
        j = ej;
    }
    while (i < a.size() && !isAlnum(a[i])) ++i;
    while (j < b.size() && !isAlnum(b[j])) ++j;
    if (i >= a.size() && j >= b.size()) return 0;
    return i >= a.size() ? -1 : 1;
}

bool Satisfies(const std::string& version, const Constraint& c) {
    if (c.op.empty()) return true;
    int r = CompareVersions(version, c.version);
    if (c.op == "=") return r == 0;
    if (c.op == "!=") return r != 0;
    if (c.op == "<") return r < 0;
    if (c.op == "<=") return r <= 0;
    if (c.op == ">") return r > 0;
    if (c.op == ">=") return r >= 0;
    return false;
}

std::variant<std::vector<Constraint>, std::string> ParseConstraints(std::string_view text) {
    // Names, operators and versions, separated by commas and spaces; an
    // operator may also touch the name and the version: "zlib>=1.2".
    auto isOp = [](char c) { return c == '<' || c == '>' || c == '=' || c == '!'; };
    std::vector<std::pair<bool, std::string>> tokens;  // operator?, text
    for (std::size_t k = 0; k < text.size();) {
        char c = text[k];
        if (isSpace(c) || c == ',') {
            ++k;
            continue;
        }
        std::size_t e = k;
        bool op = isOp(c);
        while (e < text.size() && !isSpace(text[e]) && text[e] != ',' && isOp(text[e]) == op) ++e;
        tokens.emplace_back(op, std::string(text.substr(k, e - k)));
        k = e;
    }
    std::vector<Constraint> out;
    for (std::size_t k = 0; k < tokens.size(); ++k) {
        if (tokens[k].first) return std::format("the comparison operator \"{}\" has no package name before it", tokens[k].second);
        Constraint c;
        c.name = tokens[k].second;
        if (k + 1 < tokens.size() && tokens[k + 1].first) {
            const std::string& op = tokens[k + 1].second;
            if (op != "=" && op != "!=" && op != "<" && op != "<=" && op != ">" && op != ">=") {
                return std::format("unknown version comparison operator \"{}\" after package name \"{}\"", op, c.name);
            }
            if (k + 2 >= tokens.size() || tokens[k + 2].first) {
                return std::format("comparison operator but no version after package name \"{}\"", c.name);
            }
            c.op = op;
            c.version = tokens[k + 2].second;
            k += 2;
        }
        out.push_back(std::move(c));
    }
    return out;
}

// ---- flags

std::vector<std::string> SplitFlags(std::string_view text) {
    // As a shell splits words: quotes and backslashes, no expansions.
    std::vector<std::string> out;
    std::string cur;
    bool in = false;
    for (std::size_t k = 0; k < text.size(); ++k) {
        char c = text[k];
        if (c == '\\' && k + 1 < text.size()) {
            cur += text[++k];
            in = true;
        } else if (c == '\'') {
            in = true;
            for (++k; k < text.size() && text[k] != '\''; ++k) cur += text[k];
        } else if (c == '"') {
            in = true;
            for (++k; k < text.size() && text[k] != '"'; ++k) {
                if (text[k] == '\\' && k + 1 < text.size() && std::strchr("\"\\$`", text[k + 1])) ++k;
                cur += text[k];
            }
        } else if (isSpace(c)) {
            if (in) out.push_back(std::move(cur));
            cur.clear();
            in = false;
        } else {
            cur += c;
            in = true;
        }
    }
    if (in) out.push_back(std::move(cur));
    return out;
}

std::string QuoteFlag(const std::string& flag) {
    std::string out;
    for (char c : flag) {
        if (isSpace(c) || std::strchr("\\'\"$`&|;<>()*?[]#~!{}", c)) out += '\\';
        out += c;
    }
    return out;
}

namespace {

// A flag that names its value in the next argument, as "-I dir", joined.
std::vector<std::string> joinedFlags(std::vector<std::string> words) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k < words.size(); ++k) {
        if ((words[k] == "-I" || words[k] == "-L" || words[k] == "-l") && k + 1 < words.size()) {
            out.push_back(words[k] + words[k + 1]);
            ++k;
        } else {
            out.push_back(words[k]);
        }
    }
    return out;
}

// pkg-config's system directories, which it leaves out of what it prints.
bool systemFlag(const std::string& f) { return f == "-I/usr/include" || f == "-L/usr/lib" || f == "-L/lib"; }

// Removes consecutive duplicates, as pkg-config does.
std::vector<std::string> withoutRepeats(const std::vector<std::string>& in) {
    std::vector<std::string> out;
    for (const auto& f : in) {
        if (out.empty() || out.back() != f) out.push_back(f);
    }
    return out;
}

}  // namespace

// ---- .pc files

std::string Module::Field(const std::string& key) const {
    auto it = fields.find(key);
    return it == fields.end() ? std::string() : it->second;
}

std::optional<std::string> Module::Variable(const std::string& n) const {
    for (const auto& [k, v] : variables) {
        if (k == n) return v;
    }
    if (n == "pcfiledir") return parentPath(file);
    return std::nullopt;
}

namespace {

// Where the rules install to, in the files they install: rule.cmake and
// rule.meson (CMAKE-001 rule 5, MESON-001 rule 4).
constexpr std::string_view installPrefix = "/install";

// A path of a dependency's .pc file, below the file's own prefix or the
// fixed path the rules install to, below its staged install tree
// (PKGCONFIG-001 rule 5). rule.autotools installs to /, so that a path that
// begins with "//" is below that. Nothing for any other path.
std::optional<std::string> staged(std::string_view path, std::string_view prefix, const std::string& tree) {
    for (std::string_view from : {prefix, installPrefix}) {
        if (from.empty() || !path.starts_with(from)) continue;
        const std::string_view rest = path.substr(from.size());
        if (rest.empty() || rest.front() == '/') return tree + std::string(rest);
    }
    if (path.starts_with("//")) return tree + std::string(path.substr(1));
    return std::nullopt;
}

}  // namespace

std::variant<Module, std::string> Parse(const std::string& text, const std::string& name, const std::string& file, bool relocate) {
    Module m;
    m.name = name;
    m.file = file;
    const std::string where = file;
    std::map<std::string, std::string> vars = {{"pcfiledir", parentPath(file)}, {"pc_sysrootdir", "/"}};
    std::string origPrefix;
    if (relocate && filepath::Base(parentPath(file)) == "pkgconfig") m.tree = filepath::Clean(parentPath(parentPath(parentPath(file)))).str();
    // Expands ${name}, and $$ to $.
    auto expand = [&](const std::string& s, std::string& out) -> std::optional<std::string> {
        out.clear();
        for (std::size_t k = 0; k < s.size(); ++k) {
            if (s[k] == '$' && k + 1 < s.size() && s[k + 1] == '$') {
                out += '$';
                ++k;
            } else if (s[k] == '$' && k + 1 < s.size() && s[k + 1] == '{') {
                std::size_t end = s.find('}', k + 2);
                if (end == std::string::npos) return std::format("{}: an unterminated variable reference in \"{}\"", where, s);
                std::string v = s.substr(k + 2, end - k - 2);
                auto it = vars.find(v);
                if (it == vars.end()) return std::format("Variable '{}' not defined in '{}'", v, where);
                out += it->second;
                k = end;
            } else {
                out += s[k];
            }
        }
        return std::nullopt;
    };
    // Lines, joined across a backslash at their end, without comments.
    std::vector<std::string> lines;
    {
        std::string cur;
        for (std::size_t k = 0; k <= text.size(); ++k) {
            char c = k < text.size() ? text[k] : '\n';
            if (c == '\\' && k + 1 < text.size() && (text[k + 1] == '\n' || text[k + 1] == '\r')) {
                ++k;
                if (text[k] == '\r' && k + 1 < text.size() && text[k + 1] == '\n') ++k;
                continue;
            }
            if (c == '\\' && k + 1 < text.size() && text[k + 1] == '#') {
                cur += '#';
                ++k;
                continue;
            }
            if (c == '\n') {
                if (auto hash = cur.find('#'); hash != std::string::npos) cur.erase(hash);
                lines.push_back(cur);
                cur.clear();
                continue;
            }
            cur += c;
        }
    }
    for (const auto& raw : lines) {
        std::string line = trim(raw);
        if (line.empty()) continue;
        std::size_t k = 0;
        while (k < line.size() && (isAlnum(line[k]) || line[k] == '_' || line[k] == '.')) ++k;
        std::string tag = line.substr(0, k);
        while (k < line.size() && isSpace(line[k])) ++k;
        if (tag.empty() || k >= line.size() || (line[k] != ':' && line[k] != '=')) continue;  // as pkg-config, ignored
        bool variable = line[k] == '=';
        std::string value = trim(std::string_view(line).substr(k + 1));
        if (variable) {
            if (std::any_of(m.variables.begin(), m.variables.end(), [&](const auto& v) { return v.first == tag; })) {
                return std::format("Duplicate definition of variable '{}' in '{}'", tag, where);
            }
            if (!m.tree.empty() && tag == "prefix") {
                origPrefix = value;
                vars[tag] = m.tree;
                m.variables.emplace_back(tag, m.tree);
                continue;
            }
            if (!m.tree.empty()) value = staged(value, origPrefix, m.tree).value_or(value);
            std::string expanded;
            if (auto e = expand(value, expanded)) return *e;
            vars[tag] = expanded;
            m.variables.emplace_back(tag, expanded);
        } else {
            if (m.fields.contains(tag)) return std::format("{}: the field {} is defined twice", where, tag);
            std::string expanded;
            if (auto e = expand(value, expanded)) return *e;
            m.fields[tag == "CFlags" ? "Cflags" : tag] = expanded;
        }
    }
    if (!m.fields.contains("Version")) return std::format("Package '{}' has no Version: field", name);
    return m;
}

std::string NotFound(const std::string& name) { return std::format("Package {} was not found in the pkg-config search path", name); }

std::variant<const Module*, std::monostate, std::string> Resolver::Find(const std::string& name) {
    if (auto it = found_.find(name); it != found_.end()) return static_cast<const Module*>(it->second.get());
    if (name.empty() || name.find('/') != std::string::npos) return std::monostate{};
    for (const auto& d : dirs_) {
        std::string file = filepath::Join(d.dir, name + ".pc").str();
        // Inside a root, read below it (SANDBOX-008).
        const std::string at = root_.empty() ? file : filepath::Join(root_, file).str();
        if (auto [fi, err] = gos::Stat(at); err || !fi->Mode().IsRegular()) continue;
        auto text = util::ReadFile(at);
        if (!text) return std::format("{}: can't be read", file);
        auto m = Parse(*text, name, file, d.relocate);
        if (auto* e = std::get_if<std::string>(&m)) return *e;
        auto [it, added] = found_.emplace(name, std::make_unique<Module>(std::get<Module>(std::move(m))));
        return static_cast<const Module*>(it->second.get());
    }
    return std::monostate{};
}

std::vector<std::string> SyslibSearchDirs(const std::string& pkg_config_path, const std::vector<std::string>& library_dirs, bool image,
                                          const std::string& target) {
    std::vector<std::string> dirs;
    auto add = [&](const std::string& d) {
        if (d.empty()) return;
        std::string n = filepath::Clean(d).str();
        if (std::find(dirs.begin(), dirs.end(), n) == dirs.end()) dirs.push_back(n);
    };
    for (std::size_t k = 0; k <= pkg_config_path.size();) {
        std::size_t colon = pkg_config_path.find(':', k);
        if (colon == std::string::npos) colon = pkg_config_path.size();
        if (colon > k) add(pkg_config_path.substr(k, colon - k));
        k = colon + 1;
    }
    std::vector<std::string> prefixes;
    for (const auto& d : library_dirs) {
        if (d.empty()) continue;
        const std::string dir = filepath::Clean(d).str();
        add(filepath::Join(dir, "pkgconfig").str());
        // The prefix: the directory above its last lib* part.
        std::vector<std::string> parts;
        for (std::size_t k = 0; k <= dir.size();) {
            std::size_t slash = dir.find('/', k);
            if (slash == std::string::npos) slash = dir.size();
            if (slash > k) parts.push_back(dir.substr(k, slash - k));
            k = slash + 1;
        }
        for (std::size_t k = parts.size(); k-- > 0;) {
            if (!parts[k].starts_with("lib")) continue;
            std::string prefix = dir.starts_with("/") ? "/" : "";
            for (std::size_t m = 0; m < k; ++m) prefix = filepath::Join(prefix, parts[m]).str();
            if (std::find(prefixes.begin(), prefixes.end(), prefix) == prefixes.end()) prefixes.push_back(prefix);
            break;
        }
    }
    for (const auto& p : prefixes) add(filepath::Join(p, "share", "pkgconfig").str());
    if (image) {
        if (!target.empty()) add("/usr/local/lib/" + target + "/pkgconfig");
        add("/usr/local/lib/pkgconfig");
        add("/usr/local/share/pkgconfig");
        if (!target.empty()) add("/usr/lib/" + target + "/pkgconfig");
        add("/usr/lib64/pkgconfig");
        add("/usr/lib/pkgconfig");
        add("/usr/share/pkgconfig");
    }
    return dirs;
}

std::variant<Flags, std::string> Collect(Resolver& r, const std::vector<Constraint>& wanted, bool static_) {
    // Each module given, then each it requires, depth first: every module
    // before those it requires, each once.
    std::vector<const Module*> roots;
    for (const auto& c : wanted) {
        auto f = r.Find(c.name);
        if (auto* e = std::get_if<std::string>(&f)) return *e;
        if (std::holds_alternative<std::monostate>(f)) return NotFound(c.name);
        const Module* m = std::get<const Module*>(f);
        if (!Satisfies(m->Field("Version"), c)) return std::format("Requested '{}' but version of {} is {}", c.String(), c.name, m->Field("Version"));
        roots.push_back(m);
    }
    // With private_, those of Requires.private too. Without --static they
    // give only their cflags, as a module's headers may include theirs, and
    // one that isn't found is left out (PKGCONFIG-001 rule 6).
    bool private_ = static_;
    std::vector<const Module*> order;  // built back to front
    std::set<std::string> visited;
    std::function<std::optional<std::string>(const Module*)> visit = [&](const Module* m) -> std::optional<std::string> {
        if (!visited.insert(m->name).second) return std::nullopt;
        const std::string public_ = m->Field("Requires");
        const std::string hidden = private_ ? m->Field("Requires.private") : std::string();
        auto own = ParseConstraints(public_);
        const std::size_t required = std::holds_alternative<std::string>(own) ? 0 : std::get<std::vector<Constraint>>(own).size();
        auto cs = ParseConstraints(public_ + ", " + hidden);
        if (auto* e = std::get_if<std::string>(&cs)) return std::format("{}: {}", m->file, *e);
        // In reverse, as order is built back to front: the modules a
        // Requires line lists come out in its order, as pkg-config gives
        // openssl's Requires: libssl libcrypto as -lssl -lcrypto.
        const auto& constraints = std::get<std::vector<Constraint>>(cs);
        for (auto ci = constraints.rbegin(); ci != constraints.rend(); ++ci) {
            const Constraint& c = *ci;
            auto f = r.Find(c.name);
            if (auto* e = std::get_if<std::string>(&f)) return *e;
            const bool optional = !static_ && static_cast<std::size_t>(&c - constraints.data()) >= required;
            if (std::holds_alternative<std::monostate>(f)) {
                if (optional) continue;
                return std::format("Package '{}', required by '{}', not found", c.name, m->name);
            }
            const Module* dep = std::get<const Module*>(f);
            if (!Satisfies(dep->Field("Version"), c)) {
                if (optional) continue;
                return std::format("Package '{}' requires '{}' but version of {} is {}", m->name, c.String(), c.name, dep->Field("Version"));
            }
            if (auto e = visit(dep)) return e;
        }
        order.push_back(m);
        return std::nullopt;
    };
    for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
        if (auto e = visit(*it)) return *e;
    }
    Flags out;
    out.modules.assign(order.rbegin(), order.rend());
    std::vector<const Module*> headers = out.modules;
    if (!static_) {
        private_ = true;
        order.clear();
        visited.clear();
        for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
            if (auto e = visit(*it)) return *e;
        }
        headers.assign(order.rbegin(), order.rend());
    }
    // A -I or -L that a field writes out, below the module's install tree.
    auto add = [](const Module* m, const std::string& field, std::vector<std::string>& to) {
        for (auto& f : joinedFlags(SplitFlags(field))) {
            if (!m->tree.empty() && (f.starts_with("-I") || f.starts_with("-L"))) {
                if (auto at = staged(std::string_view(f).substr(2), {}, m->tree)) f = f.substr(0, 2) + *at;
            }
            if (!systemFlag(f)) to.push_back(std::move(f));
        }
    };
    std::vector<std::string> cflags, libs;
    for (const Module* m : headers) add(m, m->Field("Cflags"), cflags);
    for (const Module* m : out.modules) add(m, m->Field("Libs") + (static_ ? " " + m->Field("Libs.private") : std::string()), libs);
    out.cflags = withoutRepeats(cflags);
    out.libs = withoutRepeats(libs);
    return out;
}

std::variant<Resolved, std::string> Resolve(Resolver& r, const std::string& module) {
    // One vector for both (MinGW's GCC 16 warns, wrongly, of freeing a
    // temporary one: -Wfree-nonheap-object).
    const std::vector<Constraint> wanted = {Constraint{module, "", ""}};
    auto shared = Collect(r, wanted, false);
    if (auto* e = std::get_if<std::string>(&shared)) return *e;
    auto static_ = Collect(r, wanted, true);
    if (auto* e = std::get_if<std::string>(&static_)) return *e;
    const Flags& f = std::get<Flags>(shared);
    Resolved out;
    out.module = module;
    out.version = f.modules.front()->Field("Version");
    out.variables = f.modules.front()->variables;
    out.cflags = f.cflags;
    out.libs = f.libs;
    out.static_libs = std::get<Flags>(static_).libs;
    return out;
}

std::optional<std::string> RelocateDirs(std::vector<std::string>& flags, const std::function<std::optional<std::string>(const std::string&)>& to) {
    std::optional<std::string> refused;
    for (std::size_t k = 0; k < flags.size(); ++k) {
        if (!flags[k].starts_with("-I") && !flags[k].starts_with("-L")) continue;
        const bool apart = flags[k].size() == 2;
        if (apart && k + 1 >= flags.size()) continue;
        const std::string dir = apart ? flags[k + 1] : flags[k].substr(2);
        auto at = to(dir);
        if (!at) {
            if (!refused) refused = dir;
        } else if (apart) {
            flags[k + 1] = *at;
        } else {
            flags[k] = flags[k].substr(0, 2) + *at;
        }
        if (apart) ++k;
    }
    return refused;
}

std::string InSysroot(const std::string& dir, const std::string& sysroot) {
    // A sysroot's modules name /usr/include, on a Windows client too, where a
    // path without a drive isn't absolute.
    if (sysroot.empty() || !(filepath::IsAbs(dir) || dir.starts_with('/'))) return dir.empty() ? dir : filepath::Clean(dir).str();
    return filepath::Clean(sysroot + "/" + dir).str();
}

std::string Flattened(const Resolved& m) {
    auto escape = [](const std::string& s) {
        std::string out;
        for (char c : s) {
            if (c == '$') out += "$$";
            else if (c == '#') out += "\\#";
            else if (c != '\n' && c != '\r') out += c;
        }
        return out;
    };
    auto join = [&](const std::vector<std::string>& flags) {
        std::string out;
        for (const auto& f : flags) out += (out.empty() ? "" : " ") + escape(QuoteFlag(f));
        return out;
    };
    std::string out;
    for (const auto& [k, v] : m.variables) out += k + "=" + escape(v) + "\n";
    out += "\nName: " + m.module + "\nDescription: " + m.module + "\nVersion: " + escape(m.version) + "\n";
    out += "Cflags: " + join(m.cflags) + "\n";
    out += "Libs: " + join(m.libs) + "\n";
    // With --static, Libs.private after Libs: what --static adds.
    std::vector<std::string> extra;
    for (const auto& l : m.static_libs) {
        if (std::find(m.libs.begin(), m.libs.end(), l) == m.libs.end()) extra.push_back(l);
    }
    out += "Libs.private: " + join(extra) + "\n";
    return out;
}

// ---- a rule.cmake or rule.meson task's libraries (CMAKE-001, MESON-001)

namespace {

// p, cleaned, relative to root if it is root or below it.
std::optional<std::string> below(const std::string& p, const std::string& root) {
    std::string a = filepath::Clean(p).str(), r = filepath::Clean(root).str();
    if (a == r) return std::string(".");
    if (r == "/" && a.starts_with("/")) return a.substr(1);
    if (a.size() > r.size() && a.starts_with(r) && a[r.size()] == '/') return a.substr(r.size() + 1);
    return std::nullopt;
}

bool regularFile(const std::string& p) {
    auto [fi, err] = gos::Stat(p);
    return !err && fi->Mode().IsRegular();
}

// Appends v, removing an earlier copy: the last is kept.
void keepLast(std::vector<std::string>& list, const std::string& v) {
    std::erase(list, v);
    list.push_back(v);
}

const char* librariesHeader = "jolt pkgconfig libraries 1";

}  // namespace

std::variant<Libraries, std::string> TaskLibraries(const std::vector<std::string>& modules, const std::string& out, const std::vector<SearchDir>& dirs,
                                                   const std::vector<std::string>& installs, const std::string& ext) {
    const std::string own = filepath::Join(out, "install").str();
    std::vector<SearchDir> search = {SearchDir{filepath::Join(own, "lib", "pkgconfig").str(), true},
                                     SearchDir{filepath::Join(own, "share", "pkgconfig").str(), true}};
    search.insert(search.end(), dirs.begin(), dirs.end());
    std::vector<Constraint> wanted;
    for (const auto& m : modules) {
        auto cs = ParseConstraints(m);
        if (auto* e = std::get_if<std::string>(&cs)) return std::format("the pkg-config module \"{}\": {}", m, *e);
        for (auto& c : std::get<std::vector<Constraint>>(cs)) wanted.push_back(std::move(c));
    }
    Resolver r(search);
    for (const auto& c : wanted) {
        auto f = r.Find(c.name);
        if (auto* e = std::get_if<std::string>(&f)) return std::format("the pkg-config module \"{}\": {}", c.name, *e);
        if (std::holds_alternative<std::monostate>(f)) {
            return std::format("the pkg-config module \"{}\" isn't in its install tree or its dependencies': {}", c.name, NotFound(c.name));
        }
    }
    auto flags = Collect(r, wanted, true);
    if (auto* e = std::get_if<std::string>(&flags)) {
        std::string names;
        for (const auto& m : modules) names += " " + m;
        return std::format("pkg-config --static --libs{}: {}", names, *e);
    }
    auto inInstalls = [&](const std::string& p) {
        return std::any_of(installs.begin(), installs.end(), [&](const std::string& i) { return below(p, i).has_value(); });
    };
    const std::vector<std::string>& libs = std::get<Flags>(flags).libs;
    std::vector<std::string> searched;  // the -L directories, in order
    for (const auto& f : libs) {
        if (f.starts_with("-L") && f.size() > 2) searched.push_back(f.substr(2));
    }
    searched.push_back(filepath::Join(own, "lib").str());
    Libraries out_;
    for (const auto& f : libs) {
        if (f.starts_with("-L") && f.size() > 2) {
            const std::string dir = f.substr(2);
            if (auto rel = below(dir, out)) {
                if (std::find(out_.libdirs.begin(), out_.libdirs.end(), *rel) == out_.libdirs.end()) out_.libdirs.push_back(*rel);
            } else if (!inInstalls(dir)) {
                if (std::find(out_.flags.begin(), out_.flags.end(), f) == out_.flags.end()) out_.flags.push_back(f);
            }
            continue;
        }
        if (f.starts_with("-l") && f.size() > 2) {
            const std::string name = f.substr(2);
            // -l:<file> names the file itself.
            const std::string file = name.starts_with(":") ? name.substr(1) : "lib" + name + ext;
            std::optional<std::string> found;
            for (const auto& d : searched) {
                if (regularFile(filepath::Join(d, file).str())) {
                    found = filepath::Join(d, file).str();
                    break;
                }
            }
            if (found) {
                if (auto rel = below(*found, out)) {
                    keepLast(out_.files, *rel);
                    continue;
                }
                if (inInstalls(*found)) continue;  // the dependency's artifact links it
            }
            keepLast(out_.libs, name);
            continue;
        }
        if (std::find(out_.flags.begin(), out_.flags.end(), f) == out_.flags.end()) out_.flags.push_back(f);
    }
    return out_;
}

std::string EncodeLibraries(const Libraries& l) {
    std::string s = std::string(librariesHeader) + "\n";
    for (const auto& [kind, list] : {std::pair{"file", &l.files}, std::pair{"libdir", &l.libdirs}, std::pair{"lib", &l.libs}, std::pair{"flag", &l.flags}}) {
        for (const auto& v : *list) s += std::string(kind) + " " + v + "\n";
    }
    return s;
}

std::variant<Libraries, std::string> DecodeLibraries(std::string_view text) {
    Libraries l;
    bool first = true;
    for (std::size_t k = 0; k < text.size();) {
        std::size_t end = std::min(text.find('\n', k), text.size());
        std::string_view line = text.substr(k, end - k);
        k = end + 1;
        if (first) {
            if (line != librariesHeader) return std::string("it isn't a list of libraries");
            first = false;
            continue;
        }
        if (line.empty()) continue;
        std::size_t space = line.find(' ');
        if (space == std::string_view::npos || space + 1 >= line.size()) return std::format("its line \"{}\" is damaged", line);
        std::string_view kind = line.substr(0, space);
        std::string value(line.substr(space + 1));
        if (kind == "file") l.files.push_back(std::move(value));
        else if (kind == "libdir") l.libdirs.push_back(std::move(value));
        else if (kind == "lib") l.libs.push_back(std::move(value));
        else if (kind == "flag") l.flags.push_back(std::move(value));
        else return std::format("its line \"{}\" is damaged", line);
    }
    if (first) return std::string("it is empty");
    return l;
}

// ---- the program

int Main(const std::vector<std::string>& args, const std::vector<SearchDir>& dirs, std::string& out, std::string& err) {
    enum Want : unsigned {
        cflagsI = 1,
        cflagsOther = 2,
        libsL = 4,
        libsl = 8,
        libsOther = 16,
    };
    unsigned want = 0;
    bool modversion = false, static_ = false, printErrors = false, version = false;
    std::optional<std::string> variable, atleastPkgconfig, atleast, exact, max;
    std::string modules;
    const std::vector<std::string> plain = {"--exists",    "--modversion", "--cflags",        "--cflags-only-I", "--cflags-only-other",
                                            "--libs",      "--libs-only-l", "--libs-only-L",  "--libs-only-other", "--static",
                                            "--print-errors", "--short-errors", "--version"};
    const std::vector<std::string> valued = {"--variable", "--atleast-pkgconfig-version", "--atleast-version", "--exact-version", "--max-version"};
    for (std::size_t k = 0; k < args.size(); ++k) {
        const std::string& a = args[k];
        if (a.size() < 2 || a[0] != '-') {
            modules += (modules.empty() ? "" : " ") + a;
            continue;
        }
        std::string name = a.substr(0, a.find('='));
        std::optional<std::string> value;
        if (a.find('=') != std::string::npos) value = a.substr(a.find('=') + 1);
        bool isPlain = !value && std::find(plain.begin(), plain.end(), name) != plain.end();
        bool isValued = std::find(valued.begin(), valued.end(), name) != valued.end();
        if (!isPlain && !isValued) {
            err += std::format("pkg-config: the option {} isn't supported: Jolt's pkg-config answers --exists, --modversion, --cflags, "
                               "--cflags-only-I, --cflags-only-other, --libs, --libs-only-l, --libs-only-L, --libs-only-other, --static, "
                               "--variable, --print-errors, --short-errors, --atleast-pkgconfig-version, --atleast-version, --exact-version "
                               "and --max-version\n",
                               name);
            return 1;
        }
        if (isValued && !value) {
            if (k + 1 >= args.size()) {
                err += std::format("pkg-config: the option {} needs a value\n", name);
                return 1;
            }
            value = args[++k];
        }
        if (name == "--exists") {}  // only the exit status
        else if (name == "--modversion") modversion = true;
        else if (name == "--cflags") want |= cflagsI | cflagsOther;
        else if (name == "--cflags-only-I") want |= cflagsI;
        else if (name == "--cflags-only-other") want |= cflagsOther;
        else if (name == "--libs") want |= libsL | libsl | libsOther;
        else if (name == "--libs-only-l") want |= libsl;
        else if (name == "--libs-only-L") want |= libsL;
        else if (name == "--libs-only-other") want |= libsOther;
        else if (name == "--static") static_ = true;
        else if (name == "--print-errors") printErrors = true;
        else if (name == "--short-errors") {}
        else if (name == "--version") version = true;
        else if (name == "--variable") variable = value;
        else if (name == "--atleast-pkgconfig-version") atleastPkgconfig = value;
        else if (name == "--atleast-version") atleast = value;
        else if (name == "--exact-version") exact = value;
        else if (name == "--max-version") max = value;
    }
    if (version) {
        out += std::string(Version) + "\n";
        return 0;
    }
    if (atleastPkgconfig) return CompareVersions(Version, *atleastPkgconfig) >= 0 ? 0 : 1;
    // Errors are printed unless only whether modules exist was asked, as
    // pkg-config does; --print-errors prints them anyway.
    bool quiet = !modversion && !variable && want == 0;
    auto fail = [&](const std::string& message) {
        if (printErrors || !quiet) err += message + "\n";
        return 1;
    };
    auto parsed = ParseConstraints(modules);
    if (auto* e = std::get_if<std::string>(&parsed)) return fail(*e);
    auto wanted = std::get<std::vector<Constraint>>(parsed);
    if (wanted.empty()) return fail("Must specify package names on the command line");
    Resolver r(dirs);
    // --atleast-version, --exact-version and --max-version: each module's version.
    for (const auto& [v, op] : {std::pair{&atleast, ">="}, std::pair{&exact, "="}, std::pair{&max, "<="}}) {
        if (!*v) continue;
        for (const auto& c : wanted) {
            auto f = r.Find(c.name);
            if (auto* e = std::get_if<std::string>(&f)) return fail(*e);
            if (std::holds_alternative<std::monostate>(f)) return fail(NotFound(c.name));
            if (!Satisfies(std::get<const Module*>(f)->Field("Version"), Constraint{c.name, op, **v})) return 1;
        }
        return 0;
    }
    auto flags = Collect(r, wanted, static_);
    if (auto* e = std::get_if<std::string>(&flags)) return fail(*e);
    const Flags& f = std::get<Flags>(flags);
    if (modversion) {
        for (const auto& c : wanted) out += std::get<const Module*>(r.Find(c.name))->Field("Version") + "\n";
        return 0;
    }
    if (variable) {
        std::string line;
        for (const auto& c : wanted) {
            std::string v = std::get<const Module*>(r.Find(c.name))->Variable(*variable).value_or("");
            if (!v.empty()) line += (line.empty() ? "" : " ") + v;
        }
        out += line + "\n";
        return 0;
    }
    if (want == 0) return 0;  // --exists, or no option
    std::vector<std::string> printed;
    for (const auto& c : f.cflags) {
        bool I = c.starts_with("-I");
        if ((I && (want & cflagsI)) || (!I && (want & cflagsOther))) printed.push_back(c);
    }
    for (const auto& l : f.libs) {
        bool L = l.starts_with("-L"), lib = l.starts_with("-l");
        if ((L && (want & libsL)) || (lib && (want & libsl)) || (!L && !lib && (want & libsOther))) printed.push_back(l);
    }
    std::string line;
    for (const auto& p : printed) line += (line.empty() ? "" : " ") + QuoteFlag(p);
    out += line + "\n";
    return 0;
}

std::vector<SearchDir> JobSearch(const std::string& dir) {
    std::vector<SearchDir> dirs;
    // One directory a line.
    const std::string text = util::ReadFile(filepath::Join(dir, "path").str()).value_or("");
    for (std::size_t k = 0; k < text.size();) {
        std::size_t end = std::min(text.find('\n', k), text.size());
        std::string line = text.substr(k, end - k);
        if (!line.empty()) dirs.push_back(SearchDir{filepath::Clean(line).str(), true});
        k = end + 1;
    }
    dirs.push_back(SearchDir{filepath::Join(dir, "syslib").str(), false});
    return dirs;
}

std::optional<int> ProgramMain(int argc, char** argv) {
    if (argc < 1 || !util::StartedAs(argv[0], "pkg-config")) return std::nullopt;
    std::vector<std::string> args(argv + 1, argv + argc);
    std::string out, err;
#if defined(__linux__)
    const std::string dir = JobDir;
#else
    // The directory above bin, where it is itself (SANDBOX-001 rule 18).
    auto [self, serr] = files::SelfExecutable();
    const std::string dir = serr ? std::string(JobDir) : filepath::Dir(filepath::Dir(paths::FromOS(self)).str()).str();
#endif
    int code = Main(args, JobSearch(dir), out, err);
    // Errors first, then the output, in the order stdio's unbuffered stderr
    // and buffered stdout wrote them to one pipe or file.
    (void)gos::Stderr.WriteString(err);
    (void)gos::Stdout.WriteString(out);
    return code;
}

}  // namespace jolt::pkgconfig
