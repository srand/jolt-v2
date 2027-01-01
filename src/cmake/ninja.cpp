#include "cmake/ninja.hpp"
#include "files/paths.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <set>
#include <sstream>
#include <string_view>

#include <gopp/path/filepath.hpp>

namespace jolt::cmake::ninja {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// ---- parsing (the subset of Ninja's manifest format that build tools write)

// A value with variable references, evaluated once its scope is known.
struct EvalString {
    std::vector<std::pair<bool, std::string>> parts;  // (is a variable, text or name)
    bool empty() const { return parts.empty(); }
};

struct Rule {
    std::string name;
    std::map<std::string, EvalString> bindings;
};

struct Env {
    std::map<std::string, std::string> vars;
    std::map<std::string, Rule> rules;
    std::shared_ptr<Env> parent;

    std::optional<std::string> lookup(const std::string& name) const {
        for (const Env* e = this; e; e = e->parent.get()) {
            if (auto it = e->vars.find(name); it != e->vars.end()) return it->second;
        }
        return std::nullopt;
    }
    const Rule* rule(const std::string& name) const {
        for (const Env* e = this; e; e = e->parent.get()) {
            if (auto it = e->rules.find(name); it != e->rules.end()) return &it->second;
        }
        return nullptr;
    }
};

std::string evaluate(const EvalString& s, const std::function<std::string(const std::string&)>& lookup) {
    std::string out;
    for (const auto& [var, text] : s.parts) out += var ? lookup(text) : text;
    return out;
}

struct Failure {
    std::string message;
};

// Ninja's shell quoting of $in and $out.
std::string shellEscaped(const std::string& p) {
    bool safe = !p.empty() && std::all_of(p.begin(), p.end(), [](unsigned char c) { return std::isalnum(c) || std::strchr("_+-./", c); });
    if (safe) return p;
    std::string out = "'";
    for (char c : p) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

// Ninja's quoting of $in and $out on Windows, as CommandLineToArgvW reads it.
std::string commandLineEscaped(const std::string& p) {
    if (!p.empty() && p.find_first_of(" \"") == std::string::npos) return p;
    std::string out = "\"";
    std::size_t slashes = 0;
    for (char c : p) {
        if (c == '\\') {
            ++slashes;
        } else {
            if (c == '"') out.append(slashes + 1, '\\');
            slashes = 0;
        }
        out += c;
    }
    out.append(slashes, '\\');
    return out + "\"";
}

// Ninja's canonical form of a path: no "." parts, and ".." resolved where it can be.
std::string canonical(const std::string& p) {
    if (p.empty()) return p;
    return filepath::Clean(p).str();
}

struct PendingEdge {
    std::string rule;
    std::vector<std::string> outs, ins;  // evaluated where the build statement is
    std::size_t explicitOuts = 0, implicitOuts = 0;
    std::size_t explicitIns = 0, implicitIns = 0, orderOnly = 0;
    std::map<std::string, std::string> bindings;  // evaluated in the file's scope
    std::shared_ptr<Env> env;
    std::string file;
    int line = 0;
};

class Parser {
public:
    Parser(const ReadFile& read, Graph& g, bool windows) : read_(read), g_(g), windows_(windows) {}

    void parseFile(const std::string& file, const std::shared_ptr<Env>& env, int depth) {
        if (depth > 64) throw Failure{std::format("{}: include and subninja nest more than 64 deep", file)};
        auto text = read_(file);
        if (!text) throw Failure{std::format("{}: the file doesn't exist", file)};
        Lexer lx{file, *text};
        while (!lx.done()) {
            lx.skipBlankLines();
            if (lx.done()) break;
            if (lx.atIndent()) lx.fail("expected a statement, not an indented line");
            std::string word = lx.identifier();
            if (word.empty()) lx.fail("expected a statement: build, rule, default, pool, include, subninja or a variable");
            if (word == "rule") {
                parseRule(lx, *env);
            } else if (word == "build") {
                parseBuild(lx, env);
            } else if (word == "default") {
                lx.skipSpaces();
                bool any = false;
                while (!lx.atEol()) {
                    EvalString p = lx.path();
                    if (p.empty()) lx.fail("expected a target after default");
                    g_.defaults.push_back(canonical(evaluate(p, lookupIn(*env))));
                    any = true;
                    lx.skipSpaces();
                }
                if (!any) lx.fail("expected a target after default");
                lx.eol();
            } else if (word == "pool") {
                lx.skipSpaces();
                if (lx.identifier().empty()) lx.fail("expected a pool name");
                lx.eol();
                while (lx.atIndent()) {
                    lx.skipSpaces();
                    auto [k, v] = lx.binding();
                    (void)k;
                    (void)v;
                }
            } else if (word == "include" || word == "subninja") {
                lx.skipSpaces();
                EvalString p = lx.path();
                if (p.empty()) lx.fail(std::format("expected a file name after {}", word));
                lx.eol();
                std::string path = canonical(evaluate(p, lookupIn(*env)));
                if (word == "include") {
                    parseFile(path, env, depth + 1);
                } else {
                    auto child = std::make_shared<Env>();
                    child->parent = env;
                    parseFile(path, child, depth + 1);
                }
            } else {
                // A variable: name = value, evaluated now.
                lx.skipSpaces();
                if (!lx.accept('=')) lx.fail(std::format("expected \"=\" after the variable name \"{}\"", word));
                lx.skipSpaces();
                EvalString v = lx.value();
                lx.eol();
                env->vars[word] = evaluate(v, lookupIn(*env));
            }
        }
    }

    // Expands each edge's rule once every file is parsed.
    void finish() {
        for (auto& pe : pending_) {
            Edge e;
            e.rule = pe.rule;
            e.outputs = pe.outs;
            e.explicit_outputs = pe.explicitOuts;
            e.inputs = pe.ins;
            e.explicit_inputs = pe.explicitIns;
            if (e.rule != "phony") {
                const Rule* r = pe.env->rule(e.rule);
                std::set<std::string> expanding;
                std::function<std::string(const std::string&)> var = [&](const std::string& name) -> std::string {
                    if (name == "in" || name == "out" || name == "in_newline") {
                        std::string s;
                        std::size_t n = name == "out" ? e.explicit_outputs : e.explicit_inputs;
                        const auto& list = name == "out" ? e.outputs : e.inputs;
                        for (std::size_t k = 0; k < n; ++k) s += (k ? (name == "in_newline" ? "\n" : " ") : "") + (windows_ ? commandLineEscaped(list[k]) : shellEscaped(list[k]));
                        return s;
                    }
                    if (auto it = pe.bindings.find(name); it != pe.bindings.end()) return it->second;
                    if (auto it = r->bindings.find(name); it != r->bindings.end()) {
                        if (!expanding.insert(name).second) throw Failure{std::format("{}:{}: the variable \"{}\" refers to itself", pe.file, pe.line, name)};
                        std::string v = evaluate(it->second, var);
                        expanding.erase(name);
                        return v;
                    }
                    return pe.env->lookup(name).value_or("");
                };
                e.command = var("command");
                e.description = var("description");
                e.depfile = var("depfile");
                e.deps = var("deps");
                e.msvc_deps_prefix = var("msvc_deps_prefix");
                e.dyndep = var("dyndep");
                e.generator = !var("generator").empty();
            }
            g_.edges.push_back(std::move(e));
        }
    }

private:
    const ReadFile& read_;
    Graph& g_;
    const bool windows_;
    std::vector<PendingEdge> pending_;

    static std::function<std::string(const std::string&)> lookupIn(const Env& env) {
        return [&env](const std::string& n) { return env.lookup(n).value_or(""); };
    }

    struct Lexer {
        std::string file;
        const std::string& s;
        std::size_t i = 0;
        int line = 1;

        bool done() const { return i >= s.size(); }
        [[noreturn]] void fail(const std::string& what) const { throw Failure{std::format("{}:{}: {}", file, line, what)}; }
        char peek() const { return i < s.size() ? s[i] : '\0'; }
        bool accept(char c) {
            if (peek() != c) return false;
            ++i;
            return true;
        }
        // $ followed by a line break continues the line; the next line's
        // leading spaces are skipped.
        bool continuation() {
            if (peek() == '$' && i + 1 < s.size() && (s[i + 1] == '\n' || (s[i + 1] == '\r' && i + 2 < s.size() && s[i + 2] == '\n'))) {
                i += s[i + 1] == '\r' ? 3 : 2;
                ++line;
                while (peek() == ' ') ++i;
                return true;
            }
            return false;
        }
        void skipSpaces() {
            for (;;) {
                if (peek() == ' ') {
                    ++i;
                } else if (!continuation()) {
                    return;
                }
            }
        }
        // Blank lines and comment lines.
        void skipBlankLines() {
            for (;;) {
                std::size_t j = i;
                while (j < s.size() && s[j] == ' ') ++j;
                if (j < s.size() && s[j] == '#') {
                    while (j < s.size() && s[j] != '\n') ++j;
                }
                if (j < s.size() && s[j] == '\r') ++j;
                if (j < s.size() && s[j] == '\n') {
                    i = j + 1;
                    ++line;
                    continue;
                }
                if (j >= s.size()) i = j;
                return;
            }
        }
        bool atIndent() {
            skipBlankLines();
            return !done() && peek() == ' ';
        }
        bool atEol() const { return done() || peek() == '\n' || peek() == '\r' || peek() == '#'; }
        void eol() {
            skipSpaces();
            if (peek() == '#') {
                while (!done() && peek() != '\n') ++i;
            }
            accept('\r');
            if (done()) return;
            if (!accept('\n')) fail(std::format("expected the end of the line, not \"{}\"", std::string(1, peek())));
            ++line;
        }
        static bool identChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.'; }
        std::string identifier() {
            std::size_t from = i;
            while (identChar(peek())) ++i;
            return s.substr(from, i - from);
        }
        // name = value on an indented line.
        std::pair<std::string, EvalString> binding() {
            std::string k = identifier();
            if (k.empty()) fail("expected a variable name");
            skipSpaces();
            if (!accept('=')) fail(std::format("expected \"=\" after the variable name \"{}\"", k));
            skipSpaces();
            EvalString v = value();
            eol();
            return {k, v};
        }
        EvalString value() { return eval(false); }
        EvalString path() { return eval(true); }
        // A value up to the end of the line, or a path up to a space, ":"
        // or "|", with $ escapes and variable references.
        EvalString eval(bool isPath) {
            EvalString out;
            std::string text;
            auto flush = [&] {
                if (!text.empty()) out.parts.emplace_back(false, std::move(text));
                text.clear();
            };
            for (;;) {
                char c = peek();
                if (done() || c == '\n' || c == '\r') break;
                if (isPath && (c == ' ' || c == ':' || c == '|')) break;
                if (c != '$') {
                    text += c;
                    ++i;
                    continue;
                }
                if (continuation()) continue;
                ++i;
                char n = peek();
                if (n == '$' || n == ' ' || n == ':') {
                    text += n;
                    ++i;
                } else if (n == '{') {
                    ++i;
                    std::size_t from = i;
                    while (identChar(peek())) ++i;
                    std::string name = s.substr(from, i - from);
                    if (name.empty() || !accept('}')) fail("expected a variable name and \"}\" after \"${\"");
                    flush();
                    out.parts.emplace_back(true, name);
                } else if (std::isalnum(static_cast<unsigned char>(n)) || n == '_' || n == '-') {
                    std::size_t from = i;
                    while (std::isalnum(static_cast<unsigned char>(peek())) || peek() == '_' || peek() == '-') ++i;
                    flush();
                    out.parts.emplace_back(true, s.substr(from, i - from));
                } else {
                    fail("expected a variable, \"$$\", \"$ \", \"$:\" or a line break after \"$\"");
                }
            }
            flush();
            return out;
        }
    };

    void parseRule(Lexer& lx, Env& env) {
        lx.skipSpaces();
        std::string name = lx.identifier();
        if (name.empty()) lx.fail("expected a rule name after rule");
        lx.eol();
        if (env.rules.contains(name) || name == "phony") lx.fail(std::format("the rule \"{}\" is defined twice", name));
        Rule r;
        r.name = name;
        while (lx.atIndent()) {
            lx.skipSpaces();
            auto [k, v] = lx.binding();
            r.bindings[k] = std::move(v);
        }
        if (!r.bindings.contains("command")) lx.fail(std::format("the rule \"{}\" has no command", name));
        env.rules.emplace(name, std::move(r));
    }

    void parseBuild(Lexer& lx, const std::shared_ptr<Env>& env) {
        PendingEdge pe;
        pe.file = lx.file;
        pe.line = lx.line;
        std::vector<EvalString> outs, ins;
        auto list = [&](std::vector<EvalString>& to) {
            std::size_t n = 0;
            for (;;) {
                lx.skipSpaces();
                EvalString p = lx.path();
                if (p.empty()) return n;
                to.push_back(std::move(p));
                ++n;
            }
        };
        pe.explicitOuts = list(outs);
        if (lx.peek() == '|' && !(lx.i + 1 < lx.s.size() && lx.s[lx.i + 1] == '|')) {
            ++lx.i;
            pe.implicitOuts = list(outs);
        }
        if (outs.empty()) lx.fail("expected an output after build");
        if (!lx.accept(':')) lx.fail("expected \":\" after the outputs of build");
        lx.skipSpaces();
        pe.rule = lx.identifier();
        if (pe.rule.empty()) lx.fail("expected a rule name after \":\"");
        if (pe.rule != "phony" && !env->rule(pe.rule)) lx.fail(std::format("there is no rule named \"{}\"", pe.rule));
        pe.explicitIns = list(ins);
        auto group = [&](const char* mark) {
            std::size_t len = std::strlen(mark);
            if (lx.s.compare(lx.i, len, mark) != 0) return std::size_t{0};
            // "|" isn't the start of "||" or "|@".
            if (len == 1 && lx.i + 1 < lx.s.size() && (lx.s[lx.i + 1] == '|' || lx.s[lx.i + 1] == '@')) return std::size_t{0};
            lx.i += len;
            return list(ins);
        };
        pe.implicitIns = group("|");
        pe.orderOnly = group("||");
        std::vector<EvalString> validations;
        if (lx.s.compare(lx.i, 2, "|@") == 0) {
            lx.i += 2;
            list(validations);
        }
        lx.eol();
        while (lx.atIndent()) {
            lx.skipSpaces();
            auto [k, v] = lx.binding();
            pe.bindings[k] = evaluate(v, lookupIn(*env));
        }
        // Its paths, with its own variables before the file's.
        auto lookup = [&](const std::string& name) { return pe.bindings.contains(name) ? pe.bindings.at(name) : env->lookup(name).value_or(""); };
        for (const auto& p : outs) pe.outs.push_back(canonical(evaluate(p, lookup)));
        for (const auto& p : ins) pe.ins.push_back(canonical(evaluate(p, lookup)));
        pe.env = env;
        pending_.push_back(std::move(pe));
    }
};

// ---- import

bool pathChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || std::strchr("._-+/~@%", c); }

// Whether t[k] continues a path: also "=" when no "/" follows it, as in a
// dependency's directory "zlib+pic=true" (ENGINE-004), while "=" before "/"
// still ends one, as in "-ffile-prefix-map=/a=/b".
bool continuesPath(const std::string& t, std::size_t k) { return pathChar(t[k]) || (t[k] == '=' && (k + 1 == t.size() || t[k + 1] != '/')); }

// Whether an absolute path may follow these letters after a "-" with nothing
// between, as in -I/abs or -isystem/abs. After others the letters begin a
// relative path joined to its flag: Meson's -Isrc/libfoo.a.p names no
// /libfoo.a.p (MESON-002).
bool takesJoinedPath(std::string_view letters) {
    static constexpr std::string_view flags[] = {
        "isystem", "iquote", "idirafter", "include", "imacros", "isysroot", "iprefix", "iwithprefix", "iwithprefixbefore", "iframework",
        "MF", "MT", "MQ",                                      // gcc and clang
        "FI", "Fo", "Fd", "Fe", "Fp", "Fa", "Fi", "Tc", "Tp",  // clang-cl and cl, which take - for /
    };
    return letters.size() == 1 || std::find(std::begin(flags), std::end(flags), letters) != std::end(flags);
}

// Whether a command makes a thin archive, which names its members by their
// paths and doesn't hold them: ar (gcc-ar, x86_64-linux-gnu-ar, llvm-ar-21)
// with the modifier T, as Meson archives a library it doesn't install (ar
// csrDT), or with --thin.
bool makesThinArchive(const std::string& command) {
    std::istringstream words(command);
    bool ar = false;         // in the arguments of ar
    bool operation = false;  // the next one that isn't a --option is its operation
    for (std::string w; words >> w;) {
        if (w == "&&" || w == "||" || w == ";" || w == "|") {
            ar = operation = false;
            continue;
        }
        if (ar) {
            if (w == "--thin") return true;
            if (operation && !w.starts_with("--")) {
                if (w.find('T') != std::string::npos) return true;
                operation = false;
            }
            continue;
        }
        while (!w.empty() && std::strchr("'\"", w.back())) w.pop_back();
        std::string name = w.substr(w.find_last_of("/\\'\"") + 1);
        if (name.ends_with(".exe")) name.resize(name.size() - 4);
        if (auto version = name.find_last_not_of("0123456789."); version != std::string::npos && name[version] == '-') name.resize(version);
        ar = operation = name == "ar" || name.ends_with("-ar");
    }
    return false;
}

// The scheme of a URL whose "//" starts at t[i], as "https" in
// "https://tukaani.org/xz/", or "" if none does.
std::string schemeBefore(const std::string& t, std::size_t i) {
    if (i < 2 || t[i - 1] != ':' || i + 1 >= t.size() || t[i + 1] != '/') return {};
    std::size_t s = i - 1;
    while (s > 0 && (std::isalnum(static_cast<unsigned char>(t[s - 1])) || std::strchr("+.-", t[s - 1]))) --s;
    if (!std::isalpha(static_cast<unsigned char>(t[s]))) return {};
    return t.substr(s, i - 1 - s);
}

// Whether a file is a shared library by its name: libz.so or libz.so.1.3.
bool isSharedLibrary(const std::string& p) {
    const std::string name = p.substr(p.rfind('/') + 1);
    const auto at = name.find(".so");
    return at != std::string::npos && (at + 3 == name.size() || name[at + 3] == '.');
}

bool below(const std::string& p, const std::string& dir) { return p == dir || (p.size() > dir.size() && p.starts_with(dir) && p[dir.size()] == '/'); }

// A relative path of an edge, cleaned, with the ../ parts that leave the
// build directory kept (NINJA-001 rule 6).
std::string relativeOut(const std::string& p) { return filepath::Clean(p).str(); }

// A Windows absolute path with / for its separators (NINJA-001 rule 6).
std::string forwardSlashes(std::string p) {
    std::replace(p.begin(), p.end(), '\\', '/');
    return p;
}

// A path of an edge as an absolute path. The build directory of a graph made
// on Windows is on a drive, and so may its paths be.
std::string absoluteFrom(const std::string& build_dir, const std::string& p) {
    if (IsWindowsAbsolute(build_dir)) {
        const std::string f = forwardSlashes(p);
        return canonical(IsWindowsAbsolute(f) || f.starts_with("/") ? f : build_dir + "/" + f);
    }
    return p.starts_with("/") ? canonical(p) : canonical(build_dir + "/" + p);
}

}  // namespace

bool IsSlashOption(const std::string& token, const std::function<bool(const std::string& path)>& exists) {
    if (token.size() < 2 || token[0] != '/' || !std::isalpha(static_cast<unsigned char>(token[1]))) return false;
    if (exists && exists(token)) return false;
    const std::string word = token.substr(0, token.find_first_of("/\\", 1));
    return !(exists && word != token && exists(word));
}

bool IsWindowsAbsolute(const std::string& p) {
    if (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' && (p[2] == '\\' || p[2] == '/')) return true;
    return p.size() >= 3 && p[0] == '\\' && p[1] == '\\' && p[2] != '\\';
}

std::vector<std::string> DefaultTargets(const Graph& g, const std::string& build_dir) {
    if (!g.defaults.empty()) return g.defaults;
    auto absolute = [&](const std::string& p) { return absoluteFrom(build_dir, p); };
    std::set<std::string> read;
    for (const auto& e : g.edges) {
        for (const auto& in : e.inputs) read.insert(absolute(in));
    }
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& e : g.edges) {
        if (e.generator) continue;
        for (const auto& p : e.outputs) {
            if (!read.contains(absolute(p)) && seen.insert(absolute(p)).second) out.push_back(p);
        }
    }
    return out;
}

std::vector<std::string> TargetFiles(const Graph& g, const ImportOptions& o) {
    auto absolute = [&](const std::string& p) { return absoluteFrom(o.build_dir, p); };
    std::map<std::string, std::size_t> producer;
    for (std::size_t k = 0; k < g.edges.size(); ++k) {
        for (const auto& p : g.edges[k].outputs) producer.emplace(absolute(p), k);
    }
    std::vector<std::string> out;
    std::set<std::string> seen, visited;
    std::function<void(const std::string&)> add = [&](const std::string& t) {
        const std::string abs = absolute(t);
        if (!visited.insert(abs).second) return;
        auto it = producer.find(abs);
        if (it == producer.end() || g.edges[it->second].generator) return;
        const Edge& e = g.edges[it->second];
        if (e.phony()) {
            for (const auto& in : e.inputs) add(in);
            return;
        }
        if (!below(abs, o.build_dir) || abs == o.build_dir) return;
        std::string rel = abs.substr(o.build_dir.size() + 1);
        if (seen.insert(rel).second) out.push_back(rel);
    };
    for (const auto& t : o.targets.empty() ? DefaultTargets(g, o.build_dir) : o.targets) add(t);
    return out;
}

namespace {

// The parts of a command joined by &&, as CMake writes a custom command.
std::vector<std::string> joined(const std::string& command) {
    std::vector<std::string> out;
    for (std::size_t from = 0;;) {
        const std::size_t at = command.find(" && ", from);
        out.push_back(command.substr(from, at == std::string::npos ? at : at - from));
        if (at == std::string::npos) return out;
        from = at + 4;
    }
}

// What a custom command's links name, each as an absolute path, if all that
// the command does is make links with cmake -E create_symlink, as LLVM makes
// llvm-strip, a link to llvm-objcopy; else none. Names in quotes, which
// those of targets rarely need, are not read.
std::vector<std::string> createdLinksTargets(const Edge& e, const std::string& build_dir) {
    std::vector<std::string> out;
    if (e.command.find(" -E create_symlink ") == std::string::npos || e.command.find_first_of("'\"\\$`;|<>") != std::string::npos) return out;
    std::string cwd = build_dir;
    for (const auto& part : joined(e.command)) {
        std::istringstream in(part);
        std::vector<std::string> words;
        for (std::string w; in >> w;) words.push_back(w);
        if (words.size() == 1 && words[0] == ":") continue;
        if (words.size() == 2 && words[0] == "cd") {
            cwd = absoluteFrom(cwd, words[1]);
            continue;
        }
        if (words.size() != 5 || words[1] != "-E" || words[2] != "create_symlink") return {};
        const std::string link = absoluteFrom(cwd, words[4]);
        out.push_back(absoluteFrom(link.substr(0, link.rfind('/')), words[3]));
    }
    return out;
}

}  // namespace

bool MakesLinksOnly(const Edge& e) {
    if (e.phony() || e.generator) return false;
    return e.command.find(" -E cmake_symlink_executable ") != std::string::npos || e.command.find(" -E cmake_symlink_library ") != std::string::npos;
}

Graph MergeLinkEdges(const Graph& g, const std::string& build_dir) {
    auto absolute = [&](const std::string& p) { return absoluteFrom(build_dir, p); };
    Graph out = g;
    std::map<std::string, std::size_t> producer;  // absolute output -> edge
    for (std::size_t k = 0; k < out.edges.size(); ++k) {
        for (const auto& p : out.edges[k].outputs) producer.emplace(absolute(p), k);
    }
    std::vector<bool> merged(out.edges.size(), false);
    for (std::size_t k = 0; k < out.edges.size(); ++k) {
        const Edge& links = out.edges[k];
        if (links.phony() || links.generator) continue;
        // A custom command that only makes links to the outputs of one edge.
        if (const auto named = createdLinksTargets(links, build_dir); !named.empty()) {
            auto it = producer.find(named.front());
            if (it == producer.end() || it->second == k || merged[it->second]) continue;
            Edge& target = out.edges[it->second];
            if (target.phony() || target.generator) continue;
            if (!std::all_of(named.begin(), named.end(), [&](const std::string& n) {
                    auto p = producer.find(n);
                    return p != producer.end() && p->second == it->second;
                })) {
                continue;
            }
            const std::size_t to = it->second;
            for (const auto& p : links.outputs) {
                if (std::find(target.outputs.begin(), target.outputs.end(), p) == target.outputs.end()) target.outputs.push_back(p);
                producer[absolute(p)] = to;
            }
            // It reads nothing: its inputs are only what it waits for. The
            // edge's command goes on in the build directory.
            target.command += " && ( " + links.command + " )";
            merged[k] = true;
            continue;
        }
        if (!MakesLinksOnly(links) || links.explicit_inputs == 0) continue;
        // The edge that produces the links' target: its explicit input.
        auto it = producer.find(absolute(links.inputs.front()));
        if (it == producer.end() || it->second == k || merged[it->second]) continue;
        Edge& target = out.edges[it->second];
        if (target.phony() || target.generator || MakesLinksOnly(target)) continue;
        for (const auto& p : links.outputs) {
            if (std::find(target.outputs.begin(), target.outputs.end(), p) == target.outputs.end()) target.outputs.push_back(p);
        }
        // Its other inputs, after the target edge's.
        for (const auto& p : links.inputs) {
            auto from = producer.find(absolute(p));
            if (from != producer.end() && from->second == it->second) continue;
            if (std::find(target.inputs.begin(), target.inputs.end(), p) == target.inputs.end()) target.inputs.push_back(p);
        }
        target.command += " && " + links.command;
        for (const auto& p : links.outputs) producer[absolute(p)] = it->second;
        merged[k] = true;
    }
    std::vector<Edge> kept;
    for (std::size_t k = 0; k < out.edges.size(); ++k) {
        if (!merged[k]) kept.push_back(std::move(out.edges[k]));
    }
    out.edges = std::move(kept);
    return out;
}

std::variant<Graph, std::string> Parse(const std::string& file, const ReadFile& read, bool windows) {
    Graph g;
    try {
        Parser p(read, g, windows);
        p.parseFile(file, std::make_shared<Env>(), 0);
        p.finish();
    } catch (const Failure& f) {
        return f.message;
    }
    return g;
}

std::variant<std::vector<Imported>, std::string> Import(const Graph& graph, const ImportOptions& o) {
    // A path as an absolute path, for comparing paths written either way.
    // On a Windows execution platform, one with a drive letter or of the
    // form \\server\share is absolute too (NINJA-001 rule 6).
    auto isAbsolute = [&](const std::string& p) { return p.starts_with("/") || (o.windows && IsWindowsAbsolute(p)); };
    auto absolute = [&](const std::string& p) {
        // Ninja takes \ for / there.
        const std::string f = o.windows ? forwardSlashes(p) : p;
        return canonical(isAbsolute(f) ? f : o.build_dir + "/" + f);
    };
    auto inBuild = [&](const std::string& abs) { return abs.size() > o.build_dir.size() && below(abs, o.build_dir) ? abs.substr(o.build_dir.size() + 1) : std::string(); };
    Graph g = MergeLinkEdges(graph, o.build_dir);
    std::map<std::string, std::size_t> producer;  // absolute output -> edge
    for (std::size_t k = 0; k < g.edges.size(); ++k) {
        for (const auto& out : g.edges[k].outputs) producer.emplace(absolute(out), k);
    }
    // The links the configure job left out of its artifact, each an output
    // of the edge that outputs what it names, through the others
    // (MESON-002 rule 17).
    std::map<std::size_t, std::vector<std::pair<std::string, std::string>>> linksOf;  // edge -> its links
    if (!o.links.empty()) {
        auto named = [&](const std::string& path, const std::string& target) {
            auto slash = path.rfind('/');
            return absolute(slash == std::string::npos ? target : path.substr(0, slash) + "/" + target);
        };
        std::map<std::string, const std::pair<std::string, std::string>*> byPath;  // absolute path -> link
        for (const auto& l : o.links) byPath.emplace(absolute(l.first), &l);
        for (const auto& l : o.links) {
            if (isAbsolute(l.second)) continue;
            std::string at = named(l.first, l.second);
            for (std::size_t n = 0; byPath.contains(at) && n <= o.links.size(); ++n) at = named(byPath.at(at)->first, byPath.at(at)->second);
            auto it = producer.find(at);
            if (it == producer.end()) continue;
            Edge& e = g.edges[it->second];
            if (e.phony() || e.generator) continue;
            if (std::find(e.outputs.begin(), e.outputs.end(), l.first) == e.outputs.end()) e.outputs.push_back(l.first);
            linksOf[it->second].push_back(l);
        }
        for (const auto& [k, links] : linksOf) {
            for (const auto& l : links) producer.emplace(absolute(l.first), k);
        }
    }
    auto label = [&](const Edge& e) {
        std::string abs = absolute(e.outputs.front());
        std::string rel = inBuild(abs);
        return rel.empty() ? e.outputs.front() : rel;
    };

    // The roots: the targets, or all, and what the install step needs: the
    // inputs of the edge that the install target runs, which the install
    // job replaces.
    std::vector<std::string> roots = o.targets.empty() ? o.default_targets : o.targets;
    for (const auto& t : roots) {
        std::string abs = absolute(t);
        if (!producer.contains(abs) && !(o.configured && o.configured(inBuild(abs)))) return std::format("{} has no target \"{}\"", o.file, t);
    }
    // rule.ninja's build file has no install step (NINJA-001).
    if (auto it = producer.find(absolute("install")); !o.source && it != producer.end() && g.edges[it->second].phony()) {
        for (const auto& in : g.edges[it->second].inputs) {
            auto p = producer.find(absolute(in));
            if (p == producer.end() || g.edges[p->second].phony()) {
                roots.push_back(in);
                continue;
            }
            for (const auto& x : g.edges[p->second].inputs) roots.push_back(x);
        }
    }

    // The files that the configure step read, which the edge that runs it again
    // reads. Each is also the output of a phony edge without inputs, by which
    // CMake and Meson keep Ninja from failing when one is gone: an edge that
    // names one reads the file (CMAKE-002 rule 4).
    std::set<std::string> readByConfigure;
    for (const auto& e : g.edges) {
        if (!e.generator) continue;
        for (const auto& in : e.inputs) readByConfigure.insert(absolute(in));
    }
    // The edges they need, each after the edges it reads the outputs of.
    std::vector<int> state(g.edges.size(), 0);  // 0 not seen, 1 being visited, 2 done
    std::vector<std::size_t> order;
    std::vector<std::size_t> stack;
    std::optional<std::string> error;
    std::function<void(std::size_t)> visit = [&](std::size_t k) {
        if (error || state[k] == 2) return;
        if (state[k] == 1) {
            // ENGINE-INV-001
            std::string cycle;
            auto from = std::find(stack.begin(), stack.end(), k);
            for (auto it = from; it != stack.end(); ++it) cycle += std::format("\"{}\" -> ", label(g.edges[*it]));
            error = std::format("a dependency cycle: {}\"{}\"", cycle, label(g.edges[k]));
            return;
        }
        const Edge& e = g.edges[k];
        if (e.generator) {
            state[k] = 2;  // its outputs are files of the configure job's artifact
            return;
        }
        state[k] = 1;
        stack.push_back(k);
        if (!e.phony() && !e.dyndep.empty()) {
            error = std::format("the edge \"{}\" has dyndep, which isn't supported yet", label(e));
            return;
        }
        for (const auto& in : e.inputs) {
            if (auto p = producer.find(absolute(in)); p != producer.end()) visit(p->second);
            if (error) return;
        }
        stack.pop_back();
        state[k] = 2;
        if (!e.phony()) order.push_back(k);
    };
    for (const auto& r : roots) {
        if (auto p = producer.find(absolute(r)); p != producer.end()) visit(p->second);
        if (error) return *error;
    }

    std::map<std::size_t, std::size_t> position;  // edge -> index among the imported
    for (std::size_t k = 0; k < order.size(); ++k) position[order[k]] = k;
    std::set<std::size_t> thin;  // the edges among them that make thin archives
    for (std::size_t k : order) {
        if (makesThinArchive(g.edges[k].command)) thin.insert(k);
    }
    // The dependency whose staged artifact holds a path, and the path in it.
    // The innermost one, by p's directories, as rule.ninja's dependencies
    // are every file and directory their artifacts stage (NINJA-001).
    std::map<std::string, std::size_t> dependencyAt;
    for (std::size_t k = 0; k < o.dependencies.size(); ++k) dependencyAt.emplace(o.dependencies[k], k);
    auto dependency = [&](const std::string& p) -> std::optional<std::pair<std::size_t, std::string>> {
        if (dependencyAt.empty()) return std::nullopt;
        for (std::string d = p; !d.empty() && d != "/";) {
            if (auto it = dependencyAt.find(d); it != dependencyAt.end()) return std::pair{it->second, p == d ? std::string() : p.substr(d.size() + 1)};
            auto slash = d.rfind('/');
            if (slash == std::string::npos) break;
            d = d.substr(0, slash);
        }
        return std::nullopt;
    };
    auto allowedPath = [&](const std::string& p) {
        if ((!o.source_dir.empty() && below(p, o.source_dir)) || below(p, o.build_dir)) return true;
        if (std::find(o.allowed.begin(), o.allowed.end(), p) != o.allowed.end()) return true;
        for (const auto& d : o.allowed_dirs) {
            if (below(p, d)) return true;
        }
        return std::any_of(o.programs.begin(), o.programs.end(), [&](const auto& x) { return x.first == p; });
    };
    // Below the install directory, in a command.
    auto installed = [&](const std::string& p) { return !o.install_dir.empty() && below(p, o.install_dir); };
    // A workspace file named by its absolute path (NINJA-001 rule 6).
    auto inWorkspace = [&](const std::string& p) {
        return std::any_of(o.workspaces.begin(), o.workspaces.end(), [&](const std::string& w) { return p != w && below(p, w); });
    };
    auto outside = [&](const Edge& e, const std::string& p) {
        if (o.source) {
            return std::format("the edge \"{}\" names \"{}\", which is neither below the build directory, a workspace or a dependency's staged "
                               "artifact, nor the toolchain, a host program the task may use or /bin/sh",
                               label(e), p);
        }
        return std::format("the edge \"{}\" names \"{}\", which is neither below the source or build directory or a dependency's staged artifact, "
                           "nor the toolchain, a host program the task may use or /bin/sh",
                           label(e), p);
    };
    // Programs by the length of their paths, longest first, so that a path
    // that begins with another is replaced whole.
    auto programs = o.programs;
    std::sort(programs.begin(), programs.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });

    std::vector<Imported> out;
    for (std::size_t k : order) {
        const Edge& e = g.edges[k];
        Imported im;
        im.label = label(e);
        im.description = e.description;
        for (const auto& p : e.outputs) {
            std::string rel = inBuild(absolute(p));
            if (rel.empty()) return std::format("the edge \"{}\" has the output \"{}\", which is outside the build directory", im.label, p);
            // rule.ninja's outputs are never written over its source files
            // (NINJA-001 rule 3).
            if (o.source && o.source(rel)) return std::format("the edge \"{}\" has the output \"{}\", which is a source file", im.label, p);
            if (std::find(im.outputs.begin(), im.outputs.end(), rel) == im.outputs.end()) im.outputs.push_back(rel);
        }
        if (e.deps == "gcc" && !e.depfile.empty()) im.depfile = inBuild(absolute(e.depfile));
        // deps = msvc: the headers its /showIncludes output names
        // (NINJA-001 rule 9).
        if (e.deps == "msvc") {
            im.msvc_deps = true;
            im.msvc_deps_prefix = e.msvc_deps_prefix;
        }
        if (auto it = linksOf.find(k); it != linksOf.end()) {
            for (const auto& [path, target] : it->second) im.links.emplace_back(inBuild(absolute(path)), target);
        }
        // Its inputs; a phony input stands for its inputs.
        std::set<std::string> seen;
        // A file or directory of a dependency's staged artifact, read from
        // that artifact (CMAKE-002, MESON-002).
        auto fromDependency = [&](const std::string& abs) {
            auto d = dependency(abs);
            if (!d) return false;
            auto add = [&](FileRef ref) {
                if (std::find(im.inputs.begin(), im.inputs.end(), ref) != im.inputs.end()) return false;
                im.inputs.push_back(std::move(ref));
                return true;
            };
            if (add(FileRef{FileRef::Kind::dependency, d->second, d->first}) && o.loads) {
                for (const auto& [of, path] : o.loads(d->first, d->second)) add(FileRef{FileRef::Kind::dependency, path, of});
            }
            return true;
        };
        std::function<std::optional<std::string>(const std::string&)> input = [&](const std::string& p) -> std::optional<std::string> {
            std::string abs = absolute(p);
            if (!seen.insert(abs).second) return std::nullopt;
            // The directories themselves, as CMake's "phony || .", always exist.
            if (abs == o.build_dir || (!o.source_dir.empty() && abs == o.source_dir)) return std::nullopt;
            if (auto it = producer.find(abs); it != producer.end()) {
                const Edge& x = g.edges[it->second];
                if (x.phony()) {
                    for (const auto& in : x.inputs) {
                        if (auto err = input(in)) return err;
                    }
                    const bool file = readByConfigure.contains(abs) && ((!o.source_dir.empty() && below(abs, o.source_dir)) || dependency(abs));
                    if (!x.inputs.empty() || (!file && (!o.configured || !o.configured(inBuild(abs))))) return std::nullopt;
                } else if (!x.generator) {
                    im.inputs.push_back(FileRef{FileRef::Kind::edge, inBuild(abs), position.at(it->second)});
                    // A program that the project builds is run with the
                    // dependencies' shared libraries it is linked with, by
                    // itself or through the project's own (CMAKE-002 rule 6).
                    if (o.loads && !isSharedLibrary(abs)) {
                        std::set<std::size_t> linked;
                        std::function<void(const Edge&)> libraries = [&](const Edge& by) {
                            for (const auto& in : by.inputs) {
                                const std::string lib = absolute(in);
                                if (!isSharedLibrary(lib)) continue;
                                if (auto p = producer.find(lib); p == producer.end()) fromDependency(lib);
                                else if (linked.insert(p->second).second) libraries(g.edges[p->second]);
                            }
                        };
                        libraries(x);
                    }
                    // What reads a thin archive reads its members, whose
                    // content the archive's doesn't tell.
                    if (thin.contains(it->second)) {
                        for (const auto& in : x.inputs) {
                            if (auto err = input(in)) return err;
                        }
                    }
                    return std::nullopt;
                }
            }
            // rule.ninja's source files: below the build directory, or
            // named relative to it outside it (NINJA-001 rules 3 and 6).
            if (o.source && (below(abs, o.build_dir) || !isAbsolute(p))) {
                std::string rel = below(abs, o.build_dir) ? inBuild(abs) : relativeOut(p);
                // One outside the build directory only where jobs may read
                // it (NINJA-001 rule 6).
                if (!below(abs, o.build_dir) && o.readable && !o.readable(rel)) return outside(e, p);
                if (!o.source(rel)) {
                    return std::format("the edge \"{}\" reads \"{}\", which is missing and which no edge outputs", im.label, p);
                }
                im.inputs.push_back(FileRef{FileRef::Kind::source, rel, 0});
                return std::nullopt;
            }
            if (below(abs, o.build_dir)) {
                std::string rel = inBuild(abs);
                if (!o.configured || !o.configured(rel)) {
                    return std::format("the edge \"{}\" reads \"{}\", which no edge builds and the configure job didn't write", im.label, rel);
                }
                im.inputs.push_back(FileRef{FileRef::Kind::configured, rel, 0});
                return std::nullopt;
            }
            if (!o.source_dir.empty() && below(abs, o.source_dir) && abs != o.source_dir) {
                im.inputs.push_back(FileRef{FileRef::Kind::source, abs.substr(o.source_dir.size() + 1), 0});
                return std::nullopt;
            }
            if (fromDependency(abs)) return std::nullopt;
            if (inWorkspace(abs)) {
                im.inputs.push_back(FileRef{FileRef::Kind::workspace, abs, 0});
                return std::nullopt;
            }
            if (allowedPath(abs)) return std::nullopt;  // a program, which is covered as the toolchain or a host program
            return outside(e, p);
        };
        for (const auto& in : e.inputs) {
            if (auto err = input(in)) return *err;
        }
        // The outputs of the edges before it that its command names, as
        // Meson's link commands name a shared library whose symbols file is
        // the edge's input (MESON-002).
        if (o.command_outputs) {
            std::istringstream words(e.command);
            for (std::string w; words >> w;) {
                while (!w.empty() && (w.front() == '\'' || w.front() == '"')) w.erase(0, 1);
                while (!w.empty() && (w.back() == '\'' || w.back() == '"')) w.pop_back();
                if (w.empty() || w.starts_with("-")) continue;
                std::string abs = absolute(w);
                auto it = producer.find(abs);
                if (it == producer.end() || !position.contains(it->second) || position.at(it->second) >= position.at(k)) continue;
                if (auto err = input(w)) return *err;
            }
        }
        // Its command, with the programs it names by their paths as their
        // placeholders, and no other absolute path outside the source and
        // build directories.
        im.command.push_back(CommandPart{false, e.command});
        for (const auto& [path, placeholder] : programs) {
            std::vector<CommandPart> next;
            for (const auto& part : im.command) {
                if (part.placeholder) {
                    next.push_back(part);
                    continue;
                }
                const std::string& t = part.text;
                std::size_t from = 0;
                for (std::size_t at = t.find(path); at != std::string::npos; at = t.find(path, at + 1)) {
                    bool start = at == 0 || !pathChar(t[at - 1]);
                    bool end = at + path.size() == t.size() || !continuesPath(t, at + path.size());
                    if (!start || !end) continue;
                    if (at > from) next.push_back(CommandPart{false, t.substr(from, at - from)});
                    next.push_back(CommandPart{true, placeholder});
                    from = at + path.size();
                }
                if (from < t.size()) next.push_back(CommandPart{false, t.substr(from)});
            }
            im.command = std::move(next);
        }
        // On an edge with deps = msvc, and on every edge when the execution
        // platform is Windows, a /word that names no existing file or
        // directory is an option, as /c, /Fo or /showIncludes (rule 6).
        const bool slashOptions = o.windows || e.deps == "msvc";
        auto known = [&](const std::string& p) {
            const std::string c = canonical(p);
            return dependency(c).has_value() || allowedPath(c) || inWorkspace(c) || (o.exists && o.exists(p));
        };
        for (const auto& part : im.command) {
            if (part.placeholder) continue;
            const std::string& t = part.text;
            // Where the letters of the option before it end: a path that
            // follows them, as in /I/abs/include, is checked.
            std::size_t afterOption = std::string::npos;
            for (std::size_t i = 0; i < t.size(); ++i) {
                // A Windows absolute path (rule 6), at the start of a word
                // or after a flag such as -I or /I.
                if (o.windows && (t[i] == '\\' || std::isalpha(static_cast<unsigned char>(t[i]))) && IsWindowsAbsolute(t.substr(i, 3))) {
                    std::size_t j = i;
                    while (j > 0 && std::isalpha(static_cast<unsigned char>(t[j - 1]))) --j;
                    const bool atWord = i == 0 || (!pathChar(t[i - 1]) && t[i - 1] != '\\') || i == afterOption ||
                                        (j < i && j > 0 && (t[j - 1] == '-' || t[j - 1] == '/') && (j == 1 || !pathChar(t[j - 2])));
                    if (atWord) {
                        std::size_t end = i;
                        // In quotes it goes on to their end, over spaces.
                        const bool quoted = i > 0 && t[i - 1] == '"';
                        while (end < t.size() && t[end] != '"' && (quoted || (!std::isspace(static_cast<unsigned char>(t[end])) && t[end] != '\''))) ++end;
                        const std::string p = forwardSlashes(t.substr(i, end - i));
                        if (!fromDependency(canonical(p)) && !allowedPath(canonical(p)) && !inWorkspace(canonical(p)) && !installed(canonical(p))) return outside(e, t.substr(i, end - i));
                        i = end;
                        continue;
                    }
                }
                if (t[i] != '/') continue;
                // A URL names no path of the machine (CMAKE-002 rule 7), as
                // xz's -DPACKAGE_URL="https://tukaani.org/xz/", except a file
                // URL, whose path after "file://" is checked.
                const std::string scheme = schemeBefore(t, i);
                if (!scheme.empty() && scheme != "file") {
                    while (i < t.size() && !std::isspace(static_cast<unsigned char>(t[i])) && !std::strchr("\"'\\", t[i])) ++i;
                    continue;
                }
                if (scheme == "file") {
                    i += 2;
                    if (i >= t.size() || t[i] != '/') continue;
                }
                bool start = i == 0 || !pathChar(t[i - 1]) || scheme == "file";
                if (!start) {
                    // After a flag such as -I or -L.
                    std::size_t j = i;
                    while (j > 0 && std::isalpha(static_cast<unsigned char>(t[j - 1]))) --j;
                    start = (j > 0 && t[j - 1] == '-' && (j == 1 || !pathChar(t[j - 2])) && takesJoinedPath(std::string_view(t).substr(j, i - j))) ||
                            i == afterOption;
                }
                if (!start) continue;
                std::size_t end = i;
                while (end < t.size() && continuesPath(t, end)) ++end;
                std::string p = t.substr(i, end - i);
                if (slashOptions && scheme.empty() && IsSlashOption(p, known)) {
                    std::size_t j = i + 1;
                    while (j < t.size() && std::isalpha(static_cast<unsigned char>(t[j]))) ++j;
                    // Not the drive letter of a path that follows, as in /IC:\inc.
                    if (o.windows && j > i + 2 && IsWindowsAbsolute(t.substr(j - 1, 3))) --j;
                    afterOption = j;
                    i = j - 1;
                    continue;
                }
                if (!fromDependency(canonical(p)) && !allowedPath(canonical(p)) && !inWorkspace(canonical(p)) && !installed(canonical(p))) return outside(e, p);
                i = end;
            }
        }
        out.push_back(std::move(im));
    }
    return out;
}

}  // namespace jolt::cmake::ninja
