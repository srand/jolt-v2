#include "lsp/server.hpp"
#include "files/paths.hpp"

#include "builtin/builtin.hpp"
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/workspace.hpp"
#include "engine/discover.hpp"
#include "engine/session.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <set>
#include <format>

namespace jolt::lsp {

namespace json = gopp::json;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace os = gopp::os;
using json::Value;

namespace {

std::string pathOf(const std::string& uri) {
    std::string p = uri.starts_with("file://") ? uri.substr(7) : uri;
    // Percent-decoding of the characters VS Code encodes in paths.
    std::string out;
    for (std::size_t k = 0; k < p.size(); ++k) {
        if (p[k] == '%' && k + 2 < p.size()) {
            out += static_cast<char>(std::stoi(p.substr(k + 1, 2), nullptr, 16));
            k += 2;
        } else {
            out += p[k];
        }
    }
#if defined(_WIN32)
    // file:///C:/ws/a.build names C:/ws/a.build (DSL-002 rule 10).
    if (out.size() >= 3 && out[0] == '/' && std::isalpha(static_cast<unsigned char>(out[1])) && out[2] == ':') out.erase(0, 1);
#endif
    return out;
}

// An LSP position is 0-based; recipes count lines and columns from 1.
Value position(int line, int col) { return Value(Value::object{{"line", line - 1}, {"character", col - 1}}); }

Value range(int line, int col, int endLine, int endCol) {
    return Value(Value::object{{"start", position(line, col)}, {"end", position(endLine, endCol)}});
}

// A diagnostic's severity (LSP 3.17).
constexpr int severityError = 1;
constexpr int severityInformation = 3;

Value diagnostic(const dsl::Error& e, int severity) {
    return Value(Value::object{{"range", range(e.pos.line, e.pos.col, e.pos.line, e.pos.col + 1)},
                               {"severity", severity},
                               {"source", "jolt"},
                               {"message", gopp::string(e.message)}});
}

Value response(const Value& id, Value result) { return Value(Value::object{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}); }

Value errorResponse(const Value& id, int code, const std::string& message) {
    return Value(Value::object{{"jsonrpc", "2.0"}, {"id", id}, {"error", Value(Value::object{{"code", code}, {"message", gopp::string(message)}})}});
}

Value notification(const char* method, Value params) {
    return Value(Value::object{{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}});
}

int lineCount(const std::string& s) {
    int n = 1;
    for (char c : s) n += c == '\n';
    return n;
}

// An error of the session, file:line:col: message, at its position if it is
// in file; otherwise at the first line, naming where it is (IDE-001).
Value sessionDiagnostic(const std::string& error, const std::string& file, int severity = severityError) {
    auto num = [&](std::size_t& at, int& n) {
        std::size_t start = at;
        while (at < error.size() && error[at] >= '0' && error[at] <= '9') ++at;
        if (at == start) return false;
        n = std::stoi(error.substr(start, at - start));
        return true;
    };
    std::string where;
    int line = 0, col = 0;
    std::string message = error;
    if (auto c1 = error.find(':'); c1 != std::string::npos && c1 > 0 && error.find(' ') > c1) {
        std::size_t at = c1 + 1;
        if (num(at, line) && at < error.size() && error[at] == ':' && (++at, num(at, col)) && error.compare(at, 2, ": ") == 0) {
            where = error.substr(0, c1);
            message = error.substr(at + 2);
        }
    }
    if (where == file && line > 0) {
        dsl::Error e{file, {line, col > 0 ? col : 1}, message};
        return diagnostic(e, severity);
    }
    dsl::Error e{file, {1, 1}, error};
    return diagnostic(e, severity);
}

// The lines of a text, without their newlines.
std::vector<std::string> linesOf(const std::string& text) {
    std::vector<std::string> out;
    std::size_t at = 0;
    for (;;) {
        std::size_t nl = text.find('\n', at);
        out.push_back(text.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
        if (nl == std::string::npos) return out;
        at = nl + 1;
    }
}

bool nameChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-'; }

// The name around a column of a line: [start, end).
std::pair<std::size_t, std::size_t> nameAt(const std::string& line, std::size_t col) {
    std::size_t a = std::min(col, line.size()), b = a;
    while (a > 0 && nameChar(line[a - 1])) --a;
    while (b < line.size() && nameChar(line[b])) ++b;
    return {a, b};
}

const engine::Symbol* find(const std::vector<engine::Symbol>& list, const std::string& name) {
    auto it = std::lower_bound(list.begin(), list.end(), name, [](const engine::Symbol& y, const std::string& n) { return y.name < n; });
    return it != list.end() && it->name == name ? &*it : nullptr;
}

// The task of this file whose definition is the last one at or above line
// (1-based): the task block the line is in, if it is in one, or the task an
// override block amends (DSL-028).
const engine::Symbol* enclosingTask(const engine::Symbols& ys, const std::string& file, int line) {
    const engine::Symbol* best = nullptr;
    for (const auto* list : {&ys.tasks, &ys.overrides}) {
        for (const auto& t : *list) {
            if (t.file == file && t.line <= line && (!best || t.line > best->line)) best = &t;
        }
    }
    return best;
}

// The params of the rules (and classes) a task uses.
std::vector<const engine::SymbolParam*> usedParams(const engine::Symbols& ys, const engine::Symbol& task) {
    std::vector<const engine::SymbolParam*> out;
    for (const auto& u : task.uses) {
        const engine::Symbol* r = nullptr;
        if (u.starts_with("rule.")) r = find(ys.rules, u.substr(5));
        if (u.starts_with("class.")) r = find(ys.classes, u.substr(6));
        if (!r) continue;
        for (const auto& p : r->params) out.push_back(&p);
    }
    for (const auto& p : task.params) out.push_back(&p);
    return out;
}

std::string paramText(const engine::SymbolParam& p) {
    std::string s = "param " + p.name + ": " + p.type;
    if (!p.allowed.empty()) s += " in " + p.allowed;
    if (!p.default_value.empty()) s += " = " + p.default_value;
    if (p.per_file) s += " per_file";
    return s;
}

std::string paramsText(const engine::Symbol& y) {
    std::string s;
    for (const auto& p : y.params) s += paramText(p) + "\n";
    return s;
}

Value markdown(const std::string& text) { return Value(Value::object{{"kind", "markdown"}, {"value", gopp::string(text)}}); }

// file:// and the path; on Windows file:///C:/ws/a.build (RFC 8089).
std::string fileUri(const std::string& p) {
#if defined(_WIN32)
    if (!p.starts_with('/')) return "file:///" + p;
#endif
    return "file://" + p;
}

// A builtin rule or preset's file, <builtin>/presets.rules, has the URI
// jolt-builtin:///presets.rules, whose text jolt/builtinSource gives, for
// the editor to show it read-only (IDE-001 rule 7, DSL-032 rule 6).
constexpr std::string_view builtinScheme = "jolt-builtin:///";

Value location(const std::string& root, const engine::Symbol& y) {
    if (y.builtin) {
        const std::string name = y.file.starts_with("<builtin>/") ? y.file.substr(10) : y.file;
        return Value(Value::object{{"uri", gopp::string(std::string(builtinScheme) + name)}, {"range", range(y.line, y.col, y.line, y.col)}});
    }
    return Value(Value::object{{"uri", gopp::string(fileUri(filepath::Join(root, y.file).str()))}, {"range", range(y.line, y.col, y.line, y.col)}});
}

// The innermost bracket ( [ { still open before a position of a line
// (0-based), skipping strings and comments: its line and column.
struct Open {
    int line;
    std::size_t col;
    char c;
};
std::optional<Open> enclosingOpen(const std::vector<std::string>& lines, int line, std::size_t col) {
    int depth = 0;
    for (int l = line; l >= 0; --l) {
        const std::string& text = lines[static_cast<std::size_t>(l)];
        std::size_t end = l == line ? std::min(col, text.size()) : text.size();
        bool quoted = false;
        for (std::size_t k = 0; k < end; ++k) {
            if (text[k] == '"') quoted = !quoted;
            if (text[k] == '#' && !quoted) end = k;
        }
        for (std::size_t k = end; k-- > 0;) {
            char c = text[k];
            if (c == ']' || c == ')' || c == '}') ++depth;
            if (c == '[' || c == '(' || c == '{') {
                if (depth == 0) return Open{l, k, c};
                --depth;
            }
        }
    }
    return std::nullopt;
}

// The text of a line before a column, without trailing spaces.
std::string textBefore(const std::vector<std::string>& lines, const Open& o) {
    std::string s = lines[static_cast<std::size_t>(o.line)].substr(0, o.col);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

// Whether the text before a position is inside an open [ of requires.
bool inRequires(const std::vector<std::string>& lines, int line, std::size_t col) {
    auto o = enclosingOpen(lines, line, col);
    if (!o || o->c != '[') return false;
    std::string b = textBefore(lines, *o);
    if (b.ends_with("+=")) b.resize(b.size() - 2);
    else if (b.ends_with("=")) b.pop_back();
    while (!b.empty() && b.back() == ' ') b.pop_back();
    return b.ends_with("requires");
}

// Whether the text before a position is inside an open [ of a value of a
// class's param of type list<task> (DSL-038), whose entries are requires
// entries: its default, param deps: list<task> = [, or deps = [ and
// deps += [ where a class of the workspace declares deps so.
bool inTaskList(const std::vector<std::string>& lines, int line, std::size_t col, const engine::Symbols& symbols) {
    auto o = enclosingOpen(lines, line, col);
    if (!o || o->c != '[') return false;
    std::string b = textBefore(lines, *o);
    if (b.ends_with("+=")) b.resize(b.size() - 2);
    else if (b.ends_with("=")) b.pop_back();
    else return false;
    while (!b.empty() && b.back() == ' ') b.pop_back();
    if (b.ends_with("list<task>")) return true;
    std::size_t from = b.find_last_of(" \t{");
    const std::string name = from == std::string::npos ? b : b.substr(from + 1);
    if (name.empty()) return false;
    for (const auto& c : symbols.classes) {
        for (const auto& p : c.params) {
            if (p.name == name && p.type == "list<task>") return true;
        }
    }
    return false;
}

// The rule of the use block a { opens, as in use rule.gen.pp { or
// pp = use rule.gen.pp { (DSL-008), or empty if it opens none.
std::string useBlockRule(const std::vector<std::string>& lines, const Open& o) {
    if (o.c != '{') return {};
    std::string b = textBefore(lines, o);
    std::size_t a = b.find_first_not_of(' ');
    if (a == std::string::npos) return {};
    b = b.substr(a);
    if (auto eq = b.find(" = "); eq != std::string::npos && !b.starts_with("use ")) b = b.substr(eq + 3);
    if (!b.starts_with("use rule.") || b.find(' ', 4) != std::string::npos) return {};
    return b.substr(9);
}

// A local of a block (DSL-029): let name[: type] = expr.
struct Local {
    std::string name;
    std::string type;  // as declared, or of a literal value; empty if unknown
    int line;          // 0-based
    std::size_t col;
};

bool wordChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// The let at a column of a line, if one starts there.
std::optional<Local> letAt(const std::string& text, int line, std::size_t k) {
    if (text.compare(k, 4, "let ") != 0 || (k > 0 && wordChar(text[k - 1]))) return std::nullopt;
    std::size_t a = text.find_first_not_of(' ', k + 4);
    if (a == std::string::npos || !(std::isalpha(static_cast<unsigned char>(text[a])) || text[a] == '_')) return std::nullopt;
    std::size_t b = a;
    while (b < text.size() && wordChar(text[b])) ++b;
    Local l{text.substr(a, b - a), "", line, a};
    std::size_t eq = text.find('=', b);
    if (eq == std::string::npos) return std::nullopt;
    std::size_t colon = text.find(':', b);
    auto trim = [](std::string x) {
        while (!x.empty() && x.back() == ' ') x.pop_back();
        x.erase(0, std::min(x.size(), x.find_first_not_of(' ')));
        return x;
    };
    if (colon != std::string::npos && colon < eq) {
        l.type = trim(text.substr(colon + 1, eq - colon - 1));
    } else {
        std::string v = trim(text.substr(eq + 1));
        if (v.starts_with('"')) l.type = "string";
        else if (v.starts_with('[')) l.type = "list";
        else if (v.starts_with('{')) l.type = "map";
        else if (v == "true" || v == "false") l.type = "bool";
        else if (!v.empty() && std::all_of(v.begin(), v.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '-'; })) l.type = "int";
    }
    return l;
}

// The locals visible at a position (0-based): those whose let is on an
// earlier line of the block the position is in or of a block that encloses
// it (DSL-029). A textual scan, which skips strings and comments.
std::vector<Local> visibleLocals(const std::vector<std::string>& lines, int line, std::size_t col) {
    std::vector<std::vector<Local>> frames(1);
    for (int l = 0; l <= line && static_cast<std::size_t>(l) < lines.size(); ++l) {
        const std::string& text = lines[static_cast<std::size_t>(l)];
        std::size_t end = l == line ? std::min(col, text.size()) : text.size();
        bool quoted = false, statement = true;
        for (std::size_t k = 0; k < end; ++k) {
            char c = text[k];
            if (c == '"') quoted = !quoted;
            if (quoted || c == '"') {
                statement = false;
                continue;
            }
            if (c == '#') break;
            if (c == ' ') continue;
            if (statement && l < line) {
                if (auto let = letAt(text, l, k)) frames.back().push_back(*let);
            }
            statement = false;
            if (c == '{') {
                frames.emplace_back();
                statement = true;
            } else if (c == '}' && frames.size() > 1) {
                frames.pop_back();
            }
        }
    }
    std::vector<Local> out;
    for (const auto& f : frames) out.insert(out.end(), f.begin(), f.end());
    return out;
}

const Local* localNamed(const std::vector<Local>& locals, const std::string& name) {
    for (const auto& l : locals) {
        if (l.name == name) return &l;
    }
    return nullptr;
}

// Whether the text before a position is a task line's ':' and the base's
// name: task <name> : <base> (DSL-019).
bool afterTaskColon(const std::string& trimmed) {
    std::string t = trimmed.substr(std::min(trimmed.size(), trimmed.find_first_not_of(' ')));
    if (t.starts_with("abstract ")) t = t.substr(t.find_first_not_of(' ', 9) == std::string::npos ? t.size() : t.find_first_not_of(' ', 9));
    return t.starts_with("task ") && t.ends_with(":");
}

// The result of a task named name (DSL-008).
const engine::SymbolResult* resultOf(const engine::Symbol& task, const std::string& name) {
    for (const auto& r : task.results) {
        if (r.name == name) return &r;
    }
    return nullptr;
}

std::string joinedNames(const std::vector<std::string>& names) {
    std::string s;
    for (const auto& n : names) s += (s.empty() ? "" : ", ") + n;
    return s;
}

}  // namespace

std::optional<std::string> WorkspaceRoot(const std::string& uri) {
    std::string dir = filepath::Dir(pathOf(uri)).str();
    auto ws = engine::FindWorkspace(dir, dir);
    if (ws.index() == 0) return std::get<0>(ws);
    return std::nullopt;
}

std::string WorkspacePath(const std::string& uri) {
    std::string p = pathOf(uri);
    std::string dir = filepath::Dir(p).str();
    auto ws = engine::FindWorkspace(dir, dir);
    if (ws.index() == 0) {
        auto [rel, rerr] = filepath::Rel(std::get<0>(ws), p);
        if (!rerr) return rel.str();
    }
    return p;
}

// A file's contents: an open editor's, or else the file on disk's.
std::optional<std::string> Server::openOrRead(const std::string& path) const {
    for (const auto& [u, t] : documents_) {
        if (pathOf(u) == path) return t;
    }
    auto [data, err] = os::ReadFile(path);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

namespace {

// A file's path relative to a workspace root.
std::string relativeTo(const std::string& root, const std::string& file) {
    auto [rel, rerr] = filepath::Rel(root, file);
    return rerr ? file : rel.str();
}

// A directory after symbolic links are resolved, as the build compares
// included directories (DSL-022); as written if it can't be.
std::string canonical(const std::string& dir) {
    auto [p, err] = filepath::EvalSymlinks(dir);
    return err ? filepath::Clean(dir).str() : p.str();
}

}  // namespace

// Whether the include entries of the jolt.workspace in top reach the
// workspace whose root is target, directly or through the workspaces they
// include, at any depth (IDE-001 rule 1): a directory entry its directory,
// a remote include .jolt/remote/<sha256> below top, where a build in top
// unpacks it (DSL-024).
bool Server::reaches(const std::string& top, const std::string& target) const {
    const std::string want = canonical(target);
    std::vector<std::string> todo{top};
    std::set<std::string> seen{canonical(top)};
    while (!todo.empty()) {
        const std::string dir = todo.back();
        todo.pop_back();
        auto text = openOrRead(filepath::Join(dir, "jolt.workspace").str());
        if (!text) continue;
        auto parsed = dsl::Parse(dsl::SourceFile{"jolt.workspace", *text, dsl::FileKind::workspace});
        if (!parsed.file) continue;
        auto settings = dsl::LoadWorkspaceSettings(*parsed.file);
        auto* ws = std::get_if<dsl::WorkspaceSettings>(&settings);
        if (!ws) continue;
        for (const auto& inc : ws->include) {
            const std::string next = inc.IsRemote() ? filepath::Join(top, ".jolt", "remote", inc.sha256).str() : filepath::Join(dir, inc.dir).str();
            const std::string c = canonical(next);
            if (c == want) return true;
            if (seen.insert(c).second) todo.push_back(next);
        }
    }
    return false;
}

std::optional<Server::Place> Server::place(const std::string& uri) const {
    auto own = WorkspaceRoot(uri);
    if (!own) return std::nullopt;
    Place p{*own, {}, *own};
    // Up from the file's own workspace root: the jolt.workspace nearest
    // the file system's root whose include entries reach it.
    for (std::string d = filepath::Dir(*own).str();; d = filepath::Dir(d).str()) {
        if (auto [fi, err] = os::Stat(filepath::Join(d, "jolt.workspace")); !err && fi->Mode().IsRegular() && reaches(d, *own)) p.root = d;
        if (filepath::Dir(d).str() == d) break;
    }
    p.path = relativeTo(p.root, pathOf(uri));
    return p;
}

void Server::SetEmit(Send emit) {
    std::lock_guard lock(mu_);
    emit_ = std::move(emit);
}

void Server::SetOptions(engine::SessionOptions base) {
    std::lock_guard lock(mu_);
    base_ = std::move(base);
}

void Server::Wait() {
    std::shared_ptr<gopp::sync::WaitGroup> running;
    {
        std::lock_guard lock(mu_);
        running = running_;
    }
    running->Wait();
}

void Server::Close() {
    std::shared_ptr<gopp::sync::WaitGroup> running;
    {
        std::lock_guard lock(mu_);
        for (auto& [uri, p] : passes_) p.interrupts.trySend(int(engine::CancelBuild));
        passes_.clear();
        emit_ = nullptr;
        running = running_;
    }
    running->Wait();
}

// Decides what happens to the check jobs of a document whose diagnostics
// read checks (DSL-044 rule 11), and whether those without an answer are
// being run. A document that is opened or saved has its check jobs looked
// up in the local cache and run if they are missing; one that is changed
// has them looked up only. The check jobs still running for the document
// are cancelled when its evaluation reads none of them any more. Called
// with mu_ held.
bool Server::planChecks(const std::string& uri, const std::string& root, const std::string& path, const engine::SessionOptions& opts,
                        const std::vector<engine::CheckAnswer>& checks, Trigger trigger) {
    if (!emit_) return false;
    std::set<std::string> keys;
    bool missing = false;
    bool fresh = false;  // a check without an answer that no pass of the document covers
    auto running = passes_.find(uri);
    for (const auto& c : checks) {
        keys.insert(c.key);
        if (c.state != engine::CheckAnswer::State::missing) continue;
        missing = true;
        if (running == passes_.end() || !running->second.keys.contains(c.key)) fresh = true;
    }
    if (running != passes_.end()) {
        Pass& p = running->second;
        const bool shares = std::any_of(keys.begin(), keys.end(), [&](const std::string& k) { return p.keys.contains(k); });
        if (shares) {
            if (trigger == Trigger::opened || trigger == Trigger::saved) p.again = true;
            else if (trigger == Trigger::changed && fresh && !p.again) p.again = false;
            return p.run;
        }
        // No check it runs is read any more.
        p.interrupts.trySend(int(engine::CancelBuild));
        passes_.erase(running);
    }
    if (trigger == Trigger::answered || keys.empty()) return false;
    const bool run = trigger != Trigger::changed;
    if (!run && !missing) return false;
    Pass p;
    p.id = ++passCount_;
    p.run = run;
    p.missing = missing;
    p.keys = std::move(keys);
    p.interrupts = gopp::make_chan<int>(4);
    engine::SessionOptions o = opts;
    o.check_answers = nullptr;
    o.interrupts = p.interrupts;
    const int id = p.id;
    passes_[uri] = std::move(p);
    running_->Add(1);
    gopp::go([this, uri, root, path, o = std::move(o), id, run, done = running_] {
        checksEnded(uri, root, id, engine::RunRecipeChecks(o, path, run));
        done->Done();
    });
    return run;
}

// The check jobs of a document's tasks were looked up, and run if asked
// to: the answers are the server's from now on, and the document gets the
// diagnostics that waited for them.
void Server::checksEnded(const std::string& uri, const std::string& root, int id, std::vector<engine::CheckAnswer> got) {
    std::lock_guard lock(mu_);
    auto it = passes_.find(uri);
    if (it == passes_.end() || it->second.id != id) return;  // cancelled
    const std::optional<bool> again = it->second.again;
    bool publish = it->second.missing || again.has_value();
    passes_.erase(it);
    auto answers = std::make_shared<std::map<std::string, engine::CheckAnswer>>();
    if (auto have = answers_.find(root); have != answers_.end()) *answers = *have->second;
    for (auto& a : got) {
        auto old = answers->find(a.key);
        if (a.state == engine::CheckAnswer::State::missing) {
            // What the server had isn't what the local cache has now.
            if (old != answers->end()) {
                answers->erase(old);
                publish = true;
            }
            continue;
        }
        if (old == answers->end() || old->second.state != a.state || old->second.result != a.result || old->second.error != a.error) publish = true;
        (*answers)[a.key] = std::move(a);
    }
    answers_[root] = std::move(answers);
    if (!documents_.contains(uri) || !emit_ || !publish) return;
    const Trigger next = !again ? Trigger::answered : *again ? Trigger::saved : Trigger::changed;
    emit_(diagnostics(uri, next));
}

Value Server::diagnostics(const std::string& uri, Trigger trigger) {
    Value::array list;
    const std::string& text = documents_.at(uri);
    auto at = place(uri);
    std::string path = at ? at->path : WorkspacePath(uri);
    dsl::SourceFile src{path, text, dsl::KindOf(path)};
    // Syntax errors (DSL-001), then non-canonical formatting (DSL-017),
    // which a remote include's files are exempt from (DSL-017 rule 14).
    dsl::ParseResult r = dsl::Parse(src);
    if (r.error) {
        list.push_back(diagnostic(*r.error, 1));
    } else if (at) {
        if (!path.starts_with(".jolt/remote/")) {
            if (auto e = dsl::CheckFormat(src)) list.push_back(diagnostic(*e, 2));
        }
        // Evaluation errors (IDE-001), from the open documents' contents,
        // in the outermost workspace that includes the file's (rule 1).
        engine::SessionOptions opts = base_;
        opts.cwd = at->root;
        // Every open document below the root, also one of a workspace it
        // includes (DSL-022, DSL-030), by its path relative to the root.
        for (const auto& [u, t] : documents_) {
            auto [rel, rerr] = filepath::Rel(at->root, pathOf(u));
            if (rerr || rel.str() == ".." || rel.str().starts_with("../")) continue;
            opts.sources[rel.str()] = t;
        }
        if (auto have = answers_.find(at->root); have != answers_.end()) opts.check_answers = have->second;
        auto checked = engine::CheckRecipe(opts, path);
        for (const auto& err : checked.errors) list.push_back(sessionDiagnostic(err, path));
        // The checks without an answer (DSL-044 rule 11): an information
        // diagnostic at each call, while its task has no other.
        const bool running = planChecks(uri, at->root, path, opts, checked.checks, trigger);
        for (const auto& c : checked.checks) {
            if (c.state != engine::CheckAnswer::State::missing) continue;
            const std::string what = running ? std::format("the check {} is running: the diagnostics of its task follow when it has its result", c.call)
                                             : std::format("the check {} has no result yet: saving the file or building the task runs it", c.call);
            list.push_back(sessionDiagnostic(std::format("{}:{}:{}: {}", c.file, c.line, c.col, what), path, severityInformation));
        }
        symbols_[at->own] = std::move(checked.symbols);
        checkedIn_[at->own] = at->root;
    } else if (auto e = dsl::CheckFormat(src)) {
        list.push_back(diagnostic(*e, 2));
    }
    return notification("textDocument/publishDiagnostics", Value(Value::object{{"uri", gopp::string(uri)}, {"diagnostics", Value(std::move(list))}}));
}

Value Server::formatting(const std::string& uri, bool& failed, std::string& error) const {
    const std::string& text = documents_.at(uri);
    std::string path = WorkspacePath(uri);
    auto f = dsl::Format(dsl::SourceFile{path, text, dsl::KindOf(path)});
    if (auto* e = std::get_if<dsl::SyntaxError>(&f)) {
        failed = true;
        error = e->String();
        return Value();
    }
    const std::string& formatted = std::get<std::string>(f);
    if (formatted == text) return Value(Value::array{});
    // One edit replacing the whole document, as jolt fmt writes it.
    Value edit(Value::object{{"range", range(1, 1, lineCount(text) + 1, 1)}, {"newText", gopp::string(formatted)}});
    return Value(Value::array{edit});
}

Value Server::completion(const std::string& uri, int line, int character) const {
    Value::array items;
    auto at = place(uri);
    auto ys = at ? symbols_.find(at->own) : symbols_.end();
    if (ys == symbols_.end() || !documents_.contains(uri)) return Value(std::move(items));
    // Relative to the root it was checked in, as the symbols' files are.
    const std::string path = relativeTo(checkedIn_.at(at->own), pathOf(uri));
    auto lines = linesOf(documents_.at(uri));
    if (line < 0 || static_cast<std::size_t>(line) >= lines.size()) return Value(std::move(items));
    const std::string& text = lines[static_cast<std::size_t>(line)];
    std::size_t col = std::min(static_cast<std::size_t>(character), text.size());
    std::string before = text.substr(0, col);
    auto [start, end] = nameAt(text, col);
    std::string typed = text.substr(start, col - start);

    // Items replace what is typed of the name, from after a prefix.
    auto add = [&](const std::string& label, int kind, std::size_t from, const std::string& detail) {
        Value item(Value::object{
            {"label", gopp::string(label)},
            {"kind", kind},
            {"textEdit", Value(Value::object{{"range", range(line + 1, static_cast<int>(from) + 1, line + 1, static_cast<int>(col) + 1)},
                                             {"newText", gopp::string(label)}})},
            {"filterText", gopp::string(label)},
        });
        if (!detail.empty()) item.AsObject()["detail"] = Value(gopp::string(detail));
        items.push_back(std::move(item));
    };
    constexpr int kindModule = 9, kindClass = 7, kindField = 5, kindConstant = 21, kindFunction = 3, kindKeyword = 14, kindVariable = 6;
    std::string trimmed = before.substr(0, start);
    while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
    bool afterUse = trimmed.ends_with("use");
    // use final preset.<name> (DSL-020, IDE-001 rule 11).
    bool afterUseFinal = trimmed.ends_with("use final");
    const engine::Symbol* task = enclosingTask(ys->second, path, line + 1);
    // The first part of a dotted name being typed: a result or a family.
    std::string head = typed.find('.') == std::string::npos ? std::string() : typed.substr(0, typed.find('.'));
    const engine::SymbolResult* result = task && !head.empty() ? resultOf(*task, head) : nullptr;
    // The use block the position is in (DSL-008), and whether it is in
    // the list of its inherit statement.
    auto open = enclosingOpen(lines, line, start);
    bool inInherit = open && open->c == '[' && textBefore(lines, *open).ends_with("inherit");
    if (inInherit) open = enclosingOpen(lines, open->line, open->col);
    const engine::Symbol* useRule = nullptr;
    if (open) {
        if (auto r = useBlockRule(lines, *open); !r.empty()) useRule = find(ys->second.rules, r);
    }
    // The task-scope addresses <family>.<name> of the params of the rules a
    // task uses, from after a statement's start (DSL-008).
    auto addAddresses = [&](const std::string& prefix) {
        std::set<std::string> seen;
        for (const auto* p : usedParams(ys->second, *task)) {
            const std::string& n = p->address.empty() ? p->name : p->address;
            if (n.starts_with(prefix) && seen.insert(n).second) add(n, kindField, start, paramText(*p));
        }
    };
    // Whether the dotted name typed after a statement's start begins with a
    // family that an address of a used rule's param has.
    bool family = false;
    if (task && !head.empty() && !trimmed.empty()) {
        for (const auto* p : usedParams(ys->second, *task)) family = family || p->address.starts_with(head + ".");
    }
    if ((afterUse || afterUseFinal) && typed.starts_with("preset.")) {
        // The workspace's presets and the builtin ones (DSL-020, DSL-032).
        for (const auto& p : ys->second.presets) add(p.name, kindModule, start + 7, p.builtin ? "builtin preset" : "preset");
    } else if (afterUseFinal) {
        add("preset.", kindModule, start, "");
    } else if (afterUse && typed.starts_with("rule.")) {
        for (const auto& r : ys->second.rules) add(r.name, kindFunction, start + 5, "rule");
    } else if (afterUse && typed.starts_with("class.")) {
        for (const auto& c : ys->second.classes) add(c.name, kindClass, start + 6, "class");
    } else if (afterUse && typed.starts_with("config.")) {
        // use config.<name> pins a task's configuration (DSL-007).
        for (const auto& c : ys->second.configs) add(c.name, kindConstant, start + 7, "configuration");
    } else if (afterUse) {
        add("rule.", kindModule, start, "");
        add("class.", kindModule, start, "");
        add("config.", kindModule, start, "");
        add("preset.", kindModule, start, "");
    } else if (trimmed.ends_with("@") || trimmed.ends_with("default_config =")) {
        for (const auto& c : ys->second.configs) add(c.name, kindConstant, start, "configuration");
    } else if (afterTaskColon(trimmed)) {
        // The base of a derived task, which may be abstract (DSL-019).
        for (const auto& t : ys->second.tasks) add(t.name, kindModule, start, t.abstract_ ? "abstract task" : "task");
    } else if (inRequires(lines, line, start) || inTaskList(lines, line, start, ys->second)) {
        // An abstract task can't be required (DSL-019); an entry of a
        // list<task> is a requires entry (DSL-038).
        for (const auto& t : ys->second.tasks) {
            if (!t.abstract_) add(t.name, kindModule, start, "task");
        }
    } else if (result) {
        // The fields of a result: the names its rule provides (DSL-008).
        if (auto* r = find(ys->second.rules, result->rule)) {
            for (const auto& n : r->provides) add(n, kindField, start + head.size() + 1, "provided by rule." + r->name);
        }
    } else if (family) {
        // A family's task-scope values, read on the right side (DSL-008).
        addAddresses(head + ".");
    } else if (useRule && inInherit) {
        // inherit [std, warnings] names the rule's params (DSL-008).
        for (const auto& p : useRule->params) add(p.name, kindField, start, paramText(p));
    } else if (useRule && trimmed.ends_with("inherit")) {
        add("none", kindKeyword, start, "");
    } else if (useRule && trimmed.empty()) {
        // A statement in a use block: the rule's params by short name.
        for (const auto& p : useRule->params) add(p.name, kindField, start, paramText(p));
        add("inherit", kindKeyword, start, "");
    } else if (trimmed.empty() && task) {
        // A statement in a task block: the params of the rules it uses, by
        // their task-scope address (DSL-008).
        addAddresses("");
    }
    // none where a value of an optional type is expected (DSL-033): the
    // right side of = for a param or a let of type T?, or its default.
    if (head.empty() && trimmed.ends_with("=") && !trimmed.ends_with("==") && !trimmed.ends_with("!=") && !trimmed.ends_with("+=")) {
        std::string lhs = trimmed.substr(0, trimmed.size() - 1);
        while (!lhs.empty() && lhs.back() == ' ') lhs.pop_back();
        lhs.erase(0, std::min(lhs.size(), lhs.find_first_not_of(' ')));
        bool optional = false;
        std::string type;  // of what the value is given to, as written
        if (auto colon = lhs.find(':'); colon != std::string::npos) {
            // param <name>: T? = and let <name>: T? =
            optional = lhs.ends_with("?") && (lhs.starts_with("param ") || lhs.starts_with("let "));
            if (lhs.starts_with("param ") || lhs.starts_with("let ")) type = lhs.substr(colon + 1);
        } else if (lhs.find(' ') == std::string::npos && !lhs.empty()) {
            const engine::SymbolParam* p = nullptr;
            if (useRule) {
                for (const auto& q : useRule->params) {
                    if (q.name == lhs) p = &q;
                }
            }
            if (!p && task) {
                for (const auto* q : usedParams(ys->second, *task)) {
                    if ((q->address.empty() ? q->name : q->address) == lhs) p = q;
                }
            }
            optional = p && p->type.ends_with("?");
            if (p) type = p->type;
        }
        if (optional) add("none", kindKeyword, start, "no value");
        // The names of an enum type where a value of it is expected
        // (DSL-041 rule 12).
        type.erase(0, std::min(type.size(), type.find_first_not_of(' ')));
        if (type.starts_with("enum") && type.find('{') != std::string::npos && type.find('}') != std::string::npos) {
            const std::string names = type.substr(type.find('{') + 1, type.find('}') - type.find('{') - 1);
            for (std::size_t k = 0; k < names.size();) {
                std::size_t comma = names.find(',', k);
                if (comma == std::string::npos) comma = names.size();
                std::string name = names.substr(k, comma - k);
                name.erase(0, std::min(name.size(), name.find_first_not_of(' ')));
                while (!name.empty() && name.back() == ' ') name.pop_back();
                if (!name.empty()) add(name, kindConstant, start, "a value of " + type);
                k = comma + 1;
            }
        }
    }
    // The locals visible where an expression may stand, as on the right
    // side of a statement (DSL-029).
    if (!afterUse && !afterUseFinal && head.empty() && !trimmed.empty() && !inInherit && !trimmed.ends_with("@") && !afterTaskColon(trimmed) &&
        !inRequires(lines, line, start) && !inTaskList(lines, line, start, ys->second) && trimmed.find('=') != std::string::npos) {
        for (const auto& l : visibleLocals(lines, line, start)) add(l.name, kindVariable, start, l.type.empty() ? "local" : "local: " + l.type);
    }
    return Value(Value::object{{"isIncomplete", false}, {"items", Value(std::move(items))}});
}

Value Server::hover(const std::string& uri, int line, int character) const {
    auto where = place(uri);
    auto ys = where ? symbols_.find(where->own) : symbols_.end();
    if (ys == symbols_.end() || !documents_.contains(uri)) return Value();
    const std::string path = relativeTo(checkedIn_.at(where->own), pathOf(uri));
    auto lines = linesOf(documents_.at(uri));
    if (line < 0 || static_cast<std::size_t>(line) >= lines.size()) return Value();
    const std::string& text = lines[static_cast<std::size_t>(line)];
    auto [start, end] = nameAt(text, static_cast<std::size_t>(character));
    if (start == end) return Value();
    std::string name = text.substr(start, end - start);
    const engine::Symbol* task = enclosingTask(ys->second, path, line + 1);
    // The rule of the use block the name is on the left side of (DSL-008).
    const engine::Symbol* useRule = nullptr;
    bool lhs = name.find('.') == std::string::npos && text.find_first_not_of(' ') == start;
    if (auto open = lhs ? enclosingOpen(lines, line, start) : std::nullopt) {
        if (auto r = useBlockRule(lines, *open); !r.empty()) useRule = find(ys->second.rules, r);
    }
    auto at = [&](const engine::Symbol& y) { return y.builtin ? std::string("builtin ") + y.file : std::format("{} line {}", y.file, y.line); };
    std::string md;
    auto locals = visibleLocals(lines, line, start);
    if (auto own = letAt(text, line, start >= 4 ? start - 4 : 0); own && own->col == start) locals.push_back(*own);
    const Local* local = localNamed(locals, name.substr(0, name.find('.')));
    if (local && start + local->name.size() >= static_cast<std::size_t>(character)) {
        // A local: its type and its let (DSL-029).
        md = std::format("**local {}**{}{}\n\n{} line {}", local->name, local->type.empty() ? "" : ": ", local->type, path, local->line + 1);
        end = start + local->name.size();
    } else if (name.starts_with("rule.")) {
        if (auto* r = find(ys->second.rules, name.substr(5))) md = std::format("**rule {}**\n\n{}{}```jolt\n{}```\n\n{}", r->name, r->doc, r->doc.empty() ? "" : "\n\n", paramsText(*r), at(*r));
    } else if (name.starts_with("preset.")) {
        // A preset's values and the presets it uses (DSL-020, DSL-032).
        if (auto* p = find(ys->second.presets, name.substr(7))) {
            std::string body;
            for (const auto& st : p->statements) body += st + "\n";
            md = std::format("**{}preset {}**\n\n{}{}```jolt\n{}```\n\n{}", p->builtin ? "builtin " : "", p->name, p->doc, p->doc.empty() ? "" : "\n\n", body, at(*p));
        }
    } else if (name.starts_with("class.")) {
        if (auto* c = find(ys->second.classes, name.substr(6))) md = std::format("**class {}**\n\n{}{}```jolt\n{}```\n\n{}", c->name, c->doc, c->doc.empty() ? "" : "\n\n", paramsText(*c), at(*c));
    } else if (const engine::SymbolResult* res = task ? resultOf(*task, name.substr(0, name.find('.'))) : nullptr) {
        // A result: its rule and its fields (DSL-008).
        md = std::format("**result {}** = use rule.{}", res->name, res->rule);
        if (auto* r = find(ys->second.rules, res->rule)) md += std::format("\n\nfields: {}\n\n{}", r->provides.empty() ? "none" : joinedNames(r->provides), at(*r));
    } else if (auto* t = find(ys->second.tasks, name)) {
        md = std::format("**task {}**\n\n{}{}{}", t->name, t->doc, t->doc.empty() ? "" : "\n\n", at(*t));
    } else if (useRule) {
        // A param of the use block's rule, by its short name (DSL-008).
        for (const auto& p : useRule->params) {
            if (p.name != name) continue;
            md = std::format("```jolt\n{}\n```{}{}", paramText(p), p.doc.empty() ? "" : "\n\n", p.doc);
            break;
        }
    } else if (task) {
        for (const auto* p : usedParams(ys->second, *task)) {
            if ((p->address.empty() ? p->name : p->address) != name) continue;
            md = std::format("```jolt\n{}\n```{}{}", paramText(*p), p->doc.empty() ? "" : "\n\n", p->doc);
            break;
        }
    }
    if (md.empty()) {
        if (auto* h = find(ys->second.hosts, name)) md = std::format("**host {}**\n\n{}", h->name, at(*h));
        else if (auto* l = find(ys->second.syslibs, name)) md = std::format("**syslib {}**\n\n{}", l->name, at(*l));
    }
    if (md.empty()) return Value();
    return Value(Value::object{{"contents", markdown(md)}, {"range", range(line + 1, static_cast<int>(start) + 1, line + 1, static_cast<int>(end) + 1)}});
}

Value Server::definition(const std::string& uri, int line, int character) const {
    auto where = place(uri);
    auto ys = where ? symbols_.find(where->own) : symbols_.end();
    if (ys == symbols_.end() || !documents_.contains(uri)) return Value();
    // The root of the workspace the symbols' files are relative to.
    const std::string& root = checkedIn_.at(where->own);
    auto lines = linesOf(documents_.at(uri));
    if (line < 0 || static_cast<std::size_t>(line) >= lines.size()) return Value();
    const std::string& text = lines[static_cast<std::size_t>(line)];
    std::size_t col = static_cast<std::size_t>(character);
    // A local: its let (DSL-029), also from inside a string's ${...}.
    {
        auto [a, b] = nameAt(text, col);
        std::string n = text.substr(a, b - a);
        const auto locals = visibleLocals(lines, line, a);
        if (const Local* l = n.empty() ? nullptr : localNamed(locals, n.substr(0, n.find('.')));
            l && a + l->name.size() >= col) {
            int ln = l->line + 1, c = static_cast<int>(l->col) + 1;
            return Value(Value::object{{"uri", gopp::string(uri)}, {"range", range(ln, c, ln, c)}});
        }
    }
    // A path in a string: the file, relative to the recipe's directory. A
    // path in a class is relative to each component that applies the class
    // (DSL-010), so it names no one file.
    {
        std::size_t open = std::string::npos;
        bool quoted = false;
        for (std::size_t k = 0; k < text.size() && k <= col; ++k) {
            if (text[k] == '"') {
                quoted = !quoted;
                open = quoted ? k : std::string::npos;
            }
        }
        std::size_t close = open == std::string::npos ? std::string::npos : text.find('"', open + 1);
        if (close != std::string::npos && col < close) {
            std::string s = text.substr(open + 1, close - open - 1);
            if (!s.empty() && s.find("${") == std::string::npos && !uri.ends_with(".classes")) {
                std::string p = filepath::Join(filepath::Dir(pathOf(uri)), s).str();
                if (auto [fi, serr] = os::Stat(p); !serr && fi->Mode().IsRegular()) {
                    return Value(Value::object{{"uri", gopp::string(fileUri(p))}, {"range", range(1, 1, 1, 1)}});
                }
            }
            return Value();
        }
    }
    auto [start, end] = nameAt(text, col);
    if (start == end) return Value();
    std::string name = text.substr(start, end - start);
    const engine::Symbol* y = nullptr;
    if (name.starts_with("rule.")) y = find(ys->second.rules, name.substr(5));
    else if (name.starts_with("class.")) y = find(ys->second.classes, name.substr(6));
    else if (name.starts_with("preset.")) y = find(ys->second.presets, name.substr(7));
    if (!y) y = find(ys->second.tasks, name);
    if (!y) y = find(ys->second.hosts, name);
    if (!y) y = find(ys->second.syslibs, name);
    if (!y) return Value();
    return location(root, *y);
}

std::vector<Value> Server::Handle(const Value& m) {
    std::vector<Value> out;
    Handle(m, [&](const Value& v) { out.push_back(v); });
    return out;
}

void Server::Handle(const Value& m, const Send& send) {
    // What the server says between messages waits until these are sent.
    std::lock_guard lock(mu_);
    handle(m, send);
}

void Server::handle(const Value& m, const Send& send) {
    struct Out {
        const Send& send;
        void push_back(const Value& v) { send(v); }
    } out{send};
    std::string method = m["method"].IsString() ? std::string(m["method"].AsString()) : std::string();
    const Value& id = m["id"];
    const Value& params = m["params"];
    bool request = !id.IsNull();

    if (method == "initialize") {
        Value caps(Value::object{
            // Full documents, and when one is saved (DSL-044 rule 11).
            {"textDocumentSync", Value(Value::object{{"openClose", true}, {"change", 1}, {"save", true}})},
            {"documentFormattingProvider", true},
            {"completionProvider", Value(Value::object{{"triggerCharacters", Value(Value::array{".", "@", "[", " "})}})},
            {"hoverProvider", true},
            {"definitionProvider", true},
        });
        out.push_back(response(id, Value(Value::object{{"capabilities", caps}, {"serverInfo", Value(Value::object{{"name", "jolt"}})}})));
    } else if (method == "shutdown") {
        shutdown_ = true;
        out.push_back(response(id, Value()));
    } else if (method == "exit") {
        exited_ = true;
    } else if (method == "textDocument/didOpen") {
        std::string uri(params["textDocument"]["uri"].AsString());
        documents_[uri] = std::string(params["textDocument"]["text"].AsString());
        out.push_back(diagnostics(uri, Trigger::opened));
    } else if (method == "textDocument/didChange") {
        std::string uri(params["textDocument"]["uri"].AsString());
        const auto& changes = params["contentChanges"].AsArray();
        if (!changes.empty()) documents_[uri] = std::string(changes.back()["text"].AsString());
        out.push_back(diagnostics(uri, Trigger::changed));
    } else if (method == "textDocument/didSave") {
        // The check jobs that its diagnostics wait for run now (DSL-044
        // rule 11).
        std::string uri(params["textDocument"]["uri"].AsString());
        if (documents_.contains(uri)) out.push_back(diagnostics(uri, Trigger::saved));
    } else if (method == "textDocument/didClose") {
        std::string uri(params["textDocument"]["uri"].AsString());
        documents_.erase(uri);
        // No open document reads its check jobs any more.
        if (auto p = passes_.find(uri); p != passes_.end()) {
            p->second.interrupts.trySend(int(engine::CancelBuild));
            passes_.erase(p);
        }
        out.push_back(notification("textDocument/publishDiagnostics", Value(Value::object{{"uri", gopp::string(uri)}, {"diagnostics", Value(Value::array{})}})));
    } else if (method == "textDocument/formatting") {
        std::string uri(params["textDocument"]["uri"].AsString());
        if (!documents_.contains(uri)) {
            out.push_back(errorResponse(id, -32602, "the document isn't open"));
        } else {
            bool failed = false;
            std::string error;
            Value edits = formatting(uri, failed, error);
            // A document with a syntax error isn't formatted (IDE-001).
            if (failed) out.push_back(errorResponse(id, -32803, error));
            else out.push_back(response(id, std::move(edits)));
        }
    } else if (method == "textDocument/completion" || method == "textDocument/hover" || method == "textDocument/definition") {
        std::string uri(params["textDocument"]["uri"].AsString());
        int line = static_cast<int>(params["position"]["line"].AsNumber());
        int character = static_cast<int>(params["position"]["character"].AsNumber());
        if (method == "textDocument/completion") out.push_back(response(id, completion(uri, line, character)));
        else if (method == "textDocument/hover") out.push_back(response(id, hover(uri, line, character)));
        else out.push_back(response(id, definition(uri, line, character)));
    } else if (method == "jolt/builtinSource") {
        // The text of a builtin rules file that a definition's
        // jolt-builtin: URI names, shown read-only (DSL-032 rule 6).
        std::string uri = params["uri"].IsString() ? std::string(params["uri"].AsString()) : std::string();
        std::optional<std::string> text;
        // As the client may write it, jolt-builtin:/presets.rules too.
        if (std::size_t at = uri.find_first_not_of('/', 13); uri.starts_with("jolt-builtin:") && at != std::string::npos) {
            const std::string file = "<builtin>/" + uri.substr(at);
            for (const auto& [name, t] : builtin::RuleFiles()) {
                if (name == file) text = t;
            }
        }
        if (text) out.push_back(response(id, Value(gopp::string(*text))));
        else out.push_back(errorResponse(id, -32602, "no builtin file has the URI " + uri));
    } else if (request) {
        out.push_back(errorResponse(id, -32601, "method not found: " + method));
    }
}

int Serve(gopp::io::Reader& in, gopp::io::Writer& out) {
    Server server;
    // One message at a time: the server calls it for its answers to a
    // message and for what it says between messages, never for both at
    // once.
    const Server::Send write = [&out](const Value& reply) {
        auto [data, merr] = json::Marshal(reply);
        if (merr) return;
        std::string header = std::format("Content-Length: {}\r\n\r\n", data.size());
        out.Write(gopp::as_bytes(std::string_view(header)));
        out.Write(data);
    };
    server.SetEmit(write);
    std::string buf;
    bool eof = false;
    // More of the input, until it has at least n bytes or ends.
    auto fill = [&](std::size_t n) {
        std::array<gopp::byte, 65536> chunk;
        while (buf.size() < n && !eof) {
            auto [got, err] = in.Read(std::span<gopp::byte>(chunk.data(), chunk.size()));
            buf.append(reinterpret_cast<const char*>(chunk.data()), static_cast<std::size_t>(got));
            if (err) eof = true;
        }
    };
    while (!server.Exited()) {
        // Headers up to an empty line, then Content-Length bytes of JSON.
        std::size_t end;
        while ((end = buf.find("\r\n\r\n")) == std::string::npos && !eof) fill(buf.size() + 1);
        if (end == std::string::npos) break;
        std::size_t length = 0;
        std::string headers = buf.substr(0, end);
        if (auto at = headers.find("Content-Length:"); at != std::string::npos) length = std::stoul(headers.substr(at + 15));
        buf.erase(0, end + 4);
        fill(length);
        if (buf.size() < length) break;
        std::string body = buf.substr(0, length);
        buf.erase(0, length);
        Value message;
        if (json::Unmarshal(std::string_view(body), &message)) continue;
        server.Handle(message, write);
    }
    server.Close();
    return server.ShuttingDown() ? 0 : 1;
}

}  // namespace jolt::lsp
