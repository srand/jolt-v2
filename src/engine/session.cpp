#include "engine/session.hpp"
#include "sbom/sbom.hpp"
#include "files/inputs.hpp"
#include "files/paths.hpp"
#include "files/files.hpp"

#include "autotools/autotools.hpp"
#include "builtin/builtin.hpp"
#include "dsl/classes.hpp"
#include "dsl/config.hpp"
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/python.hpp"
#include "dsl/task.hpp"
#include "dsl/workspace.hpp"
#include "cache/local.hpp"
#include "cache/remote.hpp"
#include "coverage/helper.hpp"
#include "cxx/check.hpp"
#include "cxx/googletest.hpp"
#include "cxx/modules.hpp"
#include "cxx/primitives.hpp"
#include "cxx/resources.hpp"
#include "oci/oci.hpp"
#include "publish/put.hpp"
#include "engine/client_config.hpp"
#include "engine/compdb.hpp"
#include "engine/discover.hpp"
#include "engine/execute.hpp"
#include "dist/client.hpp"
#include "dist/nix_paths.hpp"
#include "dist/push.hpp"
#include "dist/remote_store.hpp"
#include "dist/tree.hpp"
#include "dist/wire.hpp"
#include "download/download.hpp"
#include "golang/modules.hpp"
#include "ninja/ninja.hpp"
#include "golang/primitives.hpp"
#include "perl/modules.hpp"
#include "dotnet/nuget.hpp"
#include "dotnet/primitives.hpp"
#include "dotnet/resolve.hpp"
#include "java/maven.hpp"
#include "java/primitives.hpp"
#include "node/primitives.hpp"
#include "python/packages.hpp"
#include "python/pytest.hpp"
#include "cmake/testrun.hpp"
#include "docs/docs.hpp"
#include "dsl/layout.hpp"
#include "k8s/helm.hpp"
#include "lint/lint.hpp"
#include "rust/crates.hpp"
#include "rust/primitives.hpp"
#include "ident/hash.hpp"
#include "keep/blobs.hpp"
#include "keep/codec.hpp"
#include "keep/store.hpp"
#include "sec/client.hpp"

#include <gopp/chan.hpp>
#include <gopp/context.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#include <gopp/runtime.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// The longest chain of task instances allowed (ENGINE-002).
constexpr std::size_t maxChain = 1000;

std::optional<std::string> readFile(const std::string& p) {
    files::RecordFile(p);  // a recipe or other workspace file jolt monitor watches (ENGINE-017)
    auto [data, err] = os::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

// The error's text, as strerror writes its errno.
std::string errText(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<gopp::syscall::Errno>(err)) return std::strerror(e->Code);
    return err ? std::string(err.Error().view()) : std::string();
}

// p below dir, as std::filesystem's dir / p writes it: p itself if it is
// absolute (on Windows also C:/...), otherwise p after dir and a separator,
// without cleaning.
std::string below(const std::string& dir, const std::string& p) {
    if (!p.empty() && (p.front() == '/' || filepath::IsAbs(p))) return p;
    if (dir.empty()) return p;
    return dir.back() == '/' ? dir + p : dir + "/" + p;
}

// Whether the workspace path p names a file directly in the workspace
// directory dir, not in one of its subdirectories ("" is the root).
bool directlyIn(const std::string& p, const std::string& dir) {
    if (dir.empty()) return p.find('/') == std::string::npos;
    return p.starts_with(dir + "/") && p.find('/', dir.size() + 1) == std::string::npos;
}

// p's directory as std::filesystem's parent_path gives it: "" for a bare
// name, as a recipe at the workspace root has.
std::string parentPath(const std::string& p) {
    auto slash = p.rfind('/');
    if (slash == std::string::npos) return "";
    return slash == 0 ? std::string("/") : p.substr(0, slash);
}

// p's last element as std::filesystem's filename gives it.
std::string fileName(const std::string& p) { return p.substr(p.rfind('/') + 1); }

// p made absolute, with the symbolic links of the part of it that exists
// resolved (std::filesystem's weakly_canonical); an error if a part can't
// be looked at.
std::pair<std::string, gopp::error> weaklyCanonical(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return {p, err};
    std::string head = abs.str(), tail;
    for (;;) {
        auto [real, rerr] = filepath::EvalSymlinks(head);
        if (!rerr) return {tail.empty() ? real.str() : filepath::Join(real, tail).str(), nullptr};
        if (!gopp::errors::Is(rerr, gopp::syscall::ENOENT_) && !gopp::errors::Is(rerr, gopp::syscall::ENOTDIR_)) return {p, rerr};
        std::string parent = filepath::Dir(head).str();
        if (parent == head) return {abs.str(), nullptr};
        tail = tail.empty() ? filepath::Base(head).str() : filepath::Join(filepath::Base(head), tail).str();
        head = parent;
    }
}

// Copies the file from to to, replacing it, with from's permissions
// (std::filesystem's copy_file with overwrite_existing).
gopp::error copyFile(const std::string& from, const std::string& to) {
    auto [in, err] = os::Open(from);
    if (err) return err;
    auto [fi, serr] = in->Stat();
    if (serr) {
        in->Close();
        return serr;
    }
    const os::FileMode mode = fi->Mode() & (os::ModePerm | os::ModeSetuid | os::ModeSetgid | os::ModeSticky);
    auto [out, oerr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, mode);
    if (oerr) {
        in->Close();
        return oerr;
    }
    auto [n, cerr] = gopp::io::Copy(*out, *in);
    in->Close();
    if (!cerr) cerr = out->Chmod(mode);
    if (auto e = out->Close(); !cerr) cerr = e;
    return cerr;
}

// Parses one recipe file and checks its format (DSL-001, DSL-017).
std::variant<dsl::File, std::string> parseRecipe(const std::string& root, const std::string& rel, const std::map<std::string, std::string>& sources,
                                                  ident::Digest* digest = nullptr) {
    std::optional<std::string> text;
    auto editor = sources.find(rel);
    if (editor != sources.end()) {
        text = editor->second;
    } else {
        text = readFile(below(root, rel));
    }
    if (!text) return rel + ": can't read the file";
    if (digest) *digest = ident::HashBytes(*text);  // ENGINE-020 rule 2
    dsl::SourceFile src{rel, *text, dsl::KindOf(rel)};
    dsl::ParseResult r = dsl::Parse(src);
    if (r.error) return r.error->String();
    // An editor reports its own text's format apart (IDE-001).
    if (editor != sources.end()) return std::move(*r.file);
    // A remote include's files, pinned by their SHA-256 and unpacked
    // below .jolt/remote/, are read as they are (DSL-017 rule 14, DSL-024).
    if (rel.starts_with(".jolt/remote/")) return std::move(*r.file);
    auto formatted = dsl::Format(*r.file);
    if (auto* e = std::get_if<dsl::Error>(&formatted)) return e->String();
    if (std::get<std::string>(formatted) != src.text) {
        if (auto e = dsl::CheckFormat(src)) return e->String();
    }
    return std::move(*r.file);
}

// Definitions by the workspace whose rules directory or recipes define
// them, "" for the workspace root's, and by name (DSL-022).
template <typename T>
using Scoped = std::map<std::string, std::map<std::string, T>>;

// The scope of the builtin rules, which every workspace sees.
const std::string builtinScope = "\x01builtin";

// The families DSL-008 rule 3 gives the builtin rules, whether or not
// Jolt ships a rule of the family yet (npm, NODE-001).
bool isListedBuiltinFamily(const std::string& family) {
    static const std::set<std::string> families = {"cxx", "cmake", "meson", "http", "googletest", "oci", "patch", "git", "go", "protobuf",
                                                   "rust", "flatbuffers", "tree", "archive", "autotools", "zig", "pytest", "npm", "java", "ninja", "mkdocs", "doxygen",
                                                   "dotnet", "lint"};
    return families.contains(family);
}

// A definition a workspace's recipes see: its own, or a builtin one.
template <typename T>
const T* findIn(const Scoped<T>& m, const std::string& ws, const std::string& name) {
    for (const std::string* scope : {&ws, &builtinScope}) {
        auto s = m.find(*scope);
        if (s == m.end()) continue;
        if (auto it = s->second.find(name); it != s->second.end()) return &it->second;
    }
    return nullptr;
}

// Every definition a workspace's recipes see, by name.
template <typename T>
std::map<std::string, const T*> visibleTo(const Scoped<T>& m, const std::string& ws) {
    std::map<std::string, const T*> out;
    for (const std::string* scope : {&builtinScope, &ws}) {
        auto s = m.find(*scope);
        if (s == m.end()) continue;
        for (const auto& [name, def] : s->second) out[name] = &def;
    }
    return out;
}

// In an error of a task instance: jolt lsp's diagnostics read a check that
// has no answer yet (DSL-044 rule 11).
constexpr std::string_view PendingCheck = "\x01pending check ";
// Why a job has no result when jolt lsp looks its check jobs up: it runs no
// other job, and its check jobs only when asked to.
constexpr std::string_view NotRun = "\x01not run";

class Session {
public:
    explicit Session(const SessionOptions& opts)
        : opts_(opts),
          build_(Options{opts.keep_going, [this] { buildStopped(); },
                         [this](const JobInfo& j, std::chrono::steady_clock::duration d) { jobFinished(j, d); }}) {}
    // The client's offers end before what they read goes (DIST-001).
    ~Session() {
        finishKept();  // ENGINE-020
        stopOffers();
        removeKept();  // ENGINE-018
    }

    // Writes what destroying it would write: the workspace index and the
    // local cache's records (SessionOptions::exits_after).
    void Finish() {
        finishKept();  // ENGINE-020
        if (executor_) executor_->SaveIndex();
        if (cache_) cache_->Flush();
    }

    // jolt inspect (ENGINE-009): evaluates the request without looking up or
    // running any job, and without changing .jolt/out.
    void SetInspect(InspectLevel level) {
        inspect_ = true;
        // Inspecting changes nothing (ENGINE-009): the check alone keeps nothing for it.
        if (!opts_.kept) keptWrite_ = keptRead_ = false;
        inspectLevel_ = level;
    }
    void SetList() { list_ = true; }
    void SetCheck(std::string file) {
        check_ = file;
        checkFile_ = std::move(file);
        // Diagnostics change nothing in the local cache (IDE-001): they keep nothing.
        keptWrite_ = keptRead_ = false;
    }
    // jolt lsp's check jobs (DSL-044 rule 11): evaluates the tasks of the
    // recipe as SetCheck does, with the local cache and the executor, as
    // jolt inspect has them, and looks up their check jobs; with run, runs
    // those the local cache doesn't have. No other job runs.
    void SetRecipeChecks(std::string file, bool run) {
        SetInspect(InspectLevel::instance);
        keptWrite_ = keptRead_ = false;
        checkFile_ = std::move(file);
        recipeChecks_ = true;
        recipeChecksRun_ = run;
    }
    // The checks the evaluations read, each once, in the order read.
    std::vector<CheckAnswer> TakeCheckAnswers() {
        std::lock_guard lock(checkAnswersMu_);
        return std::move(checkAnswers_);
    }

    // Every task, rule, class, configuration, host program and system
    // library, once Run returned (IDE-001), as the recipes of the checked
    // recipe's workspace name and see them: the workspace root's, or an
    // included workspace's, whose task names resolve as in a build (DSL-030
    // rule 4).
    Symbols TakeSymbols() {
        const std::string view = check_ ? wsOf(*check_) : std::string();
        // The names an included workspace's recipes can write: each task's
        // name as that workspace or one that includes it names it, as the
        // build resolves it.
        std::vector<std::pair<std::string, dsl::TaskDef>> viewTasks;
        if (!view.empty()) {
            std::set<std::string> names;
            {
                std::lock_guard lock(mu_);
                std::vector<std::string> fulls;
                for (const auto& [name, t] : tasks_) fulls.push_back(name);
                for (const auto& [ws, scope] : hidden_) {
                    for (const auto& [name, t] : scope) fulls.push_back(name);
                }
                for (std::string at = view;;) {
                    const Workspace* w = workspaceAt(at);
                    const std::string prefix = w ? w->prefix : std::string();
                    for (const auto& f : fulls) {
                        if (prefix.empty()) names.insert(f);
                        else if (f.starts_with(prefix + ".")) names.insert(f.substr(prefix.size() + 1));
                    }
                    if (at.empty()) break;
                    auto inc = includer_.find(at);
                    at = inc == includer_.end() ? std::string() : inc->second;
                }
            }
            for (const auto& n : names) {
                std::string unlisted;
                if (auto d = resolveTask(view, n, &unlisted); d && unlisted.empty()) viewTasks.emplace_back(n, std::move(*d));
            }
        }
        auto paramsOf = [](const dsl::Stmt* s) {
            std::vector<SymbolParam> out;
            if (!s || !s->body) return out;
            for (const auto& st : s->body->stmts) {
                if (st.kind != dsl::Stmt::Kind::param) continue;
                SymbolParam p;
                p.name = st.name;
                p.type = dsl::FormatType(st.type);
                if (st.allowed) p.allowed = dsl::FormatExpr(*st.allowed);
                if (st.range) p.allowed = st.range->Text();  // DSL-043
                if (st.value) p.default_value = dsl::FormatExpr(*st.value);
                p.doc = docOf(&st);
                p.per_file = st.per_file;
                out.push_back(std::move(p));
            }
            return out;
        };
        auto symbol = [&](const std::string& name, const std::string& file, dsl::Pos pos, const dsl::Stmt* s) {
            Symbol y;
            y.name = name;
            y.file = file;
            y.line = pos.line;
            y.col = pos.col;
            y.doc = docOf(s);
            y.params = paramsOf(s);
            return y;
        };
        Symbols out;
        std::lock_guard lock(mu_);
        auto taskSymbol = [&](const std::string& name, const dsl::TaskDef& t) {
            Symbol y = symbol(name, t.file, t.pos, t.stmt);
            y.abstract_ = t.abstract_;  // DSL-019
            if (t.stmt && t.stmt->body) {
                for (const auto& st : t.stmt->body->stmts) {
                    if (st.kind != dsl::Stmt::Kind::use) continue;
                    std::string u;
                    for (const auto& part : st.target) u += (u.empty() ? "" : ".") + part;
                    y.uses.push_back(u);
                    if (!st.result.empty() && st.target.size() > 1 && st.target[0] == "rule") y.results.push_back(SymbolResult{st.result, u.substr(5)});
                }
            }
            out.tasks.push_back(std::move(y));
        };
        if (view.empty()) {
            for (const auto& [name, t] : tasks_) taskSymbol(name, t);
        } else {
            for (const auto& [name, t] : viewTasks) taskSymbol(name, t);  // sorted by name, as names was
        }
        // Each override, as the task it amends at the override's location
        // (DSL-028).
        for (const auto& [ws, scope] : overrides_) {
            for (const auto& [name, o] : scope) {
                auto it = std::lower_bound(out.tasks.begin(), out.tasks.end(), name, [](const Symbol& y, const std::string& n) { return y.name < n; });
                Symbol y = it != out.tasks.end() && it->name == name ? *it : Symbol{};
                y.name = name;
                y.file = o.file;
                y.line = o.pos.line;
                y.col = o.pos.col;
                y.doc = docOf(o.stmt);
                out.overrides.push_back(std::move(y));
            }
        }
        std::set<std::string> builtins;
        for (const auto& [name, text] : builtin::RuleFiles()) builtins.insert(name);
        // Those the checked recipe's workspace sees (DSL-022).
        for (const auto& [name, r] : visibleTo(rules_, view)) {
            Symbol y = symbol(name, r->file, r->pos, r->stmt);
            y.builtin = builtins.contains(r->file);
            for (auto& p : y.params) p.address = dsl::Address(*r, p.name);
            std::function<void(const std::vector<dsl::Stmt>&)> provided = [&](const std::vector<dsl::Stmt>& stmts) {
                for (const auto& st : stmts) {
                    if (st.kind == dsl::Stmt::Kind::provides && std::find(y.provides.begin(), y.provides.end(), st.name) == y.provides.end()) {
                        y.provides.push_back(st.name);
                    }
                    if (st.body) provided(st.body->stmts);
                    for (const auto& c : st.cases) provided(c.body.stmts);
                }
            };
            if (r->stmt && r->stmt->body) provided(r->stmt->body->stmts);
            out.rules.push_back(std::move(y));
        }
        // The presets, builtin ones too, with their statements (DSL-020,
        // DSL-032).
        for (const auto& [name, p] : visibleTo(presets_, view)) {
            Symbol y = symbol(name, p->file, p->pos, p->stmt);
            y.builtin = builtins.contains(p->file);
            if (p->stmt && p->stmt->body) {
                for (const auto& st : p->stmt->body->stmts) {
                    std::string target;
                    for (const auto& part : st.target) target += (target.empty() ? "" : ".") + part;
                    if (auto used = dsl::UsedPreset(st)) y.statements.push_back(std::format("use {}preset.{}", st.final_ ? "final " : "", *used));
                    else if (st.kind == dsl::Stmt::Kind::assign && st.value) y.statements.push_back(std::format("{} {} {}", target, st.op, dsl::FormatExpr(*st.value)));
                    else if (st.kind == dsl::Stmt::Kind::let_ && st.value) y.statements.push_back(std::format("let {} = {}", st.name, dsl::FormatExpr(*st.value)));
                }
            }
            out.presets.push_back(std::move(y));
        }
        for (const auto& [name, c] : visibleTo(classes_, view)) out.classes.push_back(symbol(name, c->file, c->pos, c->stmt));
        for (const auto& [name, h] : visibleTo(hosts_, view)) out.hosts.push_back(symbol(name, h->file, h->pos, h->stmt));
        for (const auto& [name, l] : visibleTo(syslibs_, view)) out.syslibs.push_back(symbol(name, l->file, l->pos, nullptr));
        for (const auto& [name, c] : configs_) {
            if (!c.host) out.configs.push_back(symbol(name, "jolt.workspace", c.pos, nullptr));
        }
        return out;
    }
    // The workspace root's toolchains, its root and the source of each
    // dotnet toolchain's packages, once Run returned (DOTNET-002).
    const dsl::Toolchains& RootToolchains() const { return rootToolchains_; }
    const std::string& Root() const { return root_; }
    // The workspace chart directories that the tasks' use rule.helm.template
    // lines name by a literal path, or "." by default, workspace-relative
    // (K8S-005 rule 4).
    std::set<std::string> HelmCharts() {
        std::lock_guard lock(mu_);
        std::set<std::string> out;
        auto literal = [](const dsl::Expr* e) -> std::optional<std::string> {
            if (!e || e->kind != dsl::Expr::Kind::string) return std::nullopt;
            std::string text;
            for (const auto& p : e->parts) {
                if (p.expr) return std::nullopt;
                text += p.text;
            }
            return text;
        };
        for (const auto& [name, def] : tasks_) {
            if (def.abstract_) continue;
            for (const auto& part : dsl::PartsOf(def)) {
                const std::string dir = filepath::Dir(part.file).str();
                auto at = [&](const std::string& p) {
                    std::string c = filepath::Clean(filepath::IsAbs(p) ? p.substr(1) : (dir == "." ? p : dir + "/" + p)).str();
                    return c;
                };
                std::optional<std::string> taskChart;
                std::vector<const dsl::Stmt*> uses;
                std::function<void(const dsl::Stmt&)> visit = [&](const dsl::Stmt& st) {
                    if (st.kind == dsl::Stmt::Kind::assign && st.target == std::vector<std::string>{"helm", "chart"}) {
                        if (auto l = literal(st.value.get())) taskChart = at(*l);
                    }
                    if (st.kind == dsl::Stmt::Kind::use && st.target == std::vector<std::string>{"rule", "helm", "template"}) uses.push_back(&st);
                    if (st.kind == dsl::Stmt::Kind::switch_) {
                        for (const auto& c : st.cases) {
                            for (const auto& b : c.body.stmts) visit(b);
                        }
                    }
                };
                for (const dsl::Stmt* st : part.stmts) visit(*st);
                for (const dsl::Stmt* u : uses) {
                    std::optional<std::string> chart;
                    bool set = false;
                    if (u->body) {
                        for (const auto& b : u->body->stmts) {
                            if (b.kind == dsl::Stmt::Kind::assign && b.target == std::vector<std::string>{"chart"}) {
                                set = true;
                                if (auto l = literal(b.value.get())) chart = at(*l);
                            }
                        }
                    }
                    if (!set) chart = taskChart ? taskChart : std::optional<std::string>(at("."));
                    if (chart) out.insert(*chart);
                }
            }
        }
        return out;
    }
    std::pair<std::string, std::string> NugetSourceOf(const dsl::Toolchain& d) const { return nugetSourceOf(d); }
    // The credentials of client.conf with this machine's secrets, once Run
    // returned (DOWNLOAD-003, DOTNET-002 rule 2); none without a machine.
    std::shared_ptr<download::Credentials> Credentials() const { return machine_ ? MachineCredentials(*machine_) : nullptr; }
    std::vector<std::string> TaskNames() {
        std::lock_guard lock(mu_);
        std::vector<std::string> out;
        for (const auto& [name, def] : tasks_) {
            if (!def.abstract_) out.push_back(name);  // an abstract task isn't listed (DSL-019)
        }
        return out;  // a std::map's keys: sorted in byte order
    }

    // What shell completion offers, once Run returned (CLI-001): the tasks
    // jolt list prints with their params, the configurations of the
    // workspace root's jolt.workspace and host, and the definitions jolt
    // inspect shows. Nothing is instantiated and no toolchain discovered:
    // host's toolchain is the one host_toolchain names, if it names one.
    CompletionData TakeCompletionData() {
        std::lock_guard lock(mu_);
        CompletionData out;
        auto text = [](const dsl::Value& v) {
            if (v.IsPlainString()) return v.Plain();
            if (v.kind == dsl::Value::Kind::path) return v.text;
            return v.String();
        };
        for (const auto& [name, def] : tasks_) {
            if (def.abstract_) continue;  // DSL-019
            CompletionData::Task t;
            t.name = name;
            t.doc = docOf(def.stmt);
            auto declared = dsl::DeclaredParams(def);
            if (std::get_if<dsl::Error>(&declared)) {
                t.params_error = true;
            } else {
                for (const auto& p : std::get<std::vector<dsl::ParamDecl>>(declared)) {
                    CompletionData::Param cp;
                    cp.name = p.name;
                    cp.type = p.type.String();
                    cp.is_bool = p.type.kind == dsl::ValueType::Kind::boolean;
                    if (p.allowed) {
                        cp.allowed.emplace();
                        for (const auto& a : p.allowed->items) cp.allowed->push_back(text(a));
                    }
                    if (p.default_value) {
                        dsl::EvalContext c(def.file, root_);
                        auto dv = dsl::Evaluate(*p.default_value, dsl::Scope(), c, p.type);
                        if (auto* v = std::get_if<dsl::Value>(&dv)) cp.default_text = v->String();
                        else cp.default_text = dsl::FormatExpr(*p.default_value);
                    }
                    if (def.stmt && def.stmt->body) {
                        for (const auto& st : def.stmt->body->stmts) {
                            if (st.kind == dsl::Stmt::Kind::param && st.name == p.name) cp.doc = docOf(&st);
                        }
                    }
                    t.params.push_back(std::move(cp));
                }
            }
            out.tasks.push_back(std::move(t));
        }
        auto attr = [](const dsl::Config& c, const char* name) {
            auto it = c.attrs.find(name);
            return it == c.attrs.end() ? std::string() : it->second.IsPlainString() ? it->second.Plain() : it->second.String();
        };
        bool hostDefined = false;
        for (const auto& [name, c] : configs_) {
            hostDefined = hostDefined || name == "host";
            out.configs.push_back({name, attr(c, "os"), attr(c, "arch"), attr(c, "toolchain")});
        }
        if (!hostDefined) {
            // The machine's os and arch, without looking for a toolchain.
            dsl::Config h = dsl::HostConfig(hostToolchain_.value_or(dsl::Toolchain{}));
            out.configs.push_back({"host", attr(h, "os"), attr(h, "arch"), hostToolchain_ ? hostToolchain_->kind : std::string()});
            std::sort(out.configs.begin(), out.configs.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        }
        // Every definition, builtin or of any workspace, each name once,
        // with the documentation of its first definition (ENGINE-009).
        std::vector<std::string> scopes{builtinScope};
        for (const auto& w : workspaces_) scopes.push_back(w.dir);
        std::map<std::string, std::string> defs;
        auto add = [&](const std::string& kind, const auto& scoped, auto stmtOf) {
            for (const auto& scope : scopes) {
                auto s = scoped.find(scope);
                if (s == scoped.end()) continue;
                for (const auto& [name, d] : s->second) defs.emplace(kind + "." + name, docOf(stmtOf(d)));
            }
        };
        add("rule", rules_, [](const dsl::RuleDef& d) { return d.stmt; });
        add("preset", presets_, [](const dsl::PresetDef& d) { return d.stmt; });
        add("host", hosts_, [](const dsl::HostDef& d) { return d.stmt; });
        add("syslib", syslibs_, [](const dsl::SysLibDef& d) { return d.stmt; });
        for (auto& [name, doc] : defs) out.definitions.push_back({name, doc});
        return out;
    }

    // Every definition of a rule, preset, host program or system library
    // named name, once Run returned: the builtin one, the workspace root's,
    // then those of the workspaces it includes, in the order they are
    // included (ENGINE-009, DSL-022). Nothing is evaluated for a task.
    std::vector<Definition> Definitions(const std::string& kind, const std::string& name) {
        std::lock_guard lock(mu_);
        std::vector<std::string> scopes{builtinScope};
        for (const auto& w : workspaces_) scopes.push_back(w.dir);
        // A value as a definition holds it, evaluated without a task where it
        // can be, else as written.
        auto value = [this](const dsl::Expr& e, const std::string& file, std::optional<dsl::ValueType> t) -> std::optional<dsl::Value> {
            dsl::EvalContext c(file, root_);
            auto v = dsl::Evaluate(e, dsl::Scope(), c, t);
            if (auto* x = std::get_if<dsl::Value>(&v)) return *x;
            return std::nullopt;
        };
        auto base = [&](const std::string& scope, const std::string& file, dsl::Pos pos, const dsl::Stmt* s) {
            Definition d;
            d.kind = kind;
            d.name = name;
            d.builtin = scope == builtinScope;
            if (!d.builtin) {
                d.workspace = scope;
                d.file = file;
                d.line = pos.line;
            }
            d.doc = docOf(s);
            return d;
        };
        std::vector<Definition> out;
        for (const auto& scope : scopes) {
            if (kind == "rule") {
                auto s = rules_.find(scope);
                if (s == rules_.end()) continue;
                auto it = s->second.find(name);
                if (it == s->second.end()) continue;
                const dsl::RuleDef& r = it->second;
                Definition d = base(scope, r.file, r.pos, r.stmt);
                std::function<void(const std::vector<dsl::Stmt>&)> provided = [&](const std::vector<dsl::Stmt>& stmts) {
                    for (const auto& st : stmts) {
                        if (st.kind == dsl::Stmt::Kind::provides && std::find(d.provides.begin(), d.provides.end(), st.name) == d.provides.end()) {
                            d.provides.push_back(st.name);
                        }
                        if (st.body) provided(st.body->stmts);
                        for (const auto& c : st.cases) provided(c.body.stmts);
                    }
                };
                for (const auto& st : r.stmt->body->stmts) {
                    if (st.kind != dsl::Stmt::Kind::param) continue;
                    Definition::Param p;
                    p.name = dsl::Address(r, st.name);  // as a task sets it (DSL-008)
                    p.type = dsl::FormatType(st.type);
                    p.per_file = st.per_file;
                    p.doc = docOf(&st);
                    auto ty = dsl::TypeFromAst(st.type, r.file, st.name, true, true);
                    auto* type = std::get_if<dsl::ValueType>(&ty);
                    if (st.allowed) {
                        p.allowed_text = dsl::FormatExpr(*st.allowed);
                        if (type) p.allowed = value(*st.allowed, r.file, dsl::ValueType::ListOf(*type));
                    }
                    // An enum type's names are its param's allowed values (DSL-041 rule 10).
                    if (type && type->kind == dsl::ValueType::Kind::enum_) p.allowed = dsl::EnumValues(*type);
                    if (st.range && type) {  // DSL-043
                        auto range = dsl::RangeOf(st, *type, r.file);
                        if (auto* rg = std::get_if<std::optional<dsl::IntRange>>(&range)) p.range = *rg;
                    }
                    if (st.value) {
                        p.has_default = true;
                        p.default_text = dsl::FormatExpr(*st.value);
                        if (type) p.default_value = value(*st.value, r.file, *type);
                    }
                    d.params.push_back(std::move(p));
                }
                provided(r.stmt->body->stmts);
                out.push_back(std::move(d));
            } else if (kind == "preset") {
                auto s = presets_.find(scope);
                if (s == presets_.end()) continue;
                auto it = s->second.find(name);
                if (it == s->second.end()) continue;
                const dsl::PresetDef& p = it->second;
                Definition d = base(scope, p.file, p.pos, p.stmt);
                for (const auto& st : p.stmt->body->stmts) {
                    if (auto used = dsl::UsedPreset(st)) {
                        d.uses.push_back(*used);
                        continue;
                    }
                    if (st.kind != dsl::Stmt::Kind::assign) continue;
                    Definition::PresetValue v;
                    for (const auto& part : st.target) v.name += (v.name.empty() ? "" : ".") + part;
                    v.op = st.op;
                    v.text = dsl::FormatExpr(*st.value);
                    v.value = value(*st.value, p.file, std::nullopt).value_or(dsl::Value::String(v.text));
                    d.values.push_back(std::move(v));
                }
                out.push_back(std::move(d));
            } else if (kind == "host") {
                auto s = hosts_.find(scope);
                if (s == hosts_.end()) continue;
                auto it = s->second.find(name);
                if (it == s->second.end()) continue;
                const dsl::HostDef& h = it->second;
                Definition d = base(scope, h.file, h.pos, h.stmt);
                // Its dirs as written, also those in the cases of switches (DSL-015).
                std::function<void(const std::vector<dsl::Stmt>&)> dirs = [&](const std::vector<dsl::Stmt>& stmts) {
                    for (const auto& st : stmts) {
                        if (st.kind == dsl::Stmt::Kind::switch_) {
                            for (const auto& c : st.cases) dirs(c.body.stmts);
                            continue;
                        }
                        if (st.kind != dsl::Stmt::Kind::assign || st.target.size() != 1 || st.target[0] != "dirs") continue;
                        if (st.value->kind != dsl::Expr::Kind::list) {
                            d.dirs.push_back(dsl::FormatExpr(*st.value));
                            continue;
                        }
                        for (const auto& item : st.value->args) d.dirs.push_back(item->kind == dsl::Expr::Kind::string ? item->raw : dsl::FormatExpr(*item));
                    }
                };
                if (h.stmt && h.stmt->body) dirs(h.stmt->body->stmts);
                out.push_back(std::move(d));
            } else if (kind == "syslib") {
                auto s = syslibs_.find(scope);
                if (s == syslibs_.end()) continue;
                auto it = s->second.find(name);
                if (it == s->second.end()) continue;
                const dsl::SysLibDef& l = it->second;
                Definition d = base(scope, l.file, l.pos, l.stmt);
                d.libs = l.libs;
                d.pkgconfig = l.pkgconfig;
                out.push_back(std::move(d));
            }
        }
        return out;
    }
    std::optional<Inspection> TakeInspection() { return inspectFound_ ? std::optional<Inspection>(std::move(inspection_)) : std::nullopt; }

    SessionResult Run() {
        started_at_ = opts_.started.value_or(std::chrono::steady_clock::now());
        SessionResult res;
        auto found = FindWorkspace(opts_.cwd, opts_.cwd);
        if (auto* e = std::get_if<1>(&found)) return early(2, *e);
        root_ = std::get<0>(found);

        std::vector<Request> requests;
        for (const auto& s : opts_.requests) {
            auto r = ParseRequest(s);
            if (auto* e = std::get_if<std::string>(&r)) return early(2, *e);
            requests.push_back(std::get<Request>(r));
        }
        // jolt compdb (IDE-002 rules 1 and 11): a request that names a job
        // is a usage error naming it, and so is an -o path it can't write,
        // before any job runs.
        if (opts_.compdb) {
            for (const auto& r : requests) {
                if (r.output) {
                    return early(2, std::format("\"{}\" names a job of its task instance: jolt generate compdb takes task instances, not jobs (ENGINE-010)",
                                                r.text));
                }
            }
            const std::string& given = *opts_.compdb;
            compdbPath_ = given.empty() ? filepath::Join(root_, "compile_commands.json").str()
                          : filepath::IsAbs(given) ? filepath::Clean(given).str()
                                                   : filepath::Join(opts_.cwd, given).str();
            if (auto e = CompdbOutputError(given.empty() ? compdbPath_ : given, compdbPath_)) return early(2, *e);
        }
        // -d <task>:<param>=<value>[,<param>=<value>...]: a usage error
        // otherwise, naming the option (DSL-004).
        for (const auto& [option, arg] : opts_.defaults) {
            auto r = ParseRequest(arg);
            const Request* q = std::get_if<Request>(&r);
            if (!q || q->config || q->output || q->bindings.empty()) {
                return early(2, std::format("{}: -d takes <task>:<param>=<value>[,<param>=<value>...], as -d lib:debug=true", option));
            }
            for (const auto& b : q->bindings) defaults_.push_back(DefaultOption{option, q->task, b.name, std::get<std::string>(b.value), b.none});
        }

        // jolt.workspace (DSL-011, DSL-005). An error in it, or in an
        // included workspace's, is found before the build starts: exit
        // code 2 (DSL-011 rule 10, ENGINE-003 rule 13).
        auto ws = parsedRecipe("jolt.workspace");
        if (auto* e = std::get_if<std::string>(&ws)) return recipeError(*e);
        const dsl::File& wsFile = std::get<dsl::File>(ws);
        auto settings = dsl::LoadWorkspaceSettings(wsFile);
        if (auto* e = std::get_if<dsl::Error>(&settings)) return recipeError(e->String());
        settings_ = std::get<dsl::WorkspaceSettings>(settings);
        if (auto e = checkRulesDirs(wsFile, settings_)) return recipeError(*e);
        // The user's client.conf replaces jolt.workspace's ca, cache and
        // scheduler; an invalid one stops the build before it starts
        // (DSL-026).
        if (auto e = applyClientConfig()) return early(2, *e);
        // The toolchains its configurations name (DSL-023); an error there
        // is one of a *.rules file.
        auto toolchains = loadToolchains(settings_);
        if (auto* e = std::get_if<std::string>(&toolchains)) return recipeError(*e, 1);
        rootToolchains_ = std::get<dsl::Toolchains>(toolchains);
        auto configs = dsl::LoadConfigs(wsFile, std::get<dsl::Toolchains>(toolchains));
        if (auto* e = std::get_if<dsl::Error>(&configs)) return recipeError(e->String());
        configs_ = std::get<std::map<std::string, dsl::Config>>(configs);
        // The toolchain of the builtin configuration host, if it names one
        // (DSL-011).
        auto hostTc = dsl::HostToolchain(settings_.host_toolchain, settings_.host_toolchain_pos, wsFile.path, std::get<dsl::Toolchains>(toolchains));
        if (auto* e = std::get_if<dsl::Error>(&hostTc)) return recipeError(e->String());
        hostToolchain_ = std::get<std::optional<dsl::Toolchain>>(hostTc);
        // The workspaces it includes (DSL-022).
        workspaces_.push_back(Workspace::Of("", settings_, false, "", ""));
        if (auto e = loadIncludes()) {
            if (e->recipe) return recipeError(e->error, e->code);
            return early(e->code, e->error);
        }
        // The lock file of the java toolchain of each requested
        // configuration that sets artifacts, checked before the build
        // starts, and the repository its jars come from (JAVA-001 rules 6
        // and 8).
        if (!list_ && !check_) {
            if (auto e = checkJavaLocks(requests)) return early(1, *e);
        }

        // jolt build --remote: what it needs, or an error before the build
        // starts (ENGINE-005, DIST-001, SEC-001).
        if (remoteMode() && !inspect_ && !list_ && !check_) {
            if (auto e = remoteNeeds()) return early(2, *e);
        }

        // Whether the workspace's discovery started alongside the Nix
        // environment's, below.
        bool discovering = false;
        // The local cache (CACHE-001) and the executor of jobs; diagnostics
        // need neither and must not touch the cache (IDE-001).
        if (!check_) {
        // Opened already if a remote include was fetched (DSL-024).
        if (auto e = openCache()) return early(1, *e);
        // The client's machine file: its CPU limit (ENGINE-005), devices
        // and secrets directory; an invalid one stops the build before it
        // starts (SANDBOX-006, SANDBOX-007).
        auto mf = LoadMachineFile(opts_.machine_file.value_or(DefaultMachineFile()));
        if (auto* e = std::get_if<std::string>(&mf)) return early(2, *e);
        const MachineFile& machineFile = std::get<MachineFile>(mf);
        {
            auto m = std::make_shared<Machine>();
            auto [host, herr] = os::Hostname();
            m->name = !herr && !host.empty() ? host.str() : "this machine";
            m->devices = machineFile.devices;
            m->secrets_dir = machineFile.secrets_dir;
            m->environment = opts_.environment;
            m->device_locks_dir = opts_.device_locks_dir;
            if (opts_.kvm_device) m->kvm = *opts_.kvm_device;
            if (opts_.subuid_file) m->subuid_file = *opts_.subuid_file;
            if (opts_.subgid_file) m->subgid_file = *opts_.subgid_file;
            if (opts_.binfmt_dir) m->binfmt_dir = *opts_.binfmt_dir;
            m->path = opts_.machine_path;
            m->credentials = credentials_;  // DOWNLOAD-003
            machine_ = std::move(m);
        }
        cpus_ = std::make_unique<CpuSlots>(opts_.cpu_slots_dir.empty() ? CpuSlots::DefaultDir() : opts_.cpu_slots_dir,
                                           opts_.cpus ? opts_.cpus : machineFile.cpus);
        // Another process's recorded CPU limit is used instead of this
        // one's, with a warning naming both (ENGINE-005).
        if (cpus_->Warning() && !inspect_ && !list_) notes_.push_back(*cpus_->Warning());
        executor_ = std::make_unique<Executor>(
            root_, *cache_, *cpus_,
            [this](const std::string& ws, const std::string& n) {
                // A Python job's python3, if the workspace doesn't define it (DSL-025),
                // and rule.autotools's utilities (AUTOTOOLS-001 rule 14).
                auto h = waitFor(hosts_, ws, n);
                if (!h) h = dsl::DefaultHost(n);
                if (!h) h = autotools::FallbackHost(n);
                if (!h) h = docs::FallbackHost(n);  // DOCS-002 rule 9
                if (!h) h = lint::FallbackHost(n);  // LINT-001 rule 13
                return h;
            },
            [this](const std::string& text) {
                if (!holdLine(text, nullptr)) emit(0, text);
            },
            [this](const std::string& line) { emit(2, line + "\n"); });
        if (inspect_) executor_->KeepIndexUnchanged();  // ENGINE-009
        // A build keeps its compiles' fingerprints (IDENT-004), where it
        // keeps evaluations.
        if (keptWrite_ && !inspect_ && !list_ && !check_) executor_->SetKeptFingerprints(keptStore(), checkKept_);
        if (opts_.jobs) {
            executor_->SetBuildCpus(*opts_.jobs);  // -j (ENGINE-005)
        } else if (!inspect_ && !list_) {
            // The jobserver of --jobserver, or else of MAKEFLAGS; -j
            // overrides both (ENGINE-005).
            if (auto e = openJobserver()) return early(2, *e);
        }
        executor_->SetHttp(opts_.http);                   // DOWNLOAD-001
        executor_->SetStop(stopCtx_.first);               // ENGINE-003 rule 14
        executor_->SetProbeToolchains(opts_.probe_toolchains);  // IDENT-003
        // Whether the build audits (SANDBOX-011 rule 1): as its command
        // line says, else as the workspace root's jolt.workspace says.
        audit_ = opts_.audit.value_or(settings_.audit.value_or(AuditByDefault()));
        executor_->SetAudit(audit_);
        executor_->SetMsvcMachine(opts_.msvc_machine);    // CXX-009
        executor_->SetGit(opts_.git);                     // DOWNLOAD-002
        executor_->SetMachine(machine_);                  // SANDBOX-005, SANDBOX-006, SANDBOX-007
        executor_->SetWork(work_->Starter());  // ENGINE-006
        // The JUnit reports of failed test jobs (ENGINE-015 rule 9).
        executor_->SetFailedReport([this](const std::string& job, const std::string& xml) {
            if (!emailPlan_) return;
            std::lock_guard lock(logMu_);
            failedReports_.emplace_back(job, xml);
        });
        executor_->SetJobLines(
            [this](const std::string& line, const std::string& verbose, const std::vector<sandbox::OutputPart>& output, bool succeeded) {
                HeldLine::Parts parts{line, verbose, output};
                if (!succeeded || !holdLine(line, &parts)) emitJobLine(line, verbose, output, succeeded);
            });
        // Transfer lines on a terminal; none for --remote, whose jobs'
        // transfers happen on workers (ENGINE-006 rule 26).
        if (opts_.status && !remoteMode()) executor_->SetTransfers(&transfers_);
        // The builtin configuration host for a job's execution platform,
        // whose C/C++ toolchain links the build scripts of a rust job that
        // cross-compiles (RUST-001 rule 8, DIST-001).
        executor_->SetHostConfig([this](const std::string& os, const std::string& arch) { return hostConfigFor(os, arch); });
        // The build's Nix environment, from the Nix shell jolt.workspace
        // names (DIST-005); jolt list computes no fingerprints and needs
        // none.
        if (!list_ && settings_.nix_shell) {
            ident::NixShell shell;
            shell.root = root_;
            shell.file = *settings_.nix_shell;
            shell.client = opts_.environment ? *opts_.environment : ident::ProcessEnvironment();
            shell.cache_dir = cache_->Dir();
            shell.os = machineOs();
            shell.arch = machineArch();
            // It is discovered (nix-instantiate first) while the workspace
            // is walked and its recipes are discovered, which need none of
            // it. Their output is held until the steps below have run, so
            // that what the user sees, and its order, is as if discovery
            // started after them.
            struct PendingNix {
                std::variant<ident::NixEnvironment, std::string> result;
                std::vector<std::string> debug;  // for jolt.log, once it is open
                std::atomic<bool> ran{false};    // nix-instantiate or nix-shell ran
                gopp::sync::WaitGroup done;
            };
            auto pending = std::make_shared<PendingNix>();
            // nix-instantiate runs again, though its derivation path is
            // kept, with --probe-toolchains (DIST-005 rule 2, IDENT-003).
            shell.reevaluate = opts_.probe_toolchains;
            shell.debug = [p = pending.get()](const std::string& line) { p->debug.push_back(line); };
            shell.ran = [p = pending.get()] { p->ran = true; };
            pending->done.Add(1);
            // Reported as the job nix.prepare <shell file>, at the default
            // level if nix-instantiate or nix-shell ran; its line isn't held
            // with the output of discovery (ENGINE-006 rule 23).
            auto preparing = work_->Start("nix.prepare", *settings_.nix_shell);
            gopp::go([pending, shell] {
                pending->result = ident::DiscoverNixEnvironment(shell);
                pending->done.Done();
            });
            holdOutput();
            auto builtins = registerBuiltinRules();
            if (!builtins) {
                setTaint();
                startDiscovery();
                discovering = true;
            }
            pending->done.Wait();
            if (pending->ran) preparing->Did();
            // Its error is the build's, which follows its line (ENGINE-003).
            if (std::holds_alternative<std::string>(pending->result)) preparing->Fail();
            preparing.reset();
            auto& nix = pending->result;
            // Without it the build fails before it starts, local or remote:
            // it never runs without its Nix environment (DIST-005; exit code
            // 2, ENGINE-003).
            if (auto* e = std::get_if<std::string>(&nix)) return abandon(discovering, 2, *e);
            if (builtins) return early(1, *builtins);
            nixDebug_ = std::move(pending->debug);
            nix_ = std::make_shared<const ident::NixEnvironment>(std::move(std::get<ident::NixEnvironment>(nix)));
            // Host programs, system libraries and the toolchain resolve
            // through its variables, as on a worker (DIST-005).
            executor_->SetNixEnvironment(nix_, true);
        }
        if (opts_.logs && !inspect_ && !list_) openLog();
        for (const auto& line : nixDebug_) emit(2, line + "\n");
        nixDebug_.clear();
        // At the verbose level, the file that set each of the scheduler,
        // shared cache and ca the build uses (DSL-026), and the build mode
        // and where it was selected (DIST-007).
        if (!inspect_ && !list_) {
            if (modeFrom_.empty()) emit(1, std::format("mode {} by default\n", BuildModeName(mode_)));
            else emit(1, std::format("mode {} from {}\n", BuildModeName(mode_), modeFrom_));
            for (const auto& c : cluster_) emit(1, std::format("{} {} from {}\n", c.name, c.value, c.file));
            // The email report's recipients and when, and where each came
            // from (ENGINE-015 rule 13).
            for (const auto& l : emailLines_) emit(1, l + "\n");
        }
        // local-only never connects to the shared cache (DIST-007).
        if (!inspect_ && !list_ && opts_.run_jobs && settings_.cache_url && mode_ != BuildMode::local_only) openSharedCache();
        if (remoteMode() && !inspect_ && !list_) {
            if (auto e = openRemote()) return abandon(discovering, 2, *e);
        }
        // .jolt/out holds only the requested artifacts of this build (ENGINE-004).
        // jolt compdb never changes .jolt/out (IDE-002 rule 12).
        if (!inspect_ && !list_ && !opts_.compdb) emptyOut();
        // The machine toolchain of the version that a requested
        // configuration's toolchain definition sets, or an error before the
        // build starts (DSL-023); with --remote, the scheduler chooses one.
        if (!inspect_ && !list_ && !remoteMode() && opts_.run_jobs) {
            std::set<std::string> names;
            const std::string def = settings_.default_config.value_or("host");
            if (requests.empty()) names.insert(def);
            for (const auto& r : requests) names.insert(r.config.value_or(def));
            for (const auto& n : names) {
                auto it = configs_.find(n);
                if (it == configs_.end()) continue;
                // A configuration with a root finds its toolchain inside its
                // image, once the image is there (SANDBOX-008).
                if (it->second.root) continue;
                // And of its go toolchain's version (GO-001).
                if (const dsl::Toolchain* g = it->second.GoToolchain(); g && !g->version.empty()) {
                    if (auto e = executor_->CheckGoToolchain(it->second)) return abandon(discovering, 2, *e);
                }
                // And of its rust toolchain's version (RUST-001).
                if (const dsl::Toolchain* r = it->second.RustToolchain(); r && !r->version.empty()) {
                    if (auto e = executor_->CheckRustToolchain(it->second)) return abandon(discovering, 2, *e);
                }
                // And of its zig toolchain's version (ZIG-001).
                if (const dsl::Toolchain* z = it->second.ZigToolchain(); z && !z->version.empty()) {
                    if (auto e = executor_->CheckZigToolchain(it->second)) return abandon(discovering, 2, *e);
                }
                // And of its java toolchain's JDK (JAVA-001 rule 11), unless
                // a task provides it.
                if (const dsl::Toolchain* j = it->second.JavaToolchain(); j && j->task.empty()) {
                    if (auto e = executor_->CheckJavaToolchain(it->second)) return abandon(discovering, 2, *e);
                }
                // And of its node toolchain (NODE-001 rule 10), unless a task
                // provides it.
                if (const dsl::Toolchain* nd = it->second.NodeToolchain(); nd && nd->task.empty()) {
                    if (auto e = executor_->CheckNodeToolchain(it->second)) return abandon(discovering, 2, *e);
                }
                // And of its python toolchain's interpreter (PYTHON-001 rule
                // 11), unless a task provides it.
                if (const dsl::Toolchain* py = it->second.PythonToolchain(); py && !py->version.empty() && py->task.empty()) {
                    if (auto e = executor_->CheckPythonToolchain(it->second)) return abandon(discovering, 2, *e);
                }
                // And of its perl toolchain's interpreter (PERL-001 rule 13),
                // unless a task provides it.
                if (const dsl::Toolchain* pl = it->second.PerlToolchain(); pl && !pl->version.empty() && pl->task.empty()) {
                    if (auto e = executor_->CheckPerlToolchain(it->second)) return abandon(discovering, 2, *e);
                }
                // And of its dotnet toolchain's SDK, with the targeting pack
                // and the shared runtime of its target framework, unless a
                // task provides it (DOTNET-001 rules 2 and 12).
                if (const dsl::Toolchain* d = it->second.DotnetToolchain(); d && d->task.empty()) {
                    if (auto e = executor_->CheckDotnetToolchain(it->second)) return abandon(discovering, 2, *e);
                }
                // And of its C/C++ toolchain's version, or of an installed
                // msvc, which a Windows machine may lack (CXX-009 rule 6).
                const dsl::Toolchain* t = it->second.CxxToolchain();
                const bool installedMsvc = t && t->kind == "msvc" && executor_->SearchesInstalledMsvc();
                if (!t || !t->task.empty() || (t->version.empty() && !installedMsvc)) continue;
                if (auto e = executor_->CheckToolchain(it->second)) return abandon(discovering, 2, *e);
            }
        }
        }

        // The lock file of each requested configuration's dotnet toolchain
        // that sets packages, checked before the build starts (DOTNET-001
        // rule 7).
        if (!list_) {
            std::set<std::string> names;
            const std::string def = settings_.default_config.value_or("host");
            if (requests.empty()) names.insert(def);
            for (const auto& r : requests) names.insert(r.config.value_or(def));
            for (const auto& n : names) {
                auto it = configs_.find(n);
                if (it == configs_.end()) continue;
                const dsl::Toolchain* d = it->second.DotnetToolchain();
                if (!d || d->nuget_packages.empty()) continue;
                auto found = dotnetEnv(it->second, *d);
                if (auto* e = std::get_if<std::string>(&found)) return abandon(discovering, 2, *e);
                // At the verbose level, the source its packages come from
                // and the file that set it (DOTNET-001 rule 9).
                if (!inspect_) {
                    auto [source, from] = nugetSourceOf(*d);
                    emit(1, std::format("nuget source {} of the toolchain {} from {}\n", source, d->name, from));
                }
            }
        }

        if (discovering) {
            // Started with the Nix environment's discovery above.
            releaseOutput();
        } else {
            // The builtin rules (CXX-002, CXX-003).
            if (auto e = registerBuiltinRules()) return early(1, *e);
            setTaint();
            startDiscovery();
        }
        // The user's interrupts (ENGINE-003), from now until the client has
        // finished with the build, the scheduler and the shared cache.
        InterruptsTaken interruptsTaken(*this);
        // Also for jolt list and diagnostics, as an unknown toolchain (DSL-027).
        addConfigPresetsCheck();
        addIncludeTasksCheck();  // DSL-030
        if (checkFile_) {
            addCheck();
        } else if (list_) {
            // jolt list: every recipe parsed, nothing instantiated (ENGINE-011).
        } else {
            {
                // Every request is counted before any is resolved (ENGINE-007).
                std::lock_guard lock(mu_);
                unsettled_ += requests.empty() ? 1 : requests.size();
            }
            if (!defaults_.empty()) {
                // The requests once every -d is checked (DSL-004).
                addDefaultsCheck(requests);
            } else {
                addRequests(requests);
            }
        }

        // The status line's ticker (ENGINE-006): 5 times a second, and
        // stopped at once when the build ends.
        auto stopTicker = gopp::make_chan<bool>();
        auto ticker = std::make_shared<gopp::sync::WaitGroup>();
        // It also prints the running lines of silent jobs, when stdout
        // isn't a terminal (rule 30).
        const bool runningLines = opts_.running_lines && runningInterval_ > std::chrono::milliseconds::zero();
        if (opts_.status || runningLines) {
            ticker->Add(1);
            gopp::go([this, stopTicker, ticker, runningLines] {
                for (bool done = false; !done;) {
                    if (opts_.status) refreshStatus();
                    if (runningLines) {
                        // Under the print lock, so that no running line
                        // follows the line of a job that ended first.
                        std::lock_guard lock(printMu_);
                        for (const auto& line : silent_.Due(std::chrono::steady_clock::now(), runningInterval_)) {
                            if (opts_.print) opts_.print(line);
                        }
                    }
                    gopp::select(gopp::recv(stopTicker, [&](bool) { done = true; }),
                                 gopp::recv(gopp::time::After(gopp::time::Millisecond * 200), [](gopp::time::Time) {}));
                }
                ticker->Done();
            });
        }
        res.report = build_.Run();
        {
            // An interrupt from now on stops the waiting for uploads (CACHE-002).
            std::lock_guard lock(interruptMu_);
            ended_ = true;
        }
        // The client's own work that counts as jobs (ENGINE-006 rule 24).
        {
            auto w = work_->Count();
            res.report.succeeded_jobs += w.succeeded;
            res.report.failed_jobs += w.failed;
            res.report.cancelled_jobs += w.cancelled;
        }
        prepared_.Wait();
        finishKept();
        // The build ends for the scheduler too (DIST-001).
        stopOffers();
        if (remote_) remote_->Finish();
        // The client exits only once its uploads have finished, and the
        // build's holds go with it (CACHE-002).
        if (shared_) shared_->Finish();
        if (opts_.status || runningLines) {
            stopTicker.close();
            ticker->Wait();
            if (opts_.status) refreshStatus();
        }
        for (const auto& e : res.report.failed) logOnly(e.error + "\n");
        if (inspect_ && !inspectInstance_.empty() && res.report.succeeded) gatherInspection();
        // A component's file block that matched no source of any task it
        // generates, in this build (DSL-012).
        {
            std::lock_guard lock(mu_);
            for (const auto& [key, cf] : componentFiles_) {
                if (cf.matched) continue;
                res.errors.push_back(std::format("{}:{}:{}: the file pattern \"{}\" matches none of the sources of the tasks the component generates",
                                                 cf.file, cf.pos.line, cf.pos.col, cf.pattern));
                res.report.succeeded = false;
            }
        }
        // jolt compdb's database, once every needed job has succeeded
        // (IDE-002 rules 12, 13).
        if (opts_.compdb && !inspect_ && res.report.succeeded && !defaultsFailed_ && !workspaceFailed_ && !interrupted()) finishCompdb(res);
        res.jobs = build_.Jobs();
        for (const auto& j : res.report.failed) {
            // An error once, as that of a configuration's presets, which each
            // task instance built in it gets too (DSL-027).
            if (std::find(res.errors.begin(), res.errors.end(), j.error) == res.errors.end()) res.errors.push_back(j.error);
        }
        {
            std::lock_guard lock(mu_);
            // Moved, not copied: the build is over, and a copy of every job
            // of a large workspace would be its largest allocation.
            for (auto& [name, inst] : instances_) {
                // The configurations of the requested task instances, for
                // the email report (ENGINE-015 rule 8).
                if (emailPlan_ && inst.on_command_line && !inst.info.config.empty()) emailConfigs_.insert(inst.info.config);
                if (emailPlan_ && inst.requested) emailRequested_.insert(name);
                if (inst.check) continue;  // a check job's stand-in is no task instance (DSL-044)
                res.instances.push_back(std::move(inst.info));
            }
            res.notes = notes_;
        }
        res.exit_code = res.report.succeeded ? 0 : 1;
        // A -d that isn't valid ends the command before any task instance
        // is instantiated (DSL-004, ENGINE-003 rule 13).
        if (defaultsFailed_) res.exit_code = 2;
        // So does an error in a jolt.workspace that is found once every
        // recipe is parsed (DSL-011 rule 10).
        if (workspaceFailed_) {
            res.exit_code = 2;
            res.recipe_error = true;
        }
        // A build that failed for an error in a recipe, a *.rules or
        // *.classes file that a job parsing or evaluating it reported, with
        // exit code 1 (ENGINE-017 rule 7).
        if (res.exit_code == 1 && std::any_of(res.report.failed.begin(), res.report.failed.end(), IsRecipeJob)) res.recipe_error = true;
        // And an unquoted none in a request for a param that can't be none
        // (DSL-033).
        if (noneFailed_) res.exit_code = 2;
        // Interrupted, whatever the state of its jobs (ENGINE-003); its
        // summary is that of a failed build (ENGINE-006).
        if (interrupted()) res.exit_code = 130;
        // The build's last line, with its total time if a job's command
        // started (ENGINE-006).
        bool executed;
        {
            std::lock_guard lock(logMu_);
            executed = !started_.empty();
        }
        res.summary = summary(res, executed ? std::optional(std::chrono::steady_clock::now() - started_at_) : std::nullopt);
        if (!res.summary.empty()) logOnly(res.summary + "\n");
        if (emailPlan_ && res.exit_code != 2) res.email = emailData(res);
        return res;
    }

    // What the email report gives of the build (ENGINE-015 rules 8 to 10).
    EmailData emailData(const SessionResult& res) {
        EmailData d;
        d.plan = *emailPlan_;
        d.workspace_root = root_;
        d.mode = mode_;
        d.configs.assign(emailConfigs_.begin(), emailConfigs_.end());
        for (const auto& j : res.jobs) {
            if (j.kind == "job" && (j.state == State::succeeded || j.state == State::failed) && j.started) d.ran++;
        }
        {
            std::lock_guard lock(logMu_);
            for (const auto& [id, result] : lookupResults_) {
                if (result == "hit") d.cached++;
            }
            d.failed_output = failedOutput_;
            d.placed = placedReports_;
            // A failed test job's report, of the requested task instance
            // whose job it is.
            for (const auto& [job, xml] : failedReports_) {
                for (const auto& inst : emailRequested_) {
                    if (job.starts_with(inst + " ")) {
                        d.failed_reports.push_back({inst, xml});
                        break;
                    }
                }
            }
        }
        return d;
    }

private:
    std::chrono::steady_clock::time_point started_at_;  // when jolt build started (ENGINE-006)

    // "build succeeded in <time>", "build failed in <time>: <counts>" or,
    // without a time, "build failed: <counts>" (ENGINE-003, ENGINE-006).
    static std::string summary(const SessionResult& r, std::optional<std::chrono::steady_clock::duration> took) {
        std::string in = took ? " in " + TotalTimeText(*took) : std::string();
        if (r.exit_code == 0) return took ? "build succeeded" + in : std::string();
        if (r.exit_code == 2) return {};
        return std::format("build failed{}: {} succeeded, {} failed, {} cancelled", in, r.report.succeeded_jobs, r.report.failed_jobs,
                           r.report.cancelled_jobs);
    }

    // The node and npm a node toolchain takes from a task (NODE-001 rule 2):
    // for each, the output of the task's job that holds it, and its path.
    struct NodeFromTask {
        std::pair<dsl::Value, dsl::Value> node, npm;
    };

    // What a task's evaluation found of its configuration's toolchains
    // that its jobs use: the interpreters, SDK, JDK, node and npm that
    // tasks provide (PYTHON-001 rule 10, PERL-001 rule 12, DOTNET-001
    // rule 4, JAVA-001, NODE-001 rule 2).
    struct ToolchainsFromTasks {
        std::optional<std::pair<dsl::Value, dsl::Value>> python, perl, dotnet, java;
        std::optional<NodeFromTask> node;
    };

    // What the evaluation of a task instance gives (ENGINE-020): what its
    // body and rules gave, what it got of the task instances it requires,
    // and what its record holds for those that require it. A later build
    // that finds everything the evaluation read unchanged uses this
    // instead of evaluating (ADR-0025), so whatever the rest of
    // instantiateOrFail takes from an evaluation is a member here.
    // A check whose result a task instance's evaluation read (DSL-044):
    // the call, its result and its job's fingerprint.
    struct CheckRead {
        dsl::CheckCall call;
        std::string result;       // true, false, an int, little or big
        std::string fingerprint;  // of its job, in hex
    };

    struct Evaluated {
        std::set<std::string> reads;  // the configuration attributes it read
        std::optional<dsl::TaskEvaluation> evaluation;
        std::map<std::string, std::string> session_deps;  // ENGINE-016: artifact -> its task
        std::map<std::string, std::vector<std::string>> seen_syslibs;  // DSL-018
        SyslibModules seen_modules, seen_module_headers;  // PKGCONFIG-002, in dependency order
        std::vector<ExportedEnv> seen_env;  // DSL-016, in dependency order
        SharedMap<std::string, std::string> staged;
        std::optional<TaskToolchain> task_toolchain;
        ToolchainsFromTasks from_tasks;
        std::optional<RootImage> image_root;  // SANDBOX-008
        // For its record: what task instances that require it get.
        std::map<std::string, dsl::ArtifactFields> visible;
        std::map<std::string, std::string> own_origins;
        SharedMap<std::string, std::string> passed_origins;
        std::map<std::string, std::vector<std::string>> syslibs;
        SyslibModules syslib_modules, syslib_module_headers;
        std::vector<ExportedEnv> env;
        std::optional<std::vector<dsl::Value>> seen_module_scans;  // CXX-006
        // The checks whose results it read, in the order it first read
        // them (DSL-044 rule 12, ENGINE-020 rule 2 j).
        std::vector<CheckRead> checks;
    };

    // What a task instance's jobs were declared with, kept to declare the
    // jobs its for each blocks over outputs("<dir>/<pattern>") create
    // (DSL-031): the for each blocks, what evaluates their bodies, and
    // declareJobs's arguments; and what its declared jobs got of its
    // toolchains, tools and dependencies' programs, which its created jobs
    // get as well.
    struct ForEachCreation {
        std::vector<dsl::CreatingForEach> creating;
        std::function<std::variant<std::vector<dsl::DeclaredJob>, dsl::Error>(std::size_t, const std::vector<std::string>&)> create;
        dsl::TaskDef def;
        dsl::BoundParams params;
        const dsl::Config* cfg = nullptr;
        std::vector<std::string> env;
        std::set<std::string> reads;
        std::map<std::string, ToolFiles> tools, programs;
        SharedMap<std::string, std::string> staged;
        std::map<std::string, std::vector<std::string>> syslibs;
        SyslibModules syslib_modules, syslib_module_headers;
        std::optional<TaskToolchain> task_toolchain;
        std::vector<ExportedEnv> seen_env;
        ToolchainsFromTasks from_tasks;
        std::map<std::string, std::pair<dsl::ToolRef, std::string>> tool_refs;
        std::vector<std::string> deps;  // the task instances it requires, in order
        std::map<std::string, dsl::ArtifactFields> exports;
    };

    // What declares the jobs of a task instance that uses its kept
    // fingerprints, should one of them be executed after all (IDENT-005
    // rule 3, deferJobs): what declareJobs is given.
    struct DeferredJobs {
        dsl::TaskDef def;
        dsl::BoundParams params;
        const dsl::Config* cfg = nullptr;
        std::shared_ptr<const std::vector<dsl::DeclaredJob>> jobs;
        std::vector<std::string> env;
        std::set<std::string> reads;
        SharedMap<std::string, std::string> staged;
        std::map<std::string, std::vector<std::string>> syslibs;
        SyslibModules syslib_modules, syslib_module_headers;
        std::optional<TaskToolchain> task_toolchain;
        std::vector<ExportedEnv> seen_env;
    };

    struct Instance {
        InstanceInfo info;
        JobId job = 0;
        std::size_t depth = 0;
        std::string root;  // the request it was first reached from
        bool requested = false;  // its artifacts are requested (ENGINE-004)
        bool on_command_line = false;  // a build request names it, also as <request>:<output> (ENGINE-007)
        // Whether a request of it passes on to the task instances it
        // requires directly, which are passes_to (ENGINE-004): default as a
        // build request, and a task that uses no rule.
        bool passes_request = false;
        std::set<std::string> passes_to;
        enum class State { pending, evaluated, failed } state = State::pending;
        // It stands for a check job (DSL-044), which belongs to no task
        // instance: the calls that give the job share it (rule 5).
        bool check = false;
        // The checks whose results its evaluation read, for jolt inspect
        // (ENGINE-009 rule 17).
        std::vector<CheckRead> checks;
        // What the jobs that wait for it to be evaluated or to fail wait on
        // (waitSettledLocked), with mu_: its own, so that an instance
        // settling wakes only them, not every waiting instance of the build.
        std::shared_ptr<gopp::sync::Cond> settled;
        // The task instance whose evaluation its own waits for, if it waits
        // for one that may come to require it back
        // (waitSettledOrGroupedLocked).
        std::string waits_for;
        std::map<std::string, dsl::ArtifactFields> exports;  // its own named artifacts
        // Its session artifacts (ENGINE-016): never seen by the tasks that
        // require it, placed by the client from the jobs that ran.
        std::map<std::string, dsl::ArtifactFields> session;
        // Its session artifacts' directories in .jolt/out were emptied for
        // this build, once it was requested (ENGINE-016 rule 4).
        bool session_cleared = false;
        std::map<std::string, dsl::ArtifactFields> visible;  // what tasks that require it see (DSL-009)
        std::string out_dir;   // .jolt/out/<config>/<task> (ENGINE-004)
        std::string task_dir;  // its recipe's directory in the workspace
        bool placed = false;   // its artifacts' placement jobs exist
        bool local = false;    // its task has local = true: with --remote, its jobs run on the client (DIST-006)
        // Where each path of the artifacts tasks that require it see is
        // staged in their jobs, by StagedKey (CXX-001): its own artifacts'
        // paths, then those it passes up whose keys aren't among them. The
        // latter are usually where its own jobs find its dependencies' files
        // too, and then share that map (declareJobs). A task instance that
        // requires it holds the two as they are, not their entries
        // (UnionMap): a key added to own_origins later is added to a map
        // of its own.
        SharedMap<std::string, std::string> own_origins;
        SharedMap<std::string, std::string> passed_origins;
        // What own_origins and passed_origins hold, so that a task instance
        // that requires several whose origins hold each other's, as those
        // that require one another's dependencies do, goes through each
        // key once rather than once for each (mergeDep). origins_id names
        // the two maps as they are, 0 when they have no name: a new one
        // whenever a key is added to them. origins_cover, sorted, has
        // origins_id and the id of every pair of maps whose keys are all
        // among these two's.
        std::uint64_t origins_id = 0;
        std::shared_ptr<const std::vector<std::uint64_t>> origins_cover;
        // The system libraries tasks that require it link through its
        // archive artifact, by name, with their libs (DSL-018).
        std::map<std::string, std::vector<std::string>> syslibs;
        // And those described by a pkg-config module, by name, with their
        // modules (PKGCONFIG-002): whose libs tasks that require it link,
        // as archive artifacts are passed, and whose cflags they compile
        // with, as headers artifacts are, also through a shared library.
        // Both in dependency order (CXX-002 rule 5).
        SyslibModules syslib_modules, syslib_module_headers;
        // The environment variables that tasks that require it get: its own
        // export env and those it passes up (DSL-016).
        std::vector<ExportedEnv> env;
        // For jolt inspect (ENGINE-009).
        dsl::BoundParams params;
        std::vector<std::pair<std::string, dsl::Value>> reads;
        std::vector<std::pair<std::string, bool>> dep_entries;  // requires entries: instance, private
        std::map<std::string, std::string> tools_used;          // tool name -> instance
        std::map<std::string, std::vector<std::string>> seen_syslibs;
        std::vector<std::string> rules;
        std::vector<dsl::RuleParams> rule_params;
        std::vector<dsl::PerFileValues> per_file;
        std::vector<std::string> wanted;  // outputs of the jobs a request names (ENGINE-010)
        // Its toolchain from a task and the environment its dependencies
        // export (DSL-016), for the jobs its jobs create (ADR-0004).
        std::optional<TaskToolchain> task_toolchain;
        // In a configuration with a root, the image its jobs run in
        // (SANDBOX-008).
        std::optional<RootImage> image_root;
        // The resources of the jobs its jobs create, by kind (DSL-014).
        std::map<std::string, dsl::Resources> created_resources;
        std::vector<ExportedEnv> seen_env;
        // C++20 modules (CXX-006): the scan results in the modules artifacts
        // of the dependencies it sees; the job that creates its compiles
        // once its own scans and theirs are known; and, once it has, each of
        // its scanned sources by its scan job, with its compile and BMI.
        std::vector<dsl::Value> seen_modules;
        std::optional<JobId> modules_job;
        struct ModuleUnit {
            cxx::modules::Unit unit;
            std::string compile;  // the compile job's id
            std::string bmi;      // its output, if it provides a module
        };
        std::map<std::string, ModuleUnit> module_units;
        // Its requires entries with @exec, by instance: build-time edges of
        // a bill of materials (SBOM-001 rule 3).
        std::set<std::string> exec_deps;
        // With for each blocks over outputs("<dir>/<pattern>"), what
        // declares their jobs once their creating jobs have run (DSL-031).
        std::shared_ptr<ForEachCreation> for_each;
        // Its jobs' declarations, left until one of them is executed
        // (deferJobs); none once they are made, or when they never were
        // left.
        std::shared_ptr<DeferredJobs> deferred;
        // What stands for everything it gives a task instance that requires
        // it (ENGINE-020 rule 2 i): the hash of what its evaluation read
        // and of its own artifacts. None if that can't be told, as for one
        // whose jobs create jobs. One that requires others back gives what
        // they all do (givesOf).
        std::optional<ident::Digest> own_gives;
    };

    // A job a rule declared, added to the build only once it is needed
    // (ENGINE-004).
    struct Declared {
        RunRequest req;
        std::shared_ptr<const dsl::DeclaredJob> job;
        std::set<std::string> producers;  // the jobs whose outputs it reads, by id
        std::string instance;
        std::size_t index = 0;            // among its instance's jobs
        std::optional<JobId> engine;      // once added
        // Its result is jobs it creates (ADR-0004), and whether they are
        // declared yet: once it has run or hit.
        bool creates = false;
        bool created = false;
        // For a job that another job created: that job's id, as jolt
        // inspect shows it (ENGINE-009 rule 16).
        std::string created_by;
        // Fails it before its command runs: a compile that imports an
        // unknown module, or one built with another cxx.std (CXX-006).
        std::optional<std::string> error;
        // A job with after_failure = true that runs after a failure of one
        // of its producers (ENGINE-018 rule 5): without a lookup, with what
        // it gets of their outputs, its own only in session artifacts.
        bool after_failure_run = false;
    };

    // A check job of the build (DSL-044), which the calls that give it
    // share (rule 5), and its answer once it has one.
    struct CheckState {
        std::string id;    // its job
        std::string name;  // as its line names it
        gopp::sync::Mutex mu;
        gopp::sync::Cond changed{&mu};
        bool done = false;
        bool failed = false;
        std::string answer;       // true, false, an int, little or big
        std::string fingerprint;  // of its job, in hex, with its answer
        // Without an answer: why, or empty if the build stopped first.
        std::string error;

        void End(std::string a, std::string fp) {
            std::lock_guard lock(mu);
            if (done) return;
            done = true;
            answer = std::move(a);
            fingerprint = std::move(fp);
            changed.Broadcast();
        }
        void Fail(std::string why) {
            std::lock_guard lock(mu);
            if (done) return;
            done = failed = true;
            error = std::move(why);
            changed.Broadcast();
        }
    };
    std::map<std::string, std::shared_ptr<CheckState>> checks_;  // by job id, with mu_

    // What the evaluation of a task instance asks its checks with: its
    // configuration, the toolchain and the image of a configuration that
    // takes them from tasks, and the checks it read.
    struct InstanceChecks {
        const dsl::Config* cfg = nullptr;
        std::string instance;  // its name
        std::string ws;        // its recipe's workspace, whose system libraries it names (DSL-022)
        gopp::sync::Mutex mu;  // for what follows
        JobContext* ctx = nullptr;  // while the task instance is instantiated
        const Instance* self = nullptr;
        // Once the toolchain and the image are known: the evaluation of
        // its for each blocks over outputs() comes later (DSL-031).
        bool known = false;
        std::optional<TaskToolchain> toolchain;
        std::optional<RootImage> root;
        std::vector<CheckRead> reads;
        bool stopped = false;  // a check had no result because the build stopped
        bool pending = false;  // jolt lsp has no answer for a check its diagnostics read (rule 11)
    };

    const SessionOptions& opts_;
    // The client's work that isn't a job's command, reported as jobs of its
    // own kinds (ENGINE-006 rules 23, 24); before everything that starts
    // it, so that it goes last.
    std::unique_ptr<ClientWork> work_ = std::make_unique<ClientWork>(
        [this](const std::string& kind, int level, const std::string& text) { emitWork(kind, level, text); },
        opts_.stage_after.value_or(std::chrono::seconds(1)));
    Build build_;
    std::unique_ptr<cache::LocalCache> cache_;
    // The shared cache that jolt.workspace names, if any (CACHE-002).
    std::unique_ptr<cache::SharedCache> shared_;
    // With --remote, the build on the scheduler (DIST-001), the token and
    // ca it uses, its toolchain requests, and the trees of the artifacts its
    // cluster jobs read, by fingerprint (DIST-003).
    std::unique_ptr<dist::RemoteBuild> remote_;
    // The build's Nix environment, when jolt.workspace names a Nix shell
    // (DIST-005).
    std::shared_ptr<const ident::NixEnvironment> nix_;
    // What discovering the Nix environment said for jolt.log (DIST-005 rule 2).
    std::vector<std::string> nixDebug_;
    std::string remoteToken_, remoteCa_;
    std::vector<dist::RemoteToolchainRequest> toolchainRequests_;
    gopp::sync::Mutex treesMu_;
    std::map<ident::Digest, ident::Digest> artifactTrees_;
    // The artifacts of the jobs the client ran for the cluster that only its
    // local cache holds, with a read-only token, and their trees (DIST-001
    // rule 33); under treesMu_.
    std::map<ident::Digest, ident::Digest> localOnly_;
    // The fiber that offers the scheduler what the client can take of the
    // build's jobs (DIST-001 rule 26), while it runs.
    std::shared_ptr<std::atomic<bool>> offerStop_ = std::make_shared<std::atomic<bool>>(false);
    gopp::sync::WaitGroup offering_;
    bool offeringStarted_ = false;
    std::unique_ptr<CpuSlots> cpus_;
    std::unique_ptr<Executor> executor_;
    // The fibers that make compiles' candidate lists ahead of their
    // lookups (declareJobs): the session outlives them.
    gopp::sync::WaitGroup prepared_;
    gopp::sync::WaitGroup keptWrites_;  // the kept evaluations being written (ENGINE-020)
    std::atomic<std::uint64_t> keptCounted_{0};  // their bytes that the local cache's size counts
    std::shared_ptr<const Machine> machine_;  // the client's (SANDBOX-005, SANDBOX-006, SANDBOX-007)
    // The credentials block of client.conf (DOWNLOAD-003 rule 1), which
    // machine_ gets.
    std::vector<download::Credential> credentials_;
    std::string root_;
    dsl::WorkspaceSettings settings_;
    std::map<std::string, dsl::Config> configs_;
    // The workspace root and the workspaces it includes, at any depth
    // (DSL-022): each by its directory relative to the root, "" for the
    // root, with its settings, whose paths are relative to the root.
    // A remote include (DSL-024) is unpacked into .jolt/remote/<sha256>,
    // which is its dir; it and the workspaces it includes are remote, with
    // the url of that remote include and its dir as remote_root.
    // Its include entry may put its tasks under a namespace, composed with
    // those of the workspaces that include it (prefix), and list the tasks
    // its including workspace sees (DSL-030).
    struct Workspace {
        std::string dir;
        dsl::WorkspaceSettings settings;
        bool remote = false;
        std::string url;
        std::string remote_root;
        std::string prefix;  // "" for none, else "third_party.protobuf"
        std::optional<std::vector<std::string>> listed;  // its include entry's tasks
        std::string entry_file;  // its include entry's jolt.workspace, and where the entry is
        dsl::Pos entry_pos;

        static Workspace Of(std::string dir, dsl::WorkspaceSettings settings, bool remote, std::string url, std::string remote_root) {
            Workspace w;
            w.dir = std::move(dir);
            w.settings = std::move(settings);
            w.remote = remote;
            w.url = std::move(url);
            w.remote_root = std::move(remote_root);
            return w;
        }
    };
    std::vector<Workspace> workspaces_;
    // The definitions of tasks of remote workspaces, which a task of the
    // workspace root or a directory include replaces in tasks_ (DSL-024).
    std::map<std::string, dsl::TaskDef> remoteTasks_;

    gopp::sync::Mutex mu_;
    gopp::sync::Cond changed_{&mu_};
    std::size_t parsing_ = 0;    // discover and parse jobs not yet finished
    std::atomic<std::size_t> walking_{0};  // the walk's jobs not yet finished, and startDiscovery
    std::size_t expanding_ = 0;  // component jobs not yet finished (DSL-010)
    // Build requests not yet resolved and task instances not yet
    // instantiated: until none is left, which task instances are requested
    // or named on the command line may still change (ENGINE-004, ENGINE-007).
    std::size_t unsettled_ = 0;
    // Classes, presets, rules, host programs and system libraries, by the
    // workspace that defines them and their names: each workspace's recipes
    // see their own and the builtin ones (DSL-022).
    Scoped<dsl::ClassDef> classes_;  // DSL-010
    std::map<std::string, dsl::TaskDef> tasks_;  // across every workspace (DSL-004, DSL-022)
    // The tasks the workspace root doesn't see, as an include entry's tasks
    // doesn't list them (DSL-030): by their workspace and full name. They
    // never clash with a task of another workspace.
    std::map<std::string, std::map<std::string, dsl::TaskDef>> hidden_;
    Scoped<dsl::PresetDef> presets_;  // DSL-020
    // The overrides of tasks (DSL-028), by the workspace whose recipe holds
    // them and the task they amend.
    Scoped<dsl::OverrideDef> overrides_;
    // The workspace that includes each included workspace, by directory
    // (DSL-022): includes form a tree, the workspace root at its top.
    std::map<std::string, std::string> includer_;
    std::atomic<bool> overrideCheck_{false};  // addOverrideCheck added its job
    Scoped<dsl::RuleDef> rules_;
    // The task-scope addresses that any rule declares or any task's use
    // blocks read, once every recipe has been parsed (declaredAnywhere).
    std::optional<std::set<std::string>> ruleAddresses_;
    Scoped<dsl::HostDef> hosts_;
    Scoped<dsl::SysLibDef> syslibs_;  // system libraries (DSL-018)
    std::map<std::string, Instance> instances_;
    std::map<std::string, std::set<std::string>> edges_;  // instance -> instances it requires
    // The edges that aren't requires entries: a tool, a toolchain task, a
    // root. A cycle through one of them is an error (ENGINE-019).
    std::set<std::pair<std::string, std::string>> hardEdges_;
    // The same edges by number, for the searches of them (findCycle,
    // onCyclesLocked), which would otherwise compare the names of a large
    // build's task instances at each step: the number of each task instance
    // an edge names, their names, the numbers of those each requires, in
    // the order of their names, as edges_ holds them, and the search that
    // last reached each.
    std::map<std::string, std::size_t> nodeOf_;
    std::vector<const std::string*> nodeNames_;
    std::vector<std::vector<std::size_t>> nodeEdges_;
    std::set<std::pair<std::size_t, std::size_t>> hardNodeEdges_;
    std::vector<std::uint32_t> nodeMarks_;
    std::uint32_t nodeMark_ = 0;
    // What a task instance that requires others back gives them, as one
    // round of their evaluation found it (ENGINE-019): its own artifacts,
    // where their files are staged and its export env, or the error of its
    // evaluation.
    struct Own {
        bool ok = false;
        std::string error;
        // What it gives a task instance that requires it, as an evaluated
        // one gives it: its own artifacts (exports, and visible, which
        // holds the same), its session artifacts, own_origins and env; its
        // names only, unless ok. Made once, and read by every member's walk
        // of the next round (walkGroup).
        Instance view;
        bool Same(const Own& o) const {
            if (ok != o.ok) return false;
            if (!ok) return true;
            const auto& env = view.env;
            const auto& other = o.view.env;
            if (!(view.exports == o.view.exports) || !(view.session == o.view.session) || env.size() != other.size()) return false;
            for (std::size_t k = 0; k < env.size(); ++k) {
                if (env[k].name != other[k].name || env[k].op != other[k].op || !(env[k].values == other[k].values)) return false;
            }
            return true;
        }
    };
    struct GroupInputs;
    // Task instances that require each other, directly or through others
    // (ENGINE-019): none can be evaluated before the others, so they are
    // evaluated together, in rounds, each with what the round before found
    // of the others, until a round changes nothing. All under mu_.
    struct Group {
        std::set<std::string> members;
        std::set<std::string> ready;        // those whose other dependencies are evaluated
        std::optional<std::string> failed;  // a member that failed
        std::vector<std::map<std::string, std::shared_ptr<const Own>>> rounds;
        // What each round reads, the same for each member: made by the
        // first that starts the round.
        std::vector<std::shared_ptr<const GroupInputs>> inputs;
        // What each round but the first found, the same for each member:
        // made by the first that sees the round ended.
        struct Verdict {
            bool same = false;         // every member found what it did the round before
            std::size_t artifacts = 0; // of the members, own and session
            bool failed = false;       // a member's evaluation failed
            std::optional<std::string> cycle;  // artifactCycle's, if same and none failed
        };
        std::vector<std::optional<Verdict>> verdicts;
        std::map<std::string, std::set<std::string>> reached;  // the members that reached a step, by step
        // jobCycleLocked's answer, the same for each member once each one's
        // jobs are declared: found by the first that asks.
        std::optional<std::optional<std::string>> jobCycle;
        // The reads of other members' artifacts that each member's export
        // blocks make, in its last round.
        struct Read {
            std::string from, to, artifact, where;  // its artifact; the member read and its artifact
        };
        std::map<std::string, std::vector<Read>> reads;
        // Kept evaluations (ENGINE-020 rule 4): each member's key, if it
        // has one, and whether its kept evaluation can be used; all use
        // theirs, or none does.
        std::map<std::string, std::optional<ident::Digest>> keptKeys;
        std::map<std::string, bool> keptOk;
    };
    std::map<std::string, std::shared_ptr<Group>> groupOf_;
    gopp::sync::Cond grouped_{&mu_};  // a group, or the build, changed
    std::map<std::string, dsl::Config> derived_;          // configurations made for @exec
    // The environment of each configuration's python toolchain (PYTHON-001):
    // the ids of its python.wheels and python.venv jobs, once declared, by
    // configuration name; and where jobs read each environment, by the id
    // of its python.venv job.
    struct PythonEnv {
        std::string toolchain;           // the definition's name
        bool packages = false;           // it sets packages
        bool pytest = false;             // they include pytest (PYTHON-002 rule 9)
        bool mkdocs = false;             // they include mkdocs (DOCS-001 rule 8)
        std::string requirements;        // the packages file's text
        std::string wheels, venv;        // the jobs' ids
        std::string at;                  // where jobs read the environment, below deps
        bool declared = false;
        // The interpreter a task provides (PYTHON-001 rule 10): the output
        // directory that holds it, which jobs read, and its path.
        std::optional<dsl::Value> interpreter_dir, interpreter;
    };
    std::map<std::string, PythonEnv> pythonEnvs_;
    std::map<std::string, std::string> venvAt_;
    // The library of each configuration's perl toolchain (PERL-001): the
    // ids of its perl.fetch and perl.lib jobs, once declared, by
    // configuration name; and where jobs read each library, by the id of
    // its perl.lib job.
    struct PerlEnv {
        std::string toolchain;    // the definition's name
        bool modules = false;     // it sets modules
        std::string text;         // the modules file's text
        std::string path;         // its workspace path
        std::vector<std::string> archives;  // the archives' names, in the file's order
        std::string fetch, lib;   // the jobs' ids
        std::string at;           // where jobs read the library, below deps
        bool declared = false;
        // The interpreter a task provides (PERL-001 rule 12): the output
        // directory that holds it, which jobs read, and its path.
        std::optional<dsl::Value> interpreter_dir, interpreter;
    };
    std::map<std::string, PerlEnv> perlEnvs_;
    std::map<std::string, std::string> perlLibAt_;
    // The packages of each configuration's dotnet toolchain (DOTNET-001):
    // its lock, read and checked once per build, and the id of its
    // dotnet.packages job, by configuration name.
    struct DotnetEnv {
        std::string toolchain;  // the definition's name
        bool packages = false;  // it sets packages
        std::string text;       // the lock file's text
        std::string path;       // its workspace path
        dotnet::Lock lock;
        std::string job;        // the dotnet.packages job's id
        bool declared = false;
        // The SDK a task provides (DOTNET-001 rule 4): the output directory
        // of the task's job that holds it, and the dotnet root, once found.
        std::optional<std::pair<dsl::Value, dsl::Value>> sdk;
    };
    std::map<std::string, DotnetEnv> dotnetEnvs_;
    dsl::Toolchains rootToolchains_;  // the workspace root's (DOTNET-002)
    // client.conf's nuget source and where it is set (DOTNET-001 rule 9).
    std::optional<std::string> nugetSource_;
    std::string nugetSourceFrom_;
    // The Maven artifacts of each configuration's java toolchain (JAVA-001):
    // its lock, the id of its java.artifacts job, once declared, by
    // configuration name; and where jobs read each job's jars, by its id.
    struct JavaEnv {
        std::string toolchain;    // the definition's name
        bool artifacts = false;   // it sets artifacts
        std::string text;         // the lock file's text
        std::string path;         // its workspace path
        std::string repository;   // the repository the jars are fetched from (rule 8)
        std::string job;          // the java.artifacts job's id
        std::string at;           // where jobs read its jars, below deps
        bool declared = false;
        // The JDK a task provides (rule 3): the output directory that holds
        // its home, which jobs read, and the home's path.
        std::optional<dsl::Value> home_dir, home;
    };
    std::map<std::string, JavaEnv> javaEnvs_;
    // The Go build caches (GO-001 rule 9): the go.stdcache and go.depcache
    // jobs, by id, declared once per build as jobs of the first task
    // instance that has declared its jobs, go jobs that read them among
    // them, and made from its job: a go.depcache job reads that instance's
    // go.modules job, which is declared by then.
    struct GoCache {
        std::string std;        // a go.depcache job's go.stdcache job; empty for a go.stdcache job
        std::string label;      // its name in the build's status, a go.depcache job's after its task instance's name
        std::string workspace;  // DSL-022
        bool declared = false;
    };
    std::map<std::string, GoCache> goCaches_;
    std::map<std::string, std::string> javaJarsAt_;
    // The Maven repository client.conf names (JAVA-001 rule 8), and where.
    std::optional<std::string> mavenRepository_;
    std::string mavenRepositoryFrom_;
    std::optional<dsl::Config> host_;
    // The toolchain jolt.workspace names with host_toolchain for host_
    // (DSL-011), if it names one.
    std::optional<dsl::Toolchain> hostToolchain_;
    // The builtin configuration host for other execution platforms than
    // the client's, by "<os>/<arch>" (hostConfigFor).
    std::map<std::string, dsl::Config> hostFor_;
    std::map<std::string, Declared> declared_;  // declared jobs, by their build-wide id
    // The ids of declared_, by their task instance: what loops over one
    // instance's declared jobs go through, rather than all of them.
    std::map<std::string, std::set<std::string>> declaredOf_;
    std::map<std::string, JobId> rootJobs_;     // rootJob, by the image's producing job (SANDBOX-008)
    std::shared_ptr<std::map<std::string, ident::Digest>> fps_ = std::make_shared<std::map<std::string, ident::Digest>>();
    std::shared_ptr<gopp::sync::Mutex> fpsMu_ = std::make_shared<gopp::sync::Mutex>();
    // The compiles whose lookup no include record matched (IDENT-002): so
    // they stay until they run and record their fingerprints, so the
    // lookups of the jobs that read them, which walk every job below them,
    // don't look them up again. Under fpsMu_.
    std::shared_ptr<std::set<std::string>> unknown_ = std::make_shared<std::set<std::string>>();
    // One lookup of a job at a time: the lookups of the jobs that read it
    // start together and would each look it up. Under fpsMu_.
    std::shared_ptr<std::map<std::string, std::shared_ptr<gopp::sync::Mutex>>> looking_ =
        std::make_shared<std::map<std::string, std::shared_ptr<gopp::sync::Mutex>>>();
    std::vector<std::string> notes_;
    bool stopped_ = false;  // the build stopped scheduling jobs (ENGINE-003)
    std::map<std::string, dsl::TaskEvaluation::ComponentFile> componentFiles_;  // by location (DSL-012)
    bool inspect_ = false;
    bool audit_ = false;  // whether the session's jobs are checked for sandbox violations (SANDBOX-011)
    bool list_ = false;  // jolt list (ENGINE-011)
    std::optional<std::string> check_;  // jolt lsp's diagnostics of this recipe (IDE-001)
    // The recipe whose tasks are evaluated, for diagnostics or for their
    // check jobs (DSL-044 rule 11).
    std::optional<std::string> checkFile_;
    bool recipeChecks_ = false;     // jolt lsp's check jobs: no other job runs
    bool recipeChecksRun_ = false;  // and those the local cache doesn't have run
    gopp::sync::Mutex checkAnswersMu_;
    std::vector<CheckAnswer> checkAnswers_;  // the checks read, for jolt lsp
    // The task instances whose evaluation for diagnostics read a check
    // without an answer, and those that require them; with mu_.
    std::set<std::string> pendingInstances_;

    // ---- output and logs (ENGINE-006)
    gopp::sync::Mutex logMu_;
    gopp::sync::Mutex printMu_;  // opts_.print is called one line at a time
    gopp::sync::Mutex statusMu_;  // and opts_.status one status at a time
    // The jobs' downloads and uploads in progress, for a terminal's
    // transfer lines; a line that goes is removed at once, before its job's
    // line is printed (ENGINE-006 rule 26).
    Transfers transfers_{[this] { refreshStatus(); }};
    // The lines running jobs wrote, for the status's output window
    // (ENGINE-006 rule 29).
    OutputWindow window_;
    // The jobs that have written nothing for the running interval (ENGINE-006 rule 30).
    SilentJobs silent_;
    std::chrono::milliseconds runningInterval_ = std::chrono::seconds(60);
    gopp::ptr<os::File> log_;                   // .jolt/log/<id>/jolt.log
    std::vector<std::string> preLog_;           // nix.prepare's line, before log_ opened (ENGINE-006)
    std::string logDir_;
    std::map<JobId, std::string> lookupResults_;  // hit or miss
    std::map<std::string, std::chrono::steady_clock::time_point> started_;  // jobs whose command started, by name
    // Jobs on this machine whose commands succeeded and that gave their
    // CPUs back, by name: no more running (ENGINE-006 rule 14).
    std::set<std::string> gaveBack_;

    // The succeeded line of a job on this machine, held from its run until
    // what it does after its command (recording its fingerprint, uploading
    // to the cluster, creating jobs) is done: printed then, or as a failed
    // line if that failed (ENGINE-006 rule 14). By job name, under heldMu_.
    struct HeldLine {
        struct Parts {
            std::string line, verbose;
            std::vector<sandbox::OutputPart> output;
        };
        std::optional<std::string> text;  // what the executor printed
        std::optional<Parts> parts;       // or its job line
    };
    gopp::sync::Mutex heldMu_;
    std::map<std::string, HeldLine> heldLines_;

    // Holds text, the succeeded line of a job whose line is held (with
    // parts, its job line), if it is one.
    bool holdLine(const std::string& text, const HeldLine::Parts* parts) {
        static constexpr std::string_view prefix = "succeeded ";
        if (!text.starts_with(prefix)) return false;
        std::lock_guard lock(heldMu_);
        // The longest name the line starts with, followed by a space.
        HeldLine* held = nullptr;
        std::size_t best = 0;
        for (auto& [name, h] : heldLines_) {
            if (name.size() <= best || text.size() <= prefix.size() + name.size()) continue;
            if (text.compare(prefix.size(), name.size(), name) != 0 || text[prefix.size() + name.size()] != ' ') continue;
            held = &h;
            best = name.size();
        }
        if (!held || held->text || held->parts) return false;
        if (parts) held->parts = *parts;
        else held->text = text;
        return true;
    }

    // While it lives, the succeeded line of job is held; Print prints it,
    // succeeded or else failed, and Drop drops it (the job went back to
    // ready). Printed as it is at the end, if neither was called.
    class LineHold {
    public:
        LineHold(Session& s, std::string job) : s_(s), job_(std::move(job)) {
            std::lock_guard lock(s_.heldMu_);
            s_.heldLines_[job_];
        }
        LineHold(const LineHold&) = delete;
        LineHold& operator=(const LineHold&) = delete;
        ~LineHold() { Print(true); }
        void Print(bool succeeded) {
            auto h = take();
            if (!h) return;
            auto failed = [](const std::string& line) { return line.starts_with("succeeded ") ? "failed" + line.substr(9) : line; };
            if (h->parts) {
                if (succeeded) s_.emitJobLine(h->parts->line, h->parts->verbose, h->parts->output, true);
                else s_.emitJobLine(failed(h->parts->line), failed(h->parts->verbose), h->parts->output, false);
            } else if (h->text) {
                s_.emit(0, succeeded ? *h->text : failed(*h->text));
            }
        }
        void Drop() { take(); }

    private:
        std::optional<HeldLine> take() {
            std::lock_guard lock(s_.heldMu_);
            auto it = s_.heldLines_.find(job_);
            if (it == s_.heldLines_.end()) return std::nullopt;
            HeldLine h = std::move(it->second);
            s_.heldLines_.erase(it);
            return h;
        }
        Session& s_;
        std::string job_;
    };

    // Marks a job on this machine whose commands succeeded as having given
    // its CPUs back, or (yes false) not, when it goes back to ready.
    void givingBack(const std::string& name, bool yes) {
        std::lock_guard lock(logMu_);
        if (yes) gaveBack_.insert(name);
        else gaveBack_.erase(name);
    }

    // While the build's Nix environment is discovered alongside the
    // workspace's walk and its recipes' discovery, the lines those jobs
    // emit (jobEmit) are held, and shown and logged only once the steps
    // that came before discovery have run and emitted theirs, as if it had
    // started after them; dropped if one of them fails the build before it
    // starts (DIST-005).
    gopp::sync::Mutex holdMu_;
    bool holding_ = false;
    std::vector<std::pair<int, std::string>> held_;
    bool stopHeld_ = false;  // the build stopped while lines were held

    void holdOutput() {
        std::lock_guard lock(holdMu_);
        holding_ = true;
    }
    // Shows and logs the held lines, in order, before any later one.
    void releaseOutput() {
        bool stop;
        {
            std::lock_guard lock(holdMu_);
            for (const auto& [level, text] : held_) emit(level, text);
            held_.clear();
            holding_ = false;
            stop = stopHeld_;
        }
        // What buildStopped would have done had the remote build been open.
        if (stop) syncRemoteStop();
    }

    // emit for a job of the build, which may run while lines are held.
    void jobEmit(int level, const std::string& text) {
        {
            std::lock_guard lock(holdMu_);
            if (holding_) {
                held_.emplace_back(level, text);
                return;
            }
        }
        emit(level, text);
    }

    // A line at a level: printed if the build's level includes it, and always
    // written to jolt.log.
    void emit(int level, const std::string& text) {
        {
            std::lock_guard lock(logMu_);
            if (log_) log_->Write(gopp::as_bytes(text));
        }
        if (level <= opts_.verbosity) print(text);
    }
    // The line of the client's own work, at its level (ENGINE-006 rule
    // 23): in jolt.log, even if it comes before the log is opened. Held
    // with the output of discovery, as the jobs' lines are (jobEmit),
    // except nix.prepare's, which comes before it.
    void emitWork(const std::string& kind, int level, const std::string& text) {
        if (kind != "nix.prepare") {
            std::lock_guard lock(holdMu_);
            if (holding_) {
                held_.emplace_back(level, text);
                return;
            }
        }
        {
            std::lock_guard lock(logMu_);
            if (log_) {
                log_->Write(gopp::as_bytes(text));
            } else if (opts_.logs) {
                preLog_.push_back(text);
            }
        }
        if (level <= opts_.verbosity) print(text);
    }
    // The line of a job that executed commands: with its staging time at
    // the verbose level and in jolt.log (ENGINE-006); then its output, each
    // part on its stream (rules 7, 8 and 28), in jolt.log as it was
    // written, one part after the other. With --mute, a succeeded job's
    // line is printed without its output, which jolt.log still has (rule
    // 31).
    void emitJobLine(const std::string& line, const std::string& verbose, const std::vector<sandbox::OutputPart>& output = {},
                     bool succeeded = false) {
        std::string text = sandbox::JoinOutput(output);
        if (!text.empty() && !text.ends_with('\n')) text += '\n';
        {
            std::lock_guard lock(logMu_);
            if (log_) log_->Write(gopp::as_bytes(verbose + text));
            // A failed job's output as shown, for the email report
            // (ENGINE-015 rule 8): its line is "failed <job> (<time>)".
            if (emailPlan_ && !succeeded && line.starts_with("failed ")) {
                if (auto paren = line.rfind(" ("); paren != std::string::npos && paren > 7) failedOutput_[line.substr(7, paren - 7)] = text;
            }
        }
        const std::string& shown = opts_.verbosity >= 1 ? verbose : line;
        const bool muted = opts_.mute && succeeded;
        if (!opts_.print_job) return print(muted ? shown : shown + text);
        std::lock_guard lock(printMu_);
        opts_.print_job(shown, muted ? std::vector<sandbox::OutputPart>{} : output);
    }
    // A job's command has ended: what it writes from now on isn't in the
    // window, and it is no more silent (ENGINE-006 rules 29 and 30).
    void jobEnded(const std::string& name) {
        window_.End(name);
        silent_.Ended(name);
    }
    // What a running job wrote, on the client's machine or on a worker
    // whose workspace directory is workspaceDir: in the output window,
    // with that directory and the fixed workspace path replaced by the
    // workspace root (ENGINE-006 rules 17 and 29). Kept only when the
    // status shows the window. Quick: the executor calls it while its
    // command runs.
    // root is what /jolt/ws is there: the workspace root, or for a job of an
    // included workspace (DSL-022) its directory below it.
    void jobWrote(const std::string& name, std::string_view data, const std::string& workspaceDir = {}, const std::string& root = {}) {
        silent_.Wrote(name, std::chrono::steady_clock::now());  // whatever the window shows
        if (!opts_.window || opts_.mute) return;
        window_.Write(name, inWorkspaceRoot(std::string(data), workspaceDir, root.empty() ? root_ : root));
    }
    // data with the workspace directory of the machine that ran a job and
    // the fixed workspace path replaced by the workspace root (ENGINE-006
    // rule 17).
    std::string inWorkspaceRoot(std::string data, const std::string& workspaceDir, const std::string& root) const {
        for (const std::string& from : {workspaceDir, std::string("/jolt/ws")}) {
            if (from.empty()) continue;
            for (std::size_t at = 0; (at = data.find(from, at)) != std::string::npos; at += root.size()) data.replace(at, from.size(), root);
        }
        return data;
    }
    void print(const std::string& text) {
        if (!opts_.print) return;
        std::lock_guard lock(printMu_);
        opts_.print(text);
    }
    void logOnly(const std::string& text) {
        std::lock_guard lock(logMu_);
        if (log_) log_->Write(gopp::as_bytes(text));
    }

    // Gives opts_.status the build's status now, one call at a time, so
    // that a status taken earlier never replaces a later one (ENGINE-006).
    void refreshStatus() {
        if (!opts_.status) return;
        std::lock_guard lock(statusMu_);
        opts_.status(status());
    }

    BuildStatus status() {
        BuildStatus s;
        auto now = std::chrono::steady_clock::now();
        // The jobs' states, without copying them: the lookups that
        // succeeded and the running jobs are looked up afterwards, outside
        // the build's lock.
        std::vector<JobId> lookups;
        std::vector<std::string> running;
        build_.Visit([&](const JobInfo& j) {
            if (j.state == State::failed) ++s.failed;
            if (j.kind == "lookup" && j.state == State::succeeded) lookups.push_back(j.id);
            if (j.kind != "job") return;
            if (j.state == State::succeeded) ++s.succeeded;
            if (j.state == State::running) running.push_back(j.name);
            if (j.state == State::pending || j.state == State::ready || j.state == State::staging) ++s.waiting;
        });
        {
            std::lock_guard lock(logMu_);
            for (JobId id : lookups) {
                if (auto it = lookupResults_.find(id); it != lookupResults_.end() && it->second == "hit") ++s.cached;
            }
            for (const auto& name : running) {
                // A job is running once its command started; until it has
                // its CPUs it is ready, so waiting (ENGINE-003).
                auto st = started_.find(name);
                if (st == started_.end()) {
                    ++s.waiting;
                    continue;
                }
                // Once its commands have succeeded and it has given its
                // CPUs back, it is succeeded while it stores its artifact,
                // uploads it and records its fingerprint; if one of them
                // fails, its state is failed (ENGINE-006 rule 14).
                if (gaveBack_.contains(name)) {
                    ++s.succeeded;
                    continue;
                }
                ++s.running;
                double secs = std::chrono::duration<double>(now - st->second).count();
                if (secs >= s.longest_seconds) {
                    s.longest_seconds = secs;
                    s.longest = name;
                }
            }
        }
        s.transfers = transfers_.Snapshot(now);
        if (opts_.window && !opts_.mute) s.window = window_.Lines();  // ENGINE-006 rules 29 and 31
        // The client's own work, as jobs (ENGINE-006 rule 24): nix.prepare,
        // index, toolchain.discover and image.unpack count; any of it is
        // named when it has been running longest.
        // Once interrupted, only the jobs that may finish count as running
        // (ENGINE-006 rule 27, ENGINE-003 rule 14), which the client's own
        // work, cancelled, isn't.
        auto w = work_->Count();
        const bool waits = !interrupted();
        if (waits) s.running += w.running;
        s.succeeded += w.succeeded;
        s.failed += w.failed;
        if (waits && !w.longest.empty() && w.longest_seconds >= s.longest_seconds) {
            s.longest_seconds = w.longest_seconds;
            s.longest = w.longest;
        }
        return s;
    }

    // The verbose level's line for a job that doesn't execute a command.
    void jobFinished(const JobInfo& j, std::chrono::steady_clock::duration d) {
        // A failure the scheduler didn't apply the failure policy for
        // itself: the client stops the cluster's jobs (ENGINE-018 rule 11).
        if (j.state == State::failed && remote_) {
            bool reported;
            {
                std::lock_guard lock(clusterFailedMu_);
                reported = clusterFailed_.contains(j.name);
            }
            if (!reported) unreportedFailure_ = true;
            syncRemoteStop();
        }
        if (j.kind == "job") return;
        std::string result;
        if (j.kind == "lookup") {
            std::lock_guard lock(logMu_);
            if (auto it = lookupResults_.find(j.id); it != lookupResults_.end()) result = ": " + it->second;
        }
        jobEmit(1, std::format("{} {} {}{} ({})\n", Name(j.state), j.kind, j.name, result, JobTime(d)));
    }

    // .jolt/log/<id>/, with <id> the start time in UTC, and latest; only the
    // 10 most recent are kept (ENGINE-006).
    void openLog() {
        std::string base = filepath::Join(root_, ".jolt", "log").str();
        os::MkdirAll(base, 0777);
        const std::string stamp = gopp::time::Now().UTC().Format("20060102T150405Z").str();
        std::string id = stamp;
        for (int n = 2; os::Mkdir(filepath::Join(base, id), 0777); ++n) {
            if (n > 1000) return;
            id = std::format("{}-{}", stamp, n);
        }
        logDir_ = filepath::Join(base, id).str();
        {
            std::lock_guard lock(logMu_);
            auto [f, err] = os::Create(filepath::Join(logDir_, "jolt.log"));
            if (!err) {
                log_ = f;
                for (const auto& line : preLog_) log_->Write(gopp::as_bytes(line));
            }
            preLog_.clear();
        }
        os::WriteFile(filepath::Join(base, "latest"), id + "\n", 0666);
        std::vector<std::string> dirs;
        auto [entries, rerr] = os::ReadDir(base);
        for (const auto& e : entries) {
            // A directory, or a symbolic link to one.
            if (auto [fi, serr] = os::Stat(filepath::Join(base, e->Name())); !serr && fi->IsDir()) dirs.push_back(e->Name().str());
        }
        // Names are start times, so their order is the order builds started;
        // -2, -3 come after the plain name of the same second.
        std::sort(dirs.begin(), dirs.end(), [](const std::string& a, const std::string& b) {
            auto key = [](const std::string& s) {
                auto dash = s.find('-');
                return std::pair(s.substr(0, dash), dash == std::string::npos ? 1 : std::stoi(s.substr(dash + 1)));
            };
            return key(a) < key(b);
        });
        while (dirs.size() > 10) {
            os::RemoveAll(filepath::Join(base, dirs.front()));
            dirs.erase(dirs.begin());
        }
    }
    std::set<std::string> announced_;  // jobs a request names, whose cache hits are shown (ENGINE-010)
    // The declared jobs that produce a requested artifact's files, which
    // their lookups check as reading them would (CACHE-001 rule 13).
    // Called with mu_ held.
    std::set<std::string> placing_;

    // The files of .jolt/out placed by hard link to the local cache's
    // files (ENGINE-004 rule 15), by build: "<fingerprint>\0<path in the
    // artifact>\0<file>\0" each.
    std::string outLinksFile() const { return filepath::Join(root_, ".jolt", "out.links").str(); }
    gopp::sync::Mutex outLinksMu_;
    void addOutLinks(const std::string& fp, const std::vector<cache::LocalCache::Linked>& linked) {
        if (linked.empty()) return;
        std::string text;
        for (const auto& l : linked) text += fp + '\0' + l.path + '\0' + l.at + '\0';
        std::lock_guard lock(outLinksMu_);
        auto [f, err] = os::OpenFile(outLinksFile(), os::O_WRONLY_ | os::O_CREATE_ | os::O_APPEND_, 0666);
        if (err) return;
        (void)f->WriteString(text);
        (void)f->Close();
    }
    // Empties .jolt/out (ENGINE-004). Its files that the last build placed
    // by hard link are removed one by one first, so that the local cache
    // records the change time that removing each gives its file, and
    // doesn't hash it again (CACHE-001 rule 11).
    void emptyOut() {
        if (auto [data, err] = os::ReadFile(outLinksFile()); !err && cache_) {
            std::string_view text = gopp::asStringView(data);
            std::vector<std::string_view> fields;
            for (std::size_t k = 0; k < text.size();) {
                std::size_t end = text.find('\0', k);
                if (end == std::string_view::npos) break;
                fields.push_back(text.substr(k, end - k));
                k = end + 1;
            }
            const std::string out = filepath::Join(root_, ".jolt", "out").str();
            for (std::size_t k = 0; k + 3 <= fields.size(); k += 3) {
                cache::LocalCache::Linked l{std::string(fields[k + 1]), std::string(fields[k + 2])};
                if (!l.at.starts_with(out + "/")) continue;
                cache_->RemovePlaced(std::string(fields[k]), l);
            }
        }
        os::Remove(outLinksFile());
        os::RemoveAll(filepath::Join(root_, ".jolt", "out"));
    }
    InspectLevel inspectLevel_ = InspectLevel::instance;
    bool inspectFound_ = false;
    std::string inspectInstance_;
    Inspection inspection_;

    // The # comment lines directly above a statement (ENGINE-009).
    static std::string docOf(const dsl::Stmt* s) {
        if (!s || s->trivia.blank_after_comments) return {};
        std::string doc;
        for (const auto& c : s->trivia.comments) {
            std::string line = c.text.starts_with(" ") ? c.text.substr(1) : c.text;
            doc += (doc.empty() ? "" : "\n") + line;
        }
        return doc;
    }

    // The task's definition and parameters (ENGINE-009).
    std::optional<std::string> inspectDefinition(const dsl::TaskDef& def, const Request& r) {
        Inspection& in = inspection_;
        inspectFound_ = true;
        in.task = def.name;
        in.file = def.file;
        in.line = def.pos.line;
        in.doc = docOf(def.stmt);
        in.salt = opts_.salt;
        in.cluster = cluster_;  // DSL-026
        auto declared = dsl::DeclaredParams(def);
        if (auto* e = std::get_if<dsl::Error>(&declared)) return e->String();
        for (const auto& p : std::get<std::vector<dsl::ParamDecl>>(declared)) {
            Inspection::Param ip;
            ip.name = p.name;
            ip.type = p.type.String();
            ip.allowed = p.allowed;
            ip.range = p.range;
            if (p.default_value) {
                dsl::EvalContext c(def.file, root_);
                auto dv = dsl::Evaluate(*p.default_value, dsl::Scope(), c, p.type);
                if (auto* v = std::get_if<dsl::Value>(&dv)) ip.default_value = *v;
            }
            if (def.stmt && def.stmt->body) {
                for (const auto& st : def.stmt->body->stmts) {
                    if (st.kind == dsl::Stmt::Kind::param && st.name == p.name) ip.doc = docOf(&st);
                }
            }
            bool bound = std::any_of(r.bindings.begin(), r.bindings.end(), [&](const dsl::Binding& b) { return b.name == p.name; });
            // A value -d gives is shown as coming from it (DSL-004).
            if (!bound) ip.from_option = defaultOption(def.name, p.name);
            if (!bound && ip.from_option.empty() && !p.default_value) in.unbound.push_back(p.name);
            in.params.push_back(std::move(ip));
        }
        return std::nullopt;
    }

    // For jolt inspect, the compiles of a task instance's cxx.scan jobs, as
    // the build creates them (CXX-006, ENGINE-009 rule 16): once the local
    // cache holds the results of its scans, and the compiles of the
    // dependencies whose modules artifacts it sees are known the same way.
    // Whether they are known; no job runs.
    bool inspectModuleCompiles(const std::string& name) {
        std::vector<std::string> scans;
        std::set<std::string> providers;
        {
            std::lock_guard lock(mu_);
            scans = scansOf(name);
            if (std::all_of(scans.begin(), scans.end(), [&](const std::string& id) { return declared_.at(id).created; })) return true;
            for (const auto& v : instances_.at(name).seen_modules) {
                auto it = declared_.find(v.producer);
                if (it != declared_.end() && it->second.instance != name) providers.insert(it->second.instance);
            }
        }
        for (const auto& p : providers) {
            if (!inspectModuleCompiles(p)) return false;
        }
        for (const auto& id : scans) {
            auto fp = inspectFingerprintOf(id);
            if (!fp.fingerprint || !cache_->Contains(ident::Hex(*fp.fingerprint))) return false;
        }
        return !createModuleCompiles(name);
    }

    // Everything else jolt inspect shows, once the request's task instance
    // and what it requires are evaluated (ENGINE-009).
    void gatherInspection() {
        Inspection& in = inspection_;
        const Instance* inst = nullptr;
        {
            std::lock_guard lock(mu_);
            inst = &instances_.at(inspectInstance_);
            in.has_instance = true;
            in.instance = inst->info.name;
            in.config = inst->info.config;
            in.out_dir = inst->out_dir;
            for (auto& p : in.params) {
                for (const auto& [k, v] : inst->params) {
                    if (k != p.name) continue;
                    p.value = v;
                    p.is_default = p.from_option.empty() && p.default_value && *p.default_value == v;
                }
            }
            in.config_reads = inst->reads;
            // The outputs a build request may name: those of the jobs it
            // declares (ENGINE-010, CLI-001 rule 9).
            for (const auto& j : inst->info.jobs) in.outputs.insert(in.outputs.end(), j.outputs.begin(), j.outputs.end());
            for (const auto& [n, priv] : inst->dep_entries) {
                Inspection::Dep d;
                d.instance = n;
                d.private_ = priv;
                auto it = instances_.find(n);
                if (it != instances_.end() && !it->second.info.config.empty() && it->second.info.config != inst->info.config) {
                    d.config = it->second.info.config;
                }
                in.deps.push_back(std::move(d));
            }
            in.tools = inst->tools_used;
            in.syslibs = inst->seen_syslibs;
            for (const auto& c : inst->checks) {
                const dsl::CheckFunction* fn = dsl::FindCheckFunction(c.call.function);
                const bool text = fn && fn->result == dsl::CheckFunction::Result::string;
                in.checks.push_back(Inspection::Check{c.call.Shown(), text ? "\"" + c.result + "\"" : c.result});
            }
            in.rules = inst->rules;
            in.rule_params = inst->rule_params;
            in.per_file = inst->per_file;
            in.artifacts = inst->exports;
            in.session_artifacts = inst->session;  // ENGINE-016 rule 8
        }
        // The default level shows no jobs and computes no fingerprint
        // (ENGINE-009).
        if (inspectLevel_ == InspectLevel::instance) return;
        // The jobs that a job creates when it runs (ENGINE-009 rule 16):
        // those it created from its result in the local cache, as the build
        // creates them, or none yet. Created before any job is shown, so
        // that the jobs that read the creating job's outputs read theirs,
        // as in the build. No job runs.
        std::size_t declared = 0;
        {
            std::lock_guard lock(mu_);
            declared = inst->info.jobs.size();
        }
        std::set<std::size_t> pending;  // creating jobs whose jobs aren't known, by index into the instance's jobs
        std::vector<std::size_t> scans;
        for (std::size_t k = 0; k < declared; ++k) {
            std::string id;
            {
                std::lock_guard lock(mu_);
                const dsl::DeclaredJob& j = inst->info.jobs[k];
                if (!createsJobs(j)) continue;
                // A scan's compile is created with the others of its task
                // instance, once they are all known (CXX-006).
                if (j.kind == "cxx.scan") {
                    scans.push_back(k);
                    continue;
                }
                id = j.id;
                if (!declared_.contains(id)) continue;
            }
            auto fp = inspectFingerprintOf(id);
            if (!fp.fingerprint || !cache_->Contains(ident::Hex(*fp.fingerprint)) || createJobs(id)) pending.insert(k);
        }
        if (!scans.empty() && !inspectModuleCompiles(inspectInstance_)) pending.insert(scans.begin(), scans.end());
        // Each job, followed by those it created, in the order they were
        // created.
        std::vector<std::pair<std::size_t, std::optional<std::size_t>>> order;  // a job's index, and its creating job's
        {
            std::lock_guard lock(mu_);
            // A build request may name the outputs of the jobs created
            // here too (ENGINE-010 rule 2, CLI-001 rule 9).
            for (std::size_t c = declared; c < inst->info.jobs.size(); ++c) {
                const auto& j = inst->info.jobs[c];
                in.outputs.insert(in.outputs.end(), j.outputs.begin(), j.outputs.end());
            }
            std::map<std::string, std::size_t> creators;  // index of each declared job, by id
            for (std::size_t k = 0; k < declared; ++k) creators[inst->info.jobs[k].id] = k;
            std::map<std::size_t, std::vector<std::size_t>> createdBy;
            for (std::size_t c = declared; c < inst->info.jobs.size(); ++c) {
                auto d = declared_.find(inst->info.jobs[c].id);
                if (d == declared_.end()) continue;
                if (auto it = creators.find(d->second.created_by); it != creators.end()) createdBy[it->second].push_back(c);
            }
            for (std::size_t k = 0; k < declared; ++k) {
                order.emplace_back(k, std::nullopt);
                if (auto it = createdBy.find(k); it != createdBy.end()) {
                    for (auto c : it->second) order.emplace_back(c, k);
                }
            }
        }
        std::map<std::size_t, std::string> names;  // of the creating jobs, by index
        for (const auto& [index, creator] : order) {
            dsl::DeclaredJob job;
            {
                std::lock_guard lock(mu_);
                job = inst->info.jobs[index];
                // As declared now: a job that read the outputs of a list job
                // reads those of the jobs it created (createJobs).
                if (auto it = declared_.find(job.id); it != declared_.end() && it->second.job) job = *it->second.job;
            }
            Inspection::Job ij;
            if (creator) ij.created_by = names[*creator];
            ij.creates_when_run = pending.contains(index);
            ij.kind = job.kind;
            ij.keep_going = job.keep_going;        // ENGINE-018 rule 10
            ij.after_failure = job.after_failure;
            ij.inputs = job.inputs;
            ij.outputs = job.outputs;
            ij.command = job.run;
            RunRequest req;
            std::set<std::string> producers;
            {
                std::lock_guard lock(mu_);
                auto it = declared_.find(job.id);
                if (it == declared_.end()) continue;
                req = it->second.req;
                producers = it->second.producers;
                markLocked(req, it->second.instance);
            }
            ij.name = req.name;
            names[index] = req.name;
            // The verbose level: its kind and name, and nothing else.
            if (inspectLevel_ == InspectLevel::jobs) {
                ij.inputs.clear();
                ij.outputs.clear();
                ij.command.clear();
                in.jobs.push_back(std::move(ij));
                continue;
            }
            auto fp = inspectFingerprintOf(job.id);
            // As declared now that the jobs it depends on were created: a
            // job that read a creating job's outputs reads those of the
            // jobs it created (createJobs).
            {
                std::lock_guard lock(mu_);
                if (auto it = declared_.find(job.id); it != declared_.end()) {
                    if (it->second.job) job = *it->second.job;
                    producers = it->second.producers;
                }
            }
            ij.inputs = job.inputs;
            if (fp.error) {
                ij.waits_for.push_back("(" + *fp.error + ")");
            } else if (!fp.unknown.empty()) {
                std::lock_guard lock(mu_);
                for (const auto& w : fp.unknown) ij.waits_for.push_back(declared_.at(w).req.name);
            } else {
                ij.fingerprint = ident::Hex(*fp.fingerprint);
                ij.cached = cache_->Contains(*ij.fingerprint);
            }
            // Its influences, once the fingerprints of what it reads are known.
            {
                bool known = true;
                for (const auto& p : producers) {
                    auto pf = fingerprintOf(p);
                    if (!pf.fingerprint) {
                        known = false;
                        continue;
                    }
                    req.producers[p] = *pf.fingerprint;
                    std::lock_guard lock(mu_);
                    ij.producer_jobs[ident::Hex(*pf.fingerprint)] = declared_.at(p).req.name;
                }
                if (known) {
                    req.job = &job;
                    req.lookup_only = true;
                    RunResult r = executor_->Run(req);
                    ij.influences = r.influences;
                    if (r.base) ij.base = ident::Hex(*r.base);
                    ij.include_record = r.include_record;
                }
            }
            in.jobs.push_back(std::move(ij));
        }
    }
    std::string taint_;     // with --force, one random taint for the build (ENGINE-007)

    // The salt and, for a requested task instance with --force, the taint
    // that its jobs' fingerprints include. Called with mu_ held.
    //
    // With --force, it waits until which task instances are requested is
    // settled: a task instance first reached as a dependency may be named
    // by a build request resolved later, or reached again from a task
    // instance a request passes on through (ENGINE-004), and a fingerprint
    // computed before then would miss its taint (ENGINE-007). Resolving
    // requests and instantiating task instances never waits for a job:
    // only for parsing, and for the evaluation of other task instances.
    void markLocked(RunRequest& req, const std::string& instance) {
        req.salt = opts_.salt;
        req.inspect = inspect_;
        // A check job is never forced: it belongs to no task instance, and
        // the task instances whose evaluations wait for it aren't settled
        // before it has its result (DSL-044).
        if (instances_.at(instance).check) return;
        if (opts_.force) {
            while (unsettled_ > 0 && !stopped_) changed_.Wait();
            // A build that stopped before then forces whatever it still runs.
            const Instance& inst = instances_.at(instance);
            if (unsettled_ > 0 || inst.requested || inst.on_command_line) req.taint = taint_;
        }
        const Instance& inst = instances_.at(instance);
        // With --remote, a local job's toolchain is the client's own (DIST-006).
        req.own_toolchain = remote_ && inst.local;
    }

    // Instances whose instantiation was cancelled will never be evaluated:
    // jobs waiting for them stop waiting.
    void buildStopped() {
        stopWork();
        {
            std::lock_guard lock(mu_);
            stopped_ = true;
            changed_.Broadcast();
            grouped_.Broadcast();
            for (auto& [n, inst] : instances_) settledLocked(inst);
        }
        // Before the remote build is open, releaseOutput does this.
        {
            std::lock_guard lock(holdMu_);
            if (holding_) {
                stopHeld_ = true;
                return;
            }
        }
        // The scheduler stops the build's cluster jobs as a first interrupt
        // would (ENGINE-003, StopBuild).
        syncRemoteStop();
    }

    // The client's StopBuild (ENGINE-003, ENGINE-018 rule 11): sent once the
    // build has stopped, unless every failure so far is of one task
    // instance's jobs and the scheduler applied the failure policy for each
    // itself, sparing what the client spares; an interrupt, a failure of
    // another task instance or one only the client knows (a job it ran
    // itself, a lookup) sends it, and then the scheduler spares nothing.
    std::atomic<bool> remoteStopSent_{false};
    std::atomic<bool> unreportedFailure_{false};
    gopp::sync::Mutex clusterFailedMu_;
    std::set<std::string> clusterFailed_;  // with clusterFailedMu_: the jobs the scheduler reported as failed, by name
    void syncRemoteStop() {
        if (!remote_ || !build_.Stopped()) return;
        if (build_.StopSparesAGroup() && !unreportedFailure_) return;
        if (remoteStopSent_.exchange(true)) return;
        remote_->Stop(false);
    }
    void clusterFailed(const std::string& name) {
        std::lock_guard lock(clusterFailedMu_);
        clusterFailed_.insert(name);
    }

    // ---- interrupts (ENGINE-003)

    gopp::sync::Mutex interruptMu_;
    int interrupts_ = 0;   // received so far
    bool ended_ = false;   // the build has ended: the client waits for its uploads
    // The jobs executing commands on this machine, whose sandboxes a second
    // interrupt kills; one stopped already once it has come.
    std::set<std::shared_ptr<sandbox::Cancel>> cancels_;
    // The build stopped, after a failure without --keep-going or an
    // interrupt: the client's own work for jobs that may not finish stops
    // at once (ENGINE-003 rule 14), lookups computing fingerprints, their
    // shared cache's lookups and downloads, the staging of jobs whose
    // commands haven't started, toolchain discovery. stopCtx_ is done then.
    std::atomic<bool> stopping_{false};
    std::pair<gopp::ptr<gopp::context::Context>, gopp::context::CancelFunc> stopCtx_ = gopp::context::WithCancel(gopp::context::Background());
    void stopWork() {
        if (stopping_.exchange(true)) return;
        stopCtx_.second();
    }
    // What stops the shared cache's lookups and downloads of the jobs that
    // a failure spares (ENGINE-018 rules 2 and 3): an interrupt.
    std::pair<gopp::ptr<gopp::context::Context>, gopp::context::CancelFunc> spareCtx_ = gopp::context::WithCancel(gopp::context::Background());

    // Whether the build has stopped for the declared job id: it stopped,
    // and the stop doesn't spare the job, as it spares those with
    // keep_going or after_failure of the failed job's task instance
    // (ENGINE-018 rules 2 and 3).
    bool halted(const std::string& id) {
        // Not stopped, for no job: what every job that waits for a CPU
        // asks, every few milliseconds, most often.
        if (!build_.Stopped()) return false;
        std::string group;
        bool keepGoing = false, afterFailure = false;
        {
            std::lock_guard lock(mu_);
            auto it = declared_.find(id);
            if (it != declared_.end()) {
                group = it->second.instance;
                keepGoing = it->second.job->keep_going;
                afterFailure = it->second.job->after_failure;
            }
        }
        return build_.StoppedFor(group, keepGoing, afterFailure);
    }
    // The work of the declared job id that the stop stops, as halted says.
    bool stoppingFor(const std::string& id) { return stopping_ && halted(id); }
    // What stops the shared cache's lookups and downloads of the declared
    // job id: chosen when they start, so a job a failure may spare, one
    // with keep_going or after_failure, gets the context only an interrupt
    // cancels unless the build has already stopped for it; otherwise a
    // download it starts before a failure that spares it, such as its
    // session parts' after it succeeded, would be cancelled by that failure
    // (ENGINE-018 rules 2, 3 and 11). A later failure that doesn't spare it
    // lets its transfer finish, as a stop lets Jolt's own transfers finish
    // (ENGINE-003 rule 14); what follows checks stoppingFor.
    gopp::ptr<gopp::context::Context> stopCtxFor(const std::string& id) {
        if (halted(id)) return stopCtx_.first;
        return mayBeSpared(id) || stopping_ ? spareCtx_.first : stopCtx_.first;
    }
    // Whether a failure may spare the declared job id: it has keep_going or
    // after_failure and a task instance.
    bool mayBeSpared(const std::string& id) {
        std::lock_guard lock(mu_);
        auto it = declared_.find(id);
        return it != declared_.end() && !it->second.instance.empty() && (it->second.job->keep_going || it->second.job->after_failure);
    }

    // A job of a declared job, with the task instance it belongs to and its
    // keep_going and after_failure (ENGINE-018). Called with mu_ held.
    JobSpec ofDeclared(JobSpec spec, const std::string& id) {
        const Declared& d = declared_.at(id);
        spec.group = d.instance;
        spec.keep_going = d.job->keep_going;
        spec.after_failure = d.job->after_failure;
        return spec;
    }

    // ---- after_failure (ENGINE-018 rule 5)

    // The outputs of a job that failed, which its task exports into a
    // session artifact, kept on the client for the after_failure jobs that
    // read them, by job id: each a directory that holds them at their paths
    // relative to ${out}. Removed when the session ends.
    gopp::sync::Mutex keptMu_;
    std::string keptDir_;                       // with keptMu_, made when first needed
    std::map<std::string, std::string> kept_;   // with keptMu_

    // The paths of the declared job id's outputs that its task instance
    // exports into a session artifact, requested or not. Called with mu_
    // held.
    std::vector<std::string> sessionOutputsLocked(const std::string& id) {
        std::vector<std::string> out;
        auto d = declared_.find(id);
        if (d == declared_.end() || standsForCreated(d->second)) return out;
        const Instance& inst = instances_.at(d->second.instance);
        for (const auto& [art, fields] : inst.session) {
            std::vector<dsl::Value> files;
            for (const auto& [f, v] : fields) artifactFiles(v, files);
            for (const auto& f : files) {
                if (f.producer == id && std::find(out.begin(), out.end(), f.text) == out.end()) out.push_back(f.text);
            }
        }
        return out;
    }

    // Whether a job of the declared job id's task instance has after_failure
    // = true. Called with mu_ held.
    bool instanceHasAfterFailureLocked(const std::string& id) {
        auto d = declared_.find(id);
        if (d == declared_.end()) return false;
        auto ids = declaredOf_.find(d->second.instance);
        if (ids == declaredOf_.end()) return false;
        return std::any_of(ids->second.begin(), ids->second.end(), [&](const std::string& x) { return declared_.at(x).job->after_failure; });
    }

    // Keeps the paths of a job's ${out}, out, that exist, for the
    // after_failure jobs that read its outputs after it failed.
    // The directory that keeps what the after_failure jobs get of the
    // declared job id, should it fail; "" if it can't be made.
    std::string keptDirFor(const std::string& id) {
        std::lock_guard lock(keptMu_);
        if (keptDir_.empty()) {
            const std::string jobs = filepath::Join(cache_->Dir(), "jobs").str();
            os::MkdirAll(jobs, 0777);
            auto [made, err] = os::MkdirTemp(jobs, "after-failure-*");
            if (err) return "";
            keptDir_ = made.str();
        }
        return filepath::Join(keptDir_, encode(id)).str();
    }

    void keepForAfterFailure(const std::string& id, const std::vector<std::string>& paths, const std::string& out) {
        const std::string dir = keptDirFor(id);
        if (dir.empty()) return;
        (void)os::RemoveAll(dir);
        for (std::string path : paths) {
            std::string from = below(out, path);
            while (from.ends_with("/")) from.pop_back();
            auto [fi, serr] = os::Lstat(from);
            if (serr) continue;
            std::string to = below(dir, path);
            while (to.ends_with("/")) to.pop_back();
            if (fi->IsDir()) {
                os::MkdirAll(to, 0777);
                if (autotools::CopyTree(from, to)) continue;
            } else {
                os::MkdirAll(filepath::Dir(to), 0777);
                if (copyFile(from, to)) continue;
            }
        }
        std::lock_guard lock(keptMu_);
        kept_[id] = dir;
    }

    // The tree of the files below dir, for a worker to stage (DIST-003);
    // nothing if it has none. Its symbolic links and empty directories are
    // left out.
    std::variant<std::optional<dist::MerkleTree>, std::string> keptTree(const std::string& dir) {
        auto listed = files::ListDirectory(dir, false, false);
        if (auto* e = std::get_if<std::string>(&listed)) return *e;
        std::vector<dist::FileInput> inputs;
        for (const auto& item : std::get<std::vector<files::Item>>(listed)) {
            if (item.kind != files::Item::Kind::file) continue;
            auto hash = ident::HashFile(item.from);
            auto [fi, serr] = os::Stat(item.from);
            if (!hash || serr) return std::format("can't read {}", item.from);
            inputs.push_back(dist::FileInput{item.path, *hash, static_cast<std::uint64_t>(fi->Size()), item.executable});
        }
        if (inputs.empty()) return std::optional<dist::MerkleTree>{};
        auto tree = dist::BuildTree(inputs, dir);
        if (auto* e = std::get_if<std::string>(&tree)) return *e;
        return std::optional<dist::MerkleTree>(std::get<dist::MerkleTree>(std::move(tree)));
    }

    void removeKept() {
        std::lock_guard lock(keptMu_);
        if (!keptDir_.empty()) (void)os::RemoveAll(keptDir_);
        keptDir_.clear();
        kept_.clear();
    }

    // Whether the after_failure job id runs after a failure, and
    // otherwise the engine jobs of its producers that haven't ended, for
    // which it waits (ENGINE-018 rules 3 to 5). Called with mu_ held.
    std::pair<bool, std::vector<JobId>> afterFailureLocked(const std::string& id) {
        bool failure = false;
        std::vector<JobId> waiting;
        for (const auto& p : declared_.at(id).producers) {
            const JobId e = need(p);
            const State st = build_.StateOf(e);
            if (!IsFinal(st)) waiting.push_back(e);
            else if (st != State::succeeded || declared_.at(p).after_failure_run) failure = true;
        }
        return {failure && waiting.empty(), waiting};
    }

    bool interrupted() {
        std::lock_guard lock(interruptMu_);
        return interrupts_ > 0;
    }

    // The first interrupt stops scheduling as a failure does: running jobs
    // finish and publish, the others are cancelled. The second cancels the
    // running jobs too, on this machine and on the cluster, and none
    // publishes what it did; the uploads that haven't finished are dropped.
    // Once the build has ended, an interrupt stops the waiting for uploads
    // (CACHE-002).
    // cancel: jolt monitor's cancel of a build whose inputs changed
    // (ENGINE-017 rule 5), as a first and second interrupt at once, without
    // the first's line.
    void interrupt(bool cancel = false) {
        int n;
        bool ended;
        bool first = false;
        std::vector<std::shared_ptr<sandbox::Cancel>> running;
        {
            std::lock_guard lock(interruptMu_);
            if (cancel && interrupts_ == 0) {
                interrupts_ = 1;
                first = true;
            }
            n = ++interrupts_;
            ended = ended_;
            if (n == 2 && !ended) running.assign(cancels_.begin(), cancels_.end());
        }
        if (!ended && (n == 1 || first)) {
            build_.Interrupt();
            spareCtx_.second();  // ENGINE-018
            // A build that a failure had stopped, sparing jobs: the
            // interrupt stops them on the cluster too (ENGINE-018 rule 11).
            syncRemoteStop();
        }
        // What the build waits for now, above the status line and in
        // jolt.log (ENGINE-006 rule 27): the running jobs the status line
        // counts, those that may finish (ENGINE-003 rule 14), once the
        // others are cancelled.
        if (n == 1) emit(0, InterruptedText(ended ? 0 : status().running) + "\n");
        if (!ended && n == 2) {
            stopWork();
            for (const auto& c : running) c->Stop();
            if (remote_) remote_->Stop(true);
        }
        if ((ended || n >= 2) && shared_) shared_->Drop();
    }

    // A job's way to be cancelled by a second interrupt, while it executes
    // commands on this machine.
    std::shared_ptr<sandbox::Cancel> cancellable() {
        auto c = std::make_shared<sandbox::Cancel>();
        std::lock_guard lock(interruptMu_);
        if (interrupts_ >= 2) c->Stop();
        else cancels_.insert(c);
        return c;
    }
    void cancellableDone(const std::shared_ptr<sandbox::Cancel>& c) {
        std::lock_guard lock(interruptMu_);
        cancels_.erase(c);
    }

    // Takes the interrupts of opts_.interrupts while it lives, on a fiber
    // of its own, which ends before it does.
    class InterruptsTaken {
    public:
        explicit InterruptsTaken(Session& s) {
            if (!s.opts_.interrupts) return;
            done_->Add(1);
            gopp::go([&s, c = *s.opts_.interrupts, stop = stop_, done = done_] {
                for (bool stopped = false; !stopped;) {
                    gopp::select(gopp::recv(c, [&](int v) { s.interrupt(v == CancelBuild); }), gopp::recv(stop, [&](bool) { stopped = true; }));
                }
                done->Done();
            });
        }
        ~InterruptsTaken() {
            stop_.close();
            done_->Wait();
        }
        InterruptsTaken(const InterruptsTaken&) = delete;
        InterruptsTaken& operator=(const InterruptsTaken&) = delete;

    private:
        gopp::chan<bool> stop_ = gopp::make_chan<bool>();
        std::shared_ptr<gopp::sync::WaitGroup> done_ = std::make_shared<gopp::sync::WaitGroup>();
    };

    // The external jobserver (ENGINE-005): --jobserver's, which must be a
    // FIFO or a character device (an error makes the command exit with
    // code 2), or else MAKEFLAGS's --jobserver-auth=fifo:<path>, ignored
    // with a warning if it can't be used.
    std::optional<std::string> openJobserver() {
        std::optional<std::string> path = opts_.jobserver;
        if (!path) {
            std::optional<std::string> makeflags;
            if (opts_.environment) {
                for (const auto& [k, v] : *opts_.environment) {
                    if (k == "MAKEFLAGS") makeflags = v;
                }
            } else if (auto [v, set] = os::LookupEnv("MAKEFLAGS"); set) {
                makeflags = v.str();
            }
            if (!makeflags) return std::nullopt;
            MakeflagsJobserver m = ParseMakeflags(*makeflags);
            if (m.warning) notes_.push_back(*m.warning);
            if (!m.path) return std::nullopt;
            auto js = Jobserver::Open(*m.path);
            if (auto* e = std::get_if<std::string>(&js)) {
                notes_.push_back(std::format("warning: ignoring MAKEFLAGS's jobserver: {}", *e));
                return std::nullopt;
            }
            executor_->SetJobserver(std::move(std::get<std::unique_ptr<Jobserver>>(js)));
        } else {
            auto js = Jobserver::Open(*path);
            if (auto* e = std::get_if<std::string>(&js)) return std::format("--jobserver: {}", *e);
            executor_->SetJobserver(std::move(std::get<std::unique_ptr<Jobserver>>(js)));
        }
        // Every slot taken is given back, also when the build is interrupted.
        Jobserver::GiveBackOnSignals();
        return std::nullopt;
    }

    // The ca, cache and scheduler of the user's client.conf replace
    // jolt.workspace's, each one it sets; cluster_ records which file set
    // each one used (DSL-026). A client.conf ca is absolute, so root_ / ca
    // is that path.
    std::optional<std::string> applyClientConfig() {
        ClientConfig cc;
        std::string conf;
        if (opts_.client_config) {
            auto r = LoadClientConfig(*opts_.client_config);
            if (auto* e = std::get_if<std::string>(&r)) return *e;
            cc = std::get<ClientConfig>(r);
            conf = *opts_.client_config;
        }
        // The interval of the running lines (ENGINE-006 rule 30, DSL-026).
        if (opts_.running_interval) {
            runningInterval_ = *opts_.running_interval;
        } else if (cc.running_interval) {
            runningInterval_ = *cc.running_interval;
        }
        credentials_ = cc.credentials;  // DOWNLOAD-003
        if (cc.scheduler_url) settings_.scheduler_url = cc.scheduler_url;
        if (cc.cache_url) settings_.cache_url = cc.cache_url;
        if (cc.ca) settings_.ca = *cc.ca;
        if (cc.maven_repository) {  // JAVA-001 rule 8
            mavenRepository_ = java::RepositoryOf(*cc.maven_repository);
            mavenRepositoryFrom_ = std::format("{} line {}", conf, cc.maven_repository_line);
        }
        const std::string ws = "jolt.workspace";
        if (settings_.scheduler_url) cluster_.push_back({"scheduler", *settings_.scheduler_url, cc.scheduler_url ? conf : ws});
        if (settings_.cache_url) cluster_.push_back({"cache", *settings_.cache_url, cc.cache_url ? conf : ws});
        if (settings_.ca) cluster_.push_back({"ca", *settings_.ca, cc.ca ? conf : ws});
        // The build mode: the command line's replaces client.conf's; local
        // without either (DIST-007).
        if (opts_.mode) {
            mode_ = *opts_.mode;
            modeFrom_ = opts_.mode_option.empty() ? "--" + std::string(BuildModeName(mode_)) : opts_.mode_option;
        } else if (cc.mode) {
            mode_ = *cc.mode;
            modeFrom_ = std::format("{} line {}", conf, cc.mode_line);
            modeInConf_ = true;
        }
        // The source of every dotnet toolchain's packages (DOTNET-001 rule 9).
        if (cc.nuget_source) {
            nugetSource_ = *cc.nuget_source;
            nugetSourceFrom_ = std::format("{} line {}", conf, cc.nuget_source_line);
        }
        if (auto e = planEmail(cc, conf)) return e;
        // jolt compdb runs its needed jobs on the client (IDE-002 rule 1).
        if (opts_.compdb && (mode_ == BuildMode::remote || mode_ == BuildMode::remote_only)) {
            mode_ = BuildMode::local;
            modeFrom_ = "jolt generate compdb";
            modeInConf_ = false;
        }
        return std::nullopt;
    }
    // jolt build's email report (ENGINE-015 rules 1, 4 and 13): client.conf's
    // email block turns it on; each of to, cc, bcc and when comes from the
    // option, else client.conf, else the root's jolt.workspace, else its
    // default. An option without the block, and no recipient at all, are
    // errors before the build starts.
    std::optional<std::string> planEmail(const ClientConfig& cc, const std::string& conf) {
        if (!opts_.email) return std::nullopt;
        const EmailRequest& req = *opts_.email;
        if (!cc.email) {
            if (req.when) {
                return std::format("--email-when needs the email block of client.conf ({}), which names the mail server; it has none",
                                   opts_.client_config ? *opts_.client_config : std::string("client.conf"));
            }
            return std::nullopt;  // reports are off on this machine (rule 13)
        }
        const dsl::EmailBlock& c = *cc.email;
        const std::optional<dsl::EmailBlock>& w = settings_.email;
        EmailPlan p;
        p.server = *c.server;
        p.mail_server = std::get<dsl::MailServer>(dsl::ParseMailServer(p.server));
        p.from = *c.from;
        p.username = c.username;
        p.ca = cc.ca;
        auto pick = [&](const char* name, std::optional<dsl::EmailList> dsl::EmailBlock::*field, std::vector<std::string>& into) {
            std::string from;
            if ((c.*field)) {
                into = (c.*field)->addresses;
                from = std::format("{} line {}", conf, (c.*field)->line);
            } else if (w && ((*w).*field)) {
                into = ((*w).*field)->addresses;
                from = std::format("jolt.workspace line {}", ((*w).*field)->line);
            }
            std::string list;
            for (const auto& a : into) list += (list.empty() ? "" : ", ") + a;
            if (list.empty()) list = "(none)";
            emailLines_.push_back(from.empty() ? std::format("email {} {} by default", name, list) : std::format("email {} {} from {}", name, list, from));
        };
        pick("to", &dsl::EmailBlock::to, p.to);
        pick("cc", &dsl::EmailBlock::cc, p.cc);
        pick("bcc", &dsl::EmailBlock::bcc, p.bcc);
        // when: --email-when, else client.conf's, else jolt.workspace's,
        // else always (rules 4, 6 and 13).
        std::string whenFrom;
        if (req.when) {
            p.when = *req.when;
            whenFrom = "from --email-when";
        } else if (c.when) {
            p.when = *c.when;
            whenFrom = std::format("from {} line {}", conf, c.when_line);
        } else if (w && w->when) {
            p.when = *w->when;
            whenFrom = std::format("from jolt.workspace line {}", w->when_line);
        } else {
            whenFrom = "by default";
        }
        emailLines_.push_back(std::format("email when {} {}", dsl::EmailWhenName(p.when), whenFrom));
        if (p.when == dsl::EmailWhen::never) return std::nullopt;  // no report (rule 6)
        if (p.to.empty() && p.cc.empty() && p.bcc.empty()) {
            return std::format("{}:{}: the email block of client.conf and jolt.workspace give no recipient: set to, cc or bcc in either",
                               conf, c.line);
        }
        emailPlan_ = std::move(p);
        return std::nullopt;
    }
    std::optional<EmailPlan> emailPlan_;
    std::map<std::string, std::string> failedOutput_;  // with logMu_
    std::vector<PlacedArtifact> placedReports_;        // with logMu_
    std::set<std::string> emailConfigs_;
    std::vector<std::pair<std::string, std::string>> failedReports_;  // job name, JUnit XML; with logMu_
    std::set<std::string> emailRequested_;  // the requested task instances' names
    std::vector<std::string> emailLines_;  // jolt build -v's lines of where each came from (rule 13)

    std::vector<Inspection::ClusterSetting> cluster_;
    // The build mode (DIST-007), and where it was selected: the option as
    // given, or client.conf and its line; empty for the default.
    BuildMode mode_ = opts_.mode.value_or(BuildMode::local);
    std::string modeFrom_;
    bool modeInConf_ = false;
    bool remoteMode() const { return IsRemote(mode_); }

    // What a remote mode needs before the build starts: a scheduler
    // (ENGINE-005, DIST-007) in jolt.workspace or client.conf, a shared
    // cache (DIST-001), a token (SEC-001) and the workspace's ca, if it
    // names one. An error makes the command exit with code 2.
    std::optional<std::string> remoteNeeds() {
        if (!settings_.scheduler_url) {
            return std::format("the build mode {}, selected {} {}, needs a scheduler in jolt.workspace or client.conf", BuildModeName(mode_),
                               modeInConf_ ? "in" : "with", modeFrom_);
        }
        if (!settings_.cache_url) return std::string("--remote needs a shared cache in jolt.workspace");
        sec::TokenSource src;
        if (opts_.token) {
            src.env = opts_.token->env;
            src.file = opts_.token->file;
        } else {
            src = sec::TokenSource::FromEnvironment();
        }
        auto token = sec::LoadToken(src);
        if (auto* e = std::get_if<sec::TokenError>(&token)) return e->message;
        const auto& t = std::get<std::optional<std::string>>(token);
        if (!t) return std::string("jolt build --remote: no token is configured: set JOLT_TOKEN or run jolt login");
        remoteToken_ = *t;
        if (settings_.ca) {
            std::string ca = below(root_, *settings_.ca);
            auto text = readFile(ca);
            if (!text) return std::format("can't read the ca {}", ca);
            remoteCa_ = *text;
        }
        return std::nullopt;
    }

    // A configuration's execution platform (DSL-005).
    static std::pair<std::string, std::string> platformOf(const dsl::Config& c) {
        std::string os = c.exec_os, arch = c.exec_arch;
        if (os.empty() && c.attrs.contains("os")) os = c.attrs.at("os").Plain();
        if (arch.empty() && c.attrs.contains("arch")) arch = c.attrs.at("arch").Plain();
        return {os, arch};
    }

    // This machine's OS and architecture, the platform of the build's Nix
    // environment (DIST-005).
    static std::string machineOs() {
#if defined(__linux__)
        return "linux";
#elif defined(__APPLE__)
        return "macos";
#else
        return "windows";
#endif
    }
    static std::string machineArch() {
#if defined(__x86_64__) || defined(_M_X64)
        return "amd64";
#elif defined(__aarch64__) || defined(_M_ARM64)
        return "arm64";
#else
        return "unknown";
#endif
    }

    // Whether a configuration's toolchain of kind and version is a Nix
    // toolchain of the build's Nix environment: its C++ driver, found on
    // the environment's PATH, is in /nix/store (CXX-005, DIST-005).
    bool nixToolchain(const dsl::Toolchain& t) const {
        if (!nix_ || (t.kind != "gcc" && t.kind != "clang")) return false;
        std::string path = nix_->Variable("PATH").value_or("");
        for (const auto& driver : CxxDriverCandidates(t)) {
            std::optional<std::string> exe;
            if (driver.find('/') == std::string::npos) {
                exe = ident::FindOnPath(driver, path);
            } else if (auto [fi, err] = os::Stat(driver); !err && fi->Mode().IsRegular()) {
                exe = driver;
            }
            if (exe) {
                auto [abs, err] = filepath::Abs(*exe);
                return ident::InNixStore(err ? filepath::Clean(*exe).str() : abs.str());
            }
        }
        return false;
    }

    // Whether a program found on the PATH of the build's Nix environment is
    // in the Nix store: a go or rust toolchain whose identity the client
    // computes from the environment, as for a Nix C/C++ toolchain (CXX-005,
    // DIST-005).
    bool nixProgram(const std::string& name) const {
        if (!nix_) return false;
        auto exe = ident::FindOnPath(name, nix_->Variable("PATH").value_or(""));
        if (!exe) return false;
        auto [abs, err] = filepath::Abs(*exe);
        return ident::InNixStore(err ? filepath::Clean(*exe).str() : abs.str());
    }

    // The request of a configuration's toolchain of a kind (DIST-001).
    static dist::RemoteToolchainRequest toolchainRequest(const std::string& name, const dsl::Config& c, const dsl::Toolchain& t) {
        dist::RemoteToolchainRequest r;
        r.configuration = name;
        std::tie(r.os, r.arch) = platformOf(c);
        r.kind = t.kind;
        r.version = t.version;  // the definition's (DSL-023)
        // The configuration's own arch, which may differ from its execution
        // platform's (DIST-001 rule 10).
        if (auto a = c.attrs.find("arch"); a != c.attrs.end()) r.target_arch = a->second.Plain();
        return r;
    }

    // Opens the build on the scheduler (DIST-001), under the shared cache's
    // build id, asking for an identity of every installed toolchain that
    // jolt.workspace's configurations name. An error exits with 2.
    std::optional<std::string> openRemote() {
        if (!shared_ || !shared_->client()) return std::string("--remote needs the shared cache of jolt.workspace");
        // The execution platforms of the configurations that name rust.
        std::set<std::pair<std::string, std::string>> rustPlatforms;
        for (const auto& [name, c] : configs_) {
            // A configuration with a root needs no toolchain of the workers:
            // its jobs find it inside the image (SANDBOX-008).
            if (c.root) continue;
            // Its C/C++ toolchain, unless a task provides it (DSL-016,
            // DSL-023), its go toolchain (GO-001), its rust toolchain
            // (RUST-001) and its python toolchain (PYTHON-001), one request
            // per kind (DIST-001).
            const dsl::Toolchain* tc = c.CxxToolchain();
            if (tc && tc->task.empty() && !nixToolchain(*tc)) {
                // A Nix toolchain's identity comes from the build's Nix
                // environment: the scheduler isn't asked for one (CXX-005, DIST-005).
                toolchainRequests_.push_back(toolchainRequest(name, c, *tc));
            }
            if (const dsl::Toolchain* g = c.GoToolchain(); g && !nixProgram("go")) toolchainRequests_.push_back(toolchainRequest(name, c, *g));
            // Its zig toolchain (ZIG-001 rule 1).
            if (const dsl::Toolchain* z = c.ZigToolchain(); z && !nixProgram("zig")) toolchainRequests_.push_back(toolchainRequest(name, c, *z));
            // Its dotnet toolchain (DOTNET-001 rule 1).
            if (const dsl::Toolchain* d = c.DotnetToolchain(); d && d->task.empty() && !nixProgram("dotnet")) {
                toolchainRequests_.push_back(toolchainRequest(name, c, *d));
            }
            // Its java toolchain, unless a task provides the JDK (JAVA-001 rule 1).
            if (const dsl::Toolchain* j = c.JavaToolchain(); j && j->task.empty() && !nixProgram("javac")) {
                toolchainRequests_.push_back(toolchainRequest(name, c, *j));
            }
            // Its node toolchain, unless a task provides it (NODE-001 rules 1 and 2).
            if (const dsl::Toolchain* n = c.NodeToolchain(); n && n->task.empty() && !nixProgram("node")) {
                toolchainRequests_.push_back(toolchainRequest(name, c, *n));
            }
            if (const dsl::Toolchain* r = c.RustToolchain()) {
                if (!nixProgram("rustc")) toolchainRequests_.push_back(toolchainRequest(name, c, *r));
                rustPlatforms.insert(platformOf(c));
            }
            // Its python toolchain, whose identity is its interpreter's,
            // unless a task provides the interpreter (PYTHON-001 rules 1,
            // 8 and 10).
            if (const dsl::Toolchain* p = c.PythonToolchain(); p && p->task.empty() && !nixProgram("python3")) {
                toolchainRequests_.push_back(toolchainRequest(name, c, *p));
            }
            // Its perl toolchain, whose identity is its interpreter's, or
            // the builtin perl, which its jobs that use perl use if it names
            // none, unless a task provides the interpreter (PERL-001 rules
            // 1, 9, 11 and 12). The scheduler answers for a request no
            // worker can serve only when a job asks for it.
            if (const dsl::Toolchain& p = c.PerlToolchainOrBuiltin(); p.task.empty() && !nixProgram("perl")) {
                toolchainRequests_.push_back(toolchainRequest(name, c, p));
            }
        }
        // The C/C++ toolchain of the builtin configuration host, which links
        // the build scripts of rust jobs that cross-compile (RUST-001 rule
        // 8), when host has one: of its kind and version, for each execution
        // platform of the configurations that name rust, not for the
        // client's (DIST-001).
        if (!rustPlatforms.empty()) {
            auto h = config(std::string("host"));
            if (auto* hc = std::get_if<const dsl::Config*>(&h)) {
                const dsl::Toolchain* tc = (*hc)->CxxToolchain();
                if (tc && tc->task.empty() && !nixToolchain(*tc)) {
                    for (const auto& [os, arch] : rustPlatforms) {
                        dist::RemoteToolchainRequest r = toolchainRequest("host", **hc, *tc);
                        r.os = os;
                        r.arch = arch;
                        r.target_arch = arch;  // host compiles for its own platform
                        toolchainRequests_.push_back(std::move(r));
                    }
                }
            }
        }
        dist::RemoteOptions o;
        o.url = *settings_.scheduler_url;
        o.ca_pem = remoteCa_;
        o.token = remoteToken_;
        o.build_id = shared_->Build();
        o.priority = opts_.priority;
        o.keep_going = opts_.keep_going;
        o.toolchains = toolchainRequests_;
        o.fingerprint_format_version = ident::FormatVersion;
        o.jolt_version = opts_.jolt_version;
        o.nix_environment = nix_;  // DIST-005
        if (nix_) {
            // Its local store paths, uploaded to the shared cache with a ci
            // or worker token, or else exported with their derivations,
            // before the build is submitted (DIST-005).
            dist::NixExportOptions x;
            x.cache = shared_->client();
            x.build = shared_->Build();
            x.may_write = shared_->MayWrite();
            x.client = opts_.environment ? *opts_.environment : ident::ProcessEnvironment();
            x.tmp = filepath::Join(cache_->Dir(), "tmp", "nix-nars").str();
            x.substituted = opts_.nix_substituted;
            x.http = opts_.http;
            x.warn = [this](const std::string& text) { emit(0, "warning: " + text + "\n"); };
            x.debug = [this](const std::string& line) { emit(2, line + "\n"); };
            auto exported = dist::ExportNixEnvironment(*nix_, x);
            if (auto* e = std::get_if<std::string>(&exported)) return *e;
            auto& ex = std::get<dist::NixExport>(exported);
            if (!ex.uploaded.empty()) {
                emit(1, std::format("uploaded {} local Nix store paths of the build's Nix environment to the shared cache\n", ex.uploaded.size()));
            }
            // Input sources of its derivations that no cache has (rule 24).
            if (!ex.sources_uploaded.empty()) {
                emit(1, std::format("uploaded {} local input sources of the build's Nix environment's derivations to the shared cache\n",
                                    ex.sources_uploaded.size()));
            }
            if (!ex.pushed.empty()) {
                emit(1, std::format("pushed {} local input sources of the build's Nix environment's derivations to the object store\n",
                                    ex.pushed.size()));
            }
            o.nix_environment = std::make_shared<const ident::NixEnvironment>(std::move(ex.environment));
        }
        if (opts_.remote_backoff) o.backoff = *opts_.remote_backoff;
        if (opts_.remote_timeout) o.answer_timeout = *opts_.remote_timeout;
        if (opts_.remote_clang_tidy_wait) o.clang_tidy_wait = *opts_.remote_clang_tidy_wait;
        o.debug = [this](const std::string& line) { emit(2, line + "\n"); };
        auto rb = dist::RemoteBuild::Open(std::move(o));
        if (auto* e = std::get_if<std::string>(&rb)) return *e;
        remote_ = std::move(std::get<std::unique_ptr<dist::RemoteBuild>>(rb));
        // The holds also protect the workspace objects it pushes (DIST-001).
        shared_->KeepHolds();
        dist::RemoteBuild* r = remote_.get();
        auto requests = toolchainRequests_;
        executor_->SetRemoteToolchain([this, r, requests](const dsl::Config& c,
                                                          const std::string& which) -> std::optional<std::variant<Executor::ChosenToolchain, std::string>> {
            auto [os, arch] = platformOf(c);
            const dsl::Toolchain* tc = which == "go"       ? c.GoToolchain()
                                       : which == "rust"   ? c.RustToolchain()
                                       : which == "zig"    ? c.ZigToolchain()
                                       : which == "java"   ? c.JavaToolchain()
                                       : which == "node"   ? c.NodeToolchain()
                                       : which == "python" ? c.PythonToolchain()
                                       : which == "perl"   ? &c.PerlToolchainOrBuiltin()
                                       : which == "dotnet" ? c.DotnetToolchain()
                                                           : c.CxxToolchain();
            if (!tc) return std::format("the configuration \"{}\" names no {} toolchain", c.name, which == "cxx" ? std::string("C/C++") : which);
            const std::string kind = tc->kind, version = tc->version;
            // A Nix toolchain's identity, computed here from the build's Nix
            // environment (CXX-005, DIST-005).
            if (which == "cxx" && nixToolchain(*tc)) return std::nullopt;
            if (which == "go" && nixProgram("go")) return std::nullopt;
            if (which == "rust" && nixProgram("rustc")) return std::nullopt;
            if (which == "zig" && nixProgram("zig")) return std::nullopt;
            if (which == "java" && nixProgram("javac")) return std::nullopt;
            if (which == "node" && nixProgram("node")) return std::nullopt;
            if (which == "python" && nixProgram("python3")) return std::nullopt;
            if (which == "perl" && nixProgram("perl")) return std::nullopt;
            if (which == "dotnet" && nixProgram("dotnet")) return std::nullopt;
            // The configuration's request of its execution platform: the
            // builtin configuration host has one per platform (RUST-001
            // rule 8).
            std::optional<std::size_t> found;
            for (std::size_t i = 0; i < requests.size() && !found; ++i) {
                const auto& q = requests[i];
                if (q.configuration == c.name && q.kind == kind && q.os == os && q.arch == arch) found = i;
            }
            // A configuration made for @exec: the request of the
            // same toolchain and platform.
            for (std::size_t i = 0; i < requests.size() && !found; ++i) {
                const auto& q = requests[i];
                if (q.kind == kind && q.version == version && q.os == os && q.arch == arch) found = i;
            }
            if (!found) return std::format("the configuration \"{}\" names no toolchain the scheduler was asked for", c.name);
            auto chosen = r->Toolchain(*found);
            if (auto* e = std::get_if<std::string>(&chosen)) return *e;
            const auto& ch = std::get<dist::RemoteToolchainChoice>(chosen);
            return Executor::ChosenToolchain{ch.identity, ch.triple};
        });
        // A cxx.tidy job's clang-tidy identity, chosen among the workers
        // that report its toolchain's chosen identity (CXX-010 rule 12).
        executor_->SetRemoteClangTidy([this, r, requests](const dsl::Config& c) -> std::variant<ident::Digest, std::string> {
            auto [os, arch] = platformOf(c);
            const dsl::Toolchain* tc = c.CxxToolchain();
            if (!tc) return std::format("the configuration \"{}\" names no C/C++ toolchain", c.name);
            std::optional<std::size_t> found;
            for (std::size_t i = 0; i < requests.size() && !found; ++i) {
                const auto& q = requests[i];
                if (q.configuration == c.name && q.kind == tc->kind && q.os == os && q.arch == arch) found = i;
            }
            for (std::size_t i = 0; i < requests.size() && !found; ++i) {
                const auto& q = requests[i];
                if (q.kind == tc->kind && q.version == tc->version && q.os == os && q.arch == arch) found = i;
            }
            if (!found) return std::format("the configuration \"{}\" names no toolchain the scheduler was asked for", c.name);
            return r->ClangTidy(*found);
        });
        // The client also takes the build's jobs that would wait, unless
        // --remote-only or a jobserver says otherwise (DIST-001 rules 25
        // and 34, ENGINE-005).
        startOffers();
        return std::nullopt;
    }

    // ---- the client as a worker of its own build (DIST-001 rules 25 to 37)

    // The client's OS and architecture, as a worker reports its own.
    static std::pair<std::string, std::string> clientPlatform() {
#if defined(__x86_64__) || defined(_M_X64)
        const char* arch = "amd64";
#elif defined(__aarch64__) || defined(_M_ARM64)
        const char* arch = "arm64";
#else
        const char* arch = "unknown";
#endif
#if defined(__linux__)
        const char* os = "linux";
#elif defined(__APPLE__)
        const char* os = "macos";
#else
        const char* os = "windows";
#endif
        return {os, arch};
    }

    // The memory the client has free for jobs: its available memory above
    // the memory threshold, 10% of its total (ENGINE-005); or the test's.
    std::int64_t freeMemory() const {
        if (opts_.offer_memory) return static_cast<std::int64_t>(*opts_.offer_memory);
        auto [data, err] = os::ReadFile("/proc/meminfo");
        if (err) return 0;
        std::int64_t total = 0, avail = 0;
        std::string_view text = gopp::asStringView(data);
        auto field = [&](std::string_view key) -> std::int64_t {
            auto at = text.find(key);
            if (at == std::string_view::npos) return 0;
            at += key.size();
            while (at < text.size() && text[at] == ' ') ++at;
            std::int64_t v = 0;
            while (at < text.size() && text[at] >= '0' && text[at] <= '9') v = v * 10 + (text[at++] - '0');
            return v * 1024;
        };
        total = field("MemTotal:");
        avail = field("MemAvailable:");
        return std::max<std::int64_t>(0, avail - total / 10);
    }

    // The identity of the client's own toolchain that a toolchain request
    // names, as for a local build (DIST-001 rule 27); nothing if it has none.
    std::optional<ident::Digest> ownIdentity(const dist::RemoteToolchainRequest& q) {
        std::string which;
        if (q.kind == "go" || q.kind == "rust" || q.kind == "zig" || q.kind == "python" || q.kind == "perl" || q.kind == "java" || q.kind == "dotnet" || q.kind == "node") which = q.kind;
        else if (q.kind == "gcc" || q.kind == "clang" || q.kind == "msvc") which = "cxx";
        else return std::nullopt;
        auto c = config(q.configuration);
        auto* cp = std::get_if<const dsl::Config*>(&c);
        if (!cp) return std::nullopt;
        return executor_->OwnIdentity(**cp, which);
    }

    // The identity of the client's own clang-tidy of the gcc or clang
    // toolchain a toolchain request names, as for a local build (CXX-010
    // rules 9 and 12); nothing if it has none.
    std::optional<ident::Digest> ownClangTidy(const dist::RemoteToolchainRequest& q) {
        if (q.kind != "gcc" && q.kind != "clang") return std::nullopt;
        auto c = config(q.configuration);
        auto* cp = std::get_if<const dsl::Config*>(&c);
        if (!cp) return std::nullopt;
        return executor_->OwnClangTidy(**cp);
    }

    void startOffers() {
        if (mode_ == BuildMode::remote_only || executor_->HasJobserver() || !remote_) return;
        offeringStarted_ = true;
        offering_.Add(1);
        gopp::go([this, stop = offerStop_] {
            offerLoop(*stop);
            offering_.Done();
        });
    }

    void stopOffers() {
        if (!offeringStarted_) return;
        offerStop_->store(true);
        offering_.Wait();
        offeringStarted_ = false;
    }

    // Offers what the client has free under -j, the CPU limit and the
    // memory threshold, after its other jobs that execute commands and the
    // jobs assigned to it, whenever that changes (DIST-001 rule 26,
    // contracts/scheduler.proto ClientOffer).
    void offerLoop(const std::atomic<bool>& stop) {
        const auto [os, arch] = clientPlatform();
        const auto& requests = remote_->Requests();
        std::vector<std::optional<std::optional<ident::Digest>>> own(requests.size()), ownTidy(requests.size());
        std::vector<std::string> caps;
        if (machine_) {
            auto offered = OfferedCaps(*machine_);
            if (auto* c = std::get_if<std::vector<std::string>>(&offered)) caps = *c;
        }
        std::optional<std::tuple<std::uint64_t, std::int64_t, std::int64_t, std::vector<ident::Digest>, std::vector<ident::Digest>>> last;
        while (!stop.load()) {
            std::vector<ident::Digest> toolchains, tidies;
            for (std::size_t i = 0; i < requests.size() && !stop.load(); ++i) {
                if (requests[i].os != os || requests[i].arch != arch) continue;
                auto chosen = remote_->KnownToolchain(i);
                if (!chosen) continue;
                if (!own[i]) own[i] = ownIdentity(requests[i]);
                if (*own[i] && **own[i] == *chosen && std::find(toolchains.begin(), toolchains.end(), *chosen) == toolchains.end()) {
                    toolchains.push_back(*chosen);
                }
                // Its clang-tidy of that toolchain, if it has the chosen
                // identity (CXX-010 rule 12).
                auto tidy = *own[i] && **own[i] == *chosen ? remote_->KnownClangTidy(i) : std::nullopt;
                if (!tidy) continue;
                if (!ownTidy[i]) ownTidy[i] = ownClangTidy(requests[i]);
                if (*ownTidy[i] && **ownTidy[i] == *tidy && std::find(tidies.begin(), tidies.end(), *tidy) == tidies.end()) tidies.push_back(*tidy);
            }
            dist::RemoteLoad load = remote_->Load();
            const std::int64_t cpus = std::max<std::int64_t>(0, executor_->CpuLimit() - executor_->CpusHeldByOthers() - load.cpus);
            const std::int64_t memory = std::max<std::int64_t>(0, freeMemory() - load.memory);
            auto now = std::make_tuple(load.connection, cpus, memory, toolchains, tidies);
            if (!stop.load() && last != now) {
                dist::RemoteOffer o;
                o.os = os;
                o.arch = arch;
                o.free_cpus = static_cast<std::uint32_t>(cpus);
                o.free_memory = static_cast<std::uint64_t>(memory);
                o.toolchains = toolchains;
                o.clang_tidies = tidies;
                o.caps = caps;
                o.last_event_seq = load.last_event_seq;
                remote_->Offer(o);
                last = now;
            }
            for (int k = 0; k < 5 && !stop.load(); ++k) gopp::time::Sleep(gopp::time::Millisecond * 20);
        }
    }

    // The tree of an artifact in the local cache (DIST-003): of its files.
    std::optional<ident::Digest> localTree(const ident::Digest& fp) {
        const std::string hex = ident::Hex(fp);
        auto a = cache_->Read(hex, false);
        auto* art = std::get_if<cache::Artifact>(&a);
        if (!art) return std::nullopt;
        std::vector<dist::FileInput> files;
        for (const auto& f : art->files) {
            if (!f.IsFile()) continue;
            files.push_back(dist::FileInput{f.path, f.hash, f.size, f.executable});
        }
        auto t = dist::BuildTree(files, cache_->FilesDir(hex));
        if (auto* mt = std::get_if<dist::MerkleTree>(&t)) return mt->root;
        return std::nullopt;
    }

    // The CPUs a job took on this machine (ENGINE-005), held from the end
    // of its run (RunRequest::hold_cpus) until the build has recorded its
    // end, then given back: a failure stops the build before another job
    // can start on them (ENGINE-003 rule 8). Given back when it goes out
    // of scope at the latest.
    class HeldCpus {
    public:
        HeldCpus(Session& s, std::string job) : s_(s), job_(std::move(job)) {}
        HeldCpus(const HeldCpus&) = delete;
        HeldCpus& operator=(const HeldCpus&) = delete;
        ~HeldCpus() { GiveBack(); }
        // For RunRequest::hold_cpus.
        std::function<void(CpuGrant)> Hold() {
            return [this](CpuGrant g) {
                grant_ = std::move(g);
                held_ = true;
            };
        }
        void GiveBack() {
            if (!held_) return;
            held_ = false;
            const bool stopped = s_.build_.Stopped();
            grant_ = CpuGrant();
            if (s_.opts_.cpus_given_back) s_.opts_.cpus_given_back(job_, stopped);
        }

    private:
        Session& s_;
        std::string job_;
        CpuGrant grant_;
        bool held_ = false;
    };

    struct ClientRun {
        bool returned = false;  // back to ready: wait for the job again
        JobError error;
    };

    // A cluster job the scheduler assigned to the client (DIST-001 rules 25
    // to 30): staged and run as a job of a local build, on the client's
    // CPUs under -j and the CPU limit (ENGINE-005), fingerprinted with the
    // identities the scheduler chose, and published as a local build
    // publishes: to the shared cache with a token that may write, which the
    // scheduler waits for, or else only to the local cache.
    ClientRun runForCluster(JobContext& ctx, const std::string& id, const RunRequest& req, std::uint64_t job, std::uint32_t attempt) {
        RunRequest local = req;
        local.for_cluster = true;
        // Cancelled if the build stops before its command starts, and
        // stopped by a second interrupt while it runs (ENGINE-003 rules 10
        // and 14), as the scheduler would a worker's.
        std::shared_ptr<sandbox::Cancel> cancel = cancellable();
        local.cancel = cancel;
        local.abandon = [this, id] { return halted(id); };  // ENGINE-018
        // The parts of session artifacts it produces, placed as a local
        // job's (ENGINE-016 rule 2), and its outputs the after_failure jobs
        // of its task instance get should it fail (ENGINE-018 rule 5).
        std::vector<SessionPart> sessionParts;
        std::vector<std::string> keep;
        {
            std::lock_guard lock(mu_);
            sessionParts = sessionPartsLocked(id);
            if (instanceHasAfterFailureLocked(id)) keep = sessionOutputsLocked(id);
        }
        auto sessionPlaced = std::make_shared<bool>(false);
        if (!sessionParts.empty() || !keep.empty()) {
            local.session_out = [this, id, keep, sessionParts, sessionPlaced, name = req.name](const std::string& out) {
                *sessionPlaced = true;
                if (!sessionParts.empty()) placeSession(sessionParts, name, &out, nullptr);
                if (!keep.empty()) keepForAfterFailure(id, keep, out);
            };
        }
        LineHold heldLine(*this, req.name);  // ENGINE-006 rule 14
        HeldCpus cpus(*this, req.name);
        local.hold_cpus = cpus.Hold();
        const auto started = std::chrono::steady_clock::now();
        RunResult r = executor_->Run(local);
        cancellableDone(cancel);
        const auto ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
        if (r.cancelled || (r.error && cancel->Stopped())) {
            remote_->ClientReturned(job, attempt, std::format("{}: cancelled on the client: the build stopped", req.name));
            ctx.Cancel();
            return {};
        }
        if (r.error) {
            clusterFailed(req.name);  // ENGINE-018 rule 11
            remote_->ClientResult(job, attempt, false, ident::Digest{}, *r.error, ms, 0, false);
            // The failure stops the build before its CPUs are given back
            // (ENGINE-003 rule 8).
            ctx.Fail(*r.error);
            return {false, r.error};
        }
        givingBack(req.name, true);  // ENGINE-006 rule 14
        cpus.GiveBack();
        // After a failure: nothing is published or uploaded, and no job
        // reads its outputs (ENGINE-018 rule 5, CACHE-INV-002).
        if (req.after_failure) {
            remote_->ClientResult(job, attempt, true, r.fingerprint, {}, ms, 0, false);
            ctx.CancelDependents();
            return {false, std::nullopt};
        }
        if (!sessionParts.empty() && !*sessionPlaced && !r.hit) placeSession(sessionParts, req.name, nullptr, &r.fingerprint);
        recordFingerprint(id, r.fingerprint);  // a compile's is known only now (IDENT-002)
        remote_->ClientCommandSucceeded(job, attempt, r.fingerprint);
        const bool localOnly = !shared_->MayWrite();
        if (!localOnly) {
            // Uploaded as a worker uploads, a forced job's under its taint
            // (rule 30, ENGINE-007); one that can't be goes back to ready
            // (rule 29).
            shared_->Upload(req.name, r.fingerprint);
            if (auto e = shared_->WaitUploaded(r.fingerprint)) {
                remote_->ClientReturned(job, attempt,
                                        std::format("{}: its artifact can't be uploaded to the shared cache {}: {}", req.name, shared_->Url(), *e));
                givingBack(req.name, false);  // back to ready
                heldLine.Drop();
                return {true, std::nullopt};
            }
            // Held for the build, as a worker's (rule 21).
            sharedTree(r.fingerprint, req.name);
        } else {
            // Only in the local cache: the jobs that read it stay on the
            // client (rule 33).
            auto tree = localTree(r.fingerprint);
            std::lock_guard g(treesMu_);
            localOnly_[r.fingerprint] = tree.value_or(r.fingerprint);
        }
        remote_->ClientResult(job, attempt, true, r.fingerprint, {}, ms, 0, localOnly);
        JobError created = createJobs(id);  // ADR-0004
        heldLine.Print(!created);         // ENGINE-006 rule 14
        return {false, created};
    }

    // The tree of an artifact in the shared cache, held for the build and
    // downloaded into the local cache (DIST-001, DIST-003); nothing if the
    // shared cache doesn't hold it.
    std::optional<ident::Digest> sharedTree(const ident::Digest& fp, const std::string& job) {
        {
            std::lock_guard g(treesMu_);
            if (auto it = artifactTrees_.find(fp); it != artifactTrees_.end()) return it->second;
        }
        auto root = shared_->Hold(fp, job);
        if (root) {
            std::lock_guard g(treesMu_);
            artifactTrees_[fp] = *root;
        }
        return root;
    }

    static std::string secondsText(double s) { return TotalTimeText(std::chrono::duration<double>(s)); }

    // An executing job on the cluster (DIST-001): its description, sent as
    // soon as it is known, its input tree pushed meanwhile, and its result,
    // whose artifact is read from the shared cache. Its output is shown as
    // a local job's (ENGINE-006).
    JobError runRemote(JobContext& ctx, const std::string& id, RunRequest req) {
        RunRequest d = req;
        d.describe = true;
        d.lookup_only = true;
        RunResult r = executor_->Run(d);
        if (r.error) return r.error;
        std::string instance;
        dist::Description desc;
        {
            std::lock_guard lock(mu_);
            const Declared& x = declared_.at(id);
            instance = x.instance;
            // Outside the fingerprint, for the scheduler's failure policy
            // (ENGINE-018 rule 11).
            desc.keep_going = x.job->keep_going;
            desc.after_failure = x.job->after_failure;
            // A check job's failure fails nothing by itself (DSL-044 rule
            // 7): the scheduler goes on with the build's other jobs.
            desc.failure_fails_nothing = x.job->kind == cxx::CheckKind;
            // The build's choice goes with the job (SANDBOX-011 rule 6).
            desc.audit = audit_;
        }
        desc.name = req.name;
        desc.task_instance = instance;
        desc.configuration = req.config->name;
        std::tie(desc.os, desc.arch) = platformOf(*req.config);
        // A RUN step runs where its image's platform runs, natively or
        // emulated (DOCKER-004 rule 11).
        if (req.job && req.job->kind == "oci.run" && (req.job->fields.contains("stage_platform") || req.job->fields.contains("platform"))) {
            // Its stage's platform, which FROM --platform may set (DOCKER-006).
            const std::string p = req.job->fields.at(req.job->fields.contains("stage_platform") ? "stage_platform" : "platform").Plain();
            if (auto slash = p.find('/'); slash != std::string::npos) {
                desc.os = p.substr(0, slash);
                desc.arch = p.substr(slash + 1, p.find('/', slash + 1) == std::string::npos ? std::string::npos : p.find('/', slash + 1) - slash - 1);
            }
        }
        desc.is_compile = r.base.has_value();
        desc.fingerprint = r.base ? *r.base : r.fingerprint;
        desc.influences = *r.influences;
        // A job needs the build's Nix environment when its toolchain is a
        // Nix toolchain or something it uses is identified inside the
        // environment; the environment fits only the client's platform
        // (DIST-005).
        if (nix_ && (r.nix_toolchain || !desc.influences.store_hosts.empty())) {
            if (desc.os != nix_->os || desc.arch != nix_->arch) {
                return std::format("{}: the Nix environment can't be exported to {}/{}: it is built for this machine's {}/{}", req.name, desc.os,
                                   desc.arch, nix_->os, nix_->arch);
            }
            desc.nix_environment = nix_->identity;
            // Its toolchain is the environment's Nix toolchain, which the
            // scheduler didn't choose (JobDescription.nix_toolchain).
            desc.nix_toolchain = r.nix_toolchain;
        }
        // The identities the scheduler chose of the toolchains it uses, which
        // its worker must offer (JobDescription.toolchains, DIST-001).
        desc.toolchains = r.toolchains;
        desc.clang_tidy = r.clang_tidy;  // CXX-010 rule 12
        desc.credential_hosts = executor_->CredentialHosts(req);  // DOWNLOAD-003 rule 7
        desc.execution = dist::ExecutionOf(req);
        // Its host programs' dirs, as their definitions give them (DSL-015).
        for (auto& h : desc.execution.host_programs) {
            auto dirs = executor_->HostDirs(req.workspace, h.name, *req.config);
            if (auto* e = std::get_if<std::string>(&dirs)) return std::format("{}: {}", req.name, *e);
            h.dirs = std::get<std::vector<std::string>>(std::move(dirs));
        }
        // The producers its influences name by job id (IDENT-002, CMAKE-002).
        desc.producers = dist::ProducersNamed(req, desc.influences);

        // Its input tree: the workspace files it declares, at the paths its
        // influences name them by (DIST-003).
        std::unique_ptr<RelocatedRequest> rel = req.workspace.empty() ? nullptr : Relocate(req);
        const dsl::DeclaredJob& job = rel ? rel->job : *req.job;
        const RunRequest& rr = rel ? rel->req : req;
        const std::string base = req.workspace.empty() ? root_ : below(root_, req.workspace);
        std::set<std::string> paths;
        auto add = [&](const dsl::Value& v) {
            if (v.producer.empty() && !v.text.empty()) {
                auto [fi, err] = os::Stat(below(base, v.text));
                if (err || !fi->IsDir()) paths.insert(v.text);
            }
        };
        for (const auto& in : job.inputs) add(in);
        for (const auto& c : job.candidates) add(c);  // IDENT-002
        // A native rule.cmake or rule.meson job sees all of a workspace
        // srcdir, whose files are a depfile edge's candidate headers
        // (CMAKE-002, IDENT-002); the configure job declares them all. A
        // rule.ninja compile's are those of the tree its build file's
        // relative paths reach, which holds its build directory (NINJA-001
        // rule 9).
        if (cmake::native::IsNative(job.kind)) {
            auto sd = job.fields.find("tree");
            if (sd == job.fields.end()) sd = job.fields.find("srcdir");
            if (sd != job.fields.end() && sd->second.producer.empty()) {
                const std::string dir = filepath::Clean(below(base, sd->second.text)).str();
                // Its files, not through symbolic links; the walk ends at
                // the first error.
                filepath::WalkDir(dir, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
                    if (err) return filepath::SkipAll;
                    if (p == dir) return nullptr;
                    if (d->IsDir() && d->Name() == ".jolt") return filepath::SkipDir;
                    if (d->Type().IsRegular()) {
                        // As std::filesystem's relative: both resolved.
                        auto [cp, perr] = weaklyCanonical(std::string(p));
                        auto [cb, berr] = weaklyCanonical(base);
                        auto [rel, rerr] = filepath::Rel(cb, cp);
                        paths.insert(perr || berr || rerr ? std::string() : rel.str());
                    }
                    return nullptr;
                });
            }
        }
        for (const auto& [name, tf] : rr.tools) {
            for (const auto& f : tf.files) add(f);
        }
        auto tree = dist::InputTree(std::vector<std::string>(paths.begin(), paths.end()), base, executor_->Index());
        if (auto* e = std::get_if<std::string>(&tree)) return std::format("{}: its input tree: {}", req.name, *e);
        const dist::MerkleTree& mt = std::get<dist::MerkleTree>(tree);
        desc.execution.input_tree = mt.root;

        // The artifacts it reads, from the shared cache only (DIST-001):
        // each at deps/<fingerprint>, and where its files are staged by name
        // (CXX-001).
        bool clientOnly = false;
        // After a failure, the trees of what it gets of the producers that
        // didn't succeed (ENGINE-018 rules 5 and 11), pushed with its input
        // tree.
        std::vector<dist::MerkleTree> keptTrees;
        keptTrees.reserve(req.producers.size());
        for (const auto& [pid, pfp] : req.producers) {
            if (req.after_failure && req.after_failure->contains(pid)) {
                // A failed producer's outputs in session artifacts, which the
                // client kept, ran here or downloaded from the shared cache;
                // a cancelled one's, nothing (a tree of zeros). The worker
                // finds no artifact of its fingerprint and stages this tree
                // instead.
                ident::Digest tree{};
                if (const auto& from = req.after_failure->at(pid)) {
                    auto made = keptTree(*from);
                    if (auto* e = std::get_if<std::string>(&made)) return std::format("{}: {}", req.name, *e);
                    if (auto& t = std::get<std::optional<dist::MerkleTree>>(made)) {
                        tree = t->root;
                        keptTrees.push_back(std::move(*t));
                    }
                }
                std::set<std::string> at = {ident::Hex(pfp)};
                for (const auto& [key, where] : req.staged.Each()) {
                    if (!key.starts_with(pid + "\n")) continue;
                    std::string text = key.substr(pid.size() + 1);
                    if (where.ends_with("/" + text)) at.insert(where.substr(0, where.size() - text.size() - 1));
                }
                for (const auto& a : at) desc.execution.dependencies.push_back(dist::DependencyArtifact{pfp, tree, a, std::nullopt});
                continue;
            }
            std::string producer;
            bool localProducer;
            {
                std::lock_guard lock(mu_);
                const Declared& p = declared_.at(pid);
                producer = p.req.name;
                localProducer = instances_.at(p.instance).local;
            }
            // An artifact the client ran for the cluster and kept in its
            // local cache: the job runs only on the client (DIST-001 rule 33).
            std::optional<ident::Digest> kept;
            {
                std::lock_guard g(treesMu_);
                if (auto it = localOnly_.find(pfp); it != localOnly_.end()) kept = it->second;
            }
            if (kept) {
                clientOnly = true;
                std::set<std::string> at = {ident::Hex(pfp)};
                for (const auto& [key, where] : req.staged.Each()) {
                    if (!key.starts_with(pid + "\n")) continue;
                    std::string text = key.substr(pid.size() + 1);
                    if (where.ends_with("/" + text)) at.insert(where.substr(0, where.size() - text.size() - 1));
                }
                for (const auto& a : at) desc.execution.dependencies.push_back(dist::DependencyArtifact{pfp, *kept, a, std::nullopt});
                continue;
            }
            // A local job's artifact is uploaded before the job that reads
            // it is submitted, which waits for it (DIST-006).
            if (localProducer) {
                if (auto e = shared_->WaitUploaded(pfp)) {
                    return std::format("{}: the artifact {} of {} can't be uploaded to the shared cache {}: {}", req.name, ident::Hex(pfp), producer,
                                       shared_->Url(), *e);
                }
            }
            auto root = sharedTree(pfp, producer);
            if (!root) {
                return std::format("{}: the artifact of {} isn't in the shared cache {}, so no worker can stage it", req.name, producer,
                                   shared_->Url());
            }
            std::set<std::string> at = {ident::Hex(pfp)};
            for (const auto& [key, where] : req.staged.Each()) {
                if (!key.starts_with(pid + "\n")) continue;
                std::string text = key.substr(pid.size() + 1);
                if (where.ends_with("/" + text)) at.insert(where.substr(0, where.size() - text.size() - 1));
            }
            for (const auto& a : at) desc.execution.dependencies.push_back(dist::DependencyArtifact{pfp, *root, a, std::nullopt});
        }
        // The image it runs in and its digest (SANDBOX-008): the scheduler
        // places it by its execution platform only, and the worker unpacks
        // the image from the artifact it stages.
        if (req.root) {
            const ident::Digest pfp = req.producers.at(req.root->archive.producer);
            std::string imageJob;
            {
                std::lock_guard lock(mu_);
                imageJob = declared_.at(req.root->archive.producer).req.name;
            }
            std::optional<ident::Digest> tree;
            {
                std::lock_guard g(treesMu_);
                if (auto it = localOnly_.find(pfp); it != localOnly_.end()) tree = it->second;
            }
            if (tree) clientOnly = true;  // DIST-001 rule 33
            else tree = sharedTree(pfp, imageJob);
            if (!tree) return std::format("{}: the image of its root task \"{}\" isn't in the shared cache {}", req.name, req.root->task, shared_->Url());
            desc.root = dist::DependencyArtifact{pfp, *tree, ident::Hex(pfp), std::nullopt};
            desc.root_digest = desc.influences.root;
            desc.root_toolchain = r.root_toolchain;
        }

        // The parts of session artifacts it produces: the worker uploads
        // them once it ends (ENGINE-016 rule 5).
        std::vector<SessionPart> sessionParts, keepParts;
        {
            std::lock_guard lock(mu_);
            sessionParts = sessionPartsLocked(id);
            // And those the after_failure jobs of its task instance get
            // should it fail (ENGINE-018 rules 5 and 11).
            keepParts = keepPartsLocked(id);
        }
        {
            std::vector<SessionPart> all = sessionParts;
            all.insert(all.end(), keepParts.begin(), keepParts.end());
            desc.session_artifacts = remoteSessionParts(all);
        }
        auto wire = gopp::make_ptr<dist::pb::JobDescription>(dist::ToWire(desc));
        // From now on the scheduler decides whether it finishes when the
        // build stops (StopBuild, ENGINE-003 rules 10 and 14); before, the
        // stop cancelled it.
        if (!ctx.Commit()) return std::nullopt;
        // What it writes on its worker, in the output window as it arrives
        // (ENGINE-006 rules 16 and 29).
        // However this returns, the job is no more running (rule 30).
        struct Ended {
            Session* s;
            const std::string& name;
            ~Ended() { s->silent_.Ended(name); }
        } endedGuard{this, req.name};
        // Running from when it becomes running on its worker, if it
        // executes commands there (rule 30).
        std::function<void()> became = req.started;
        if (req.job && ExecutesCommands(req.job->kind)) {
            became = [this, name = req.name, started = req.started] {
                if (started) started();
                silent_.Started(name, std::chrono::steady_clock::now());
            };
        }
        std::uint64_t job_id = remote_->Submit(wire, false, became, clientOnly,
                                               [this, name = req.name](std::string_view data, bool, const std::string& workspaceDir) {
                                                   jobWrote(name, data, workspaceDir);
                                               },
                                               // Succeeded once its command has
                                               // succeeded on its worker
                                               // (ENGINE-006 rule 14).
                                               [this, name = req.name](bool yes) { givingBack(name, yes); });
        // Its inputs, pushed while the scheduler already knows it (DIST-001).
        dist::RemoteStore store(*shared_->client(), shared_->Build());
        std::vector<const dist::MerkleTree*> trees = {&mt};
        for (const auto& t : keptTrees) trees.push_back(&t);
        dist::PushResult pushed = dist::Push(trees, store);
        if (pushed.error) return std::format("{}: pushing its inputs to the workspace object store {}: {}", req.name, shared_->Url(), *pushed.error);
        emit(2, std::format("push {}: {} objects asked about, {} pushed ({} bytes)\n", req.name, pushed.queried, pushed.uploaded,
                            pushed.uploaded_bytes));
        remote_->InputsReady(job_id);

        // Run on a worker, or on the client when the scheduler assigns it
        // there (DIST-001 rule 25).
        dist::RemoteResult res;
        for (;;) {
            res = remote_->Wait(job_id);
            if (!res.client_attempt) break;
            ClientRun ran = runForCluster(ctx, id, req, job_id, res.client_attempt);
            if (!ran.returned) return ran.error;
        }
        // Each part on its stream (ENGINE-006 rules 7, 16 and 28).
        std::vector<sandbox::OutputPart> parts = res.output;
        for (auto& p : parts) p.data = inWorkspaceRoot(std::move(p.data), res.workspace_dir, root_);
        const std::string output = sandbox::JoinOutput(parts);
        // What it writes from now on isn't in the window (ENGINE-006 rule
        // 29): its line comes.
        jobEnded(req.name);
        // What it uploaded of session artifacts, whether it succeeded or
        // failed (ENGINE-016 rule 5).
        if (res.state != dist::pb::JobState::CANCELLED) downloadSession(id, req.name, instance, sessionParts);
        // Kept for the after_failure jobs of its task instance (ENGINE-018
        // rules 5 and 11).
        if (res.state == dist::pb::JobState::FAILED && !keepParts.empty()) keepFromShared(id, req.name, instance, keepParts);
        if (res.state == dist::pb::JobState::CANCELLED) {
            // One that became running, cancelled by a second interrupt,
            // says so, as a job on this machine does (ENGINE-003, ENGINE-006
            // rules 2 and 16).
            std::optional<std::chrono::steady_clock::time_point> since;
            {
                std::lock_guard lock(logMu_);
                if (auto it = started_.find(req.name); it != started_.end()) since = it->second;
            }
            if (since) {
                std::string text = std::format("cancelled {} ({})\n", req.name,
                                               secondsText(std::chrono::duration<double>(std::chrono::steady_clock::now() - *since).count()));
                emitJobLine(text, text);
            }
            ctx.Cancel();
            return std::nullopt;
        }
        // A check job that gave a result: what its compiler printed for a
        // source it rejects is no output of the job, as when it runs here
        // (DSL-044 rules 6 and 9); its log comes from its artifact, below.
        const bool checked = req.job && req.job->kind == cxx::CheckKind && res.state == dist::pb::JobState::SUCCEEDED;
        if (checked) parts.clear();
        if (req.log_file && !checked) {
            os::MkdirAll(filepath::Dir(*req.log_file), 0777);
            os::WriteFile(*req.log_file, output, 0666);
        }
        // An http.put or github.release job's line names what it published
        // (PUBLISH-001 rules 4 and 6), as the worker reported it
        // (JobFinished.detail); its output is the job's own.
        std::string published;
        if (res.state == dist::pb::JobState::SUCCEEDED && !res.detail.empty()) published = " " + res.detail;
        auto line = [&](const char* state) {
            // An after_failure job's says it ran after a failure (ENGINE-018 rule 5).
            const std::string took = secondsText(static_cast<double>(res.run_ms) / 1000) + (req.after_failure ? ", after a failure" : "");
            std::string text = std::format("{} {}{} ({})\n", state, req.name, published, took);
            // At the verbose level, with the time it was staging on the
            // worker (ENGINE-006).
            std::string verbose =
                std::format("{} {}{} ({}, staged in {})\n", state, req.name, published, took, secondsText(static_cast<double>(res.staging_ms) / 1000));
            emitJobLine(text, verbose, parts, std::string_view(state) == "succeeded");
        };
        if (res.state != dist::pb::JobState::SUCCEEDED) {
            // The scheduler applied the failure policy for it (ENGINE-018
            // rule 11).
            clusterFailed(req.name);
            if (!output.empty() || res.run_ms) line("failed");
            std::string err = res.error.empty() ? std::format("{}: failed on the cluster", req.name) : res.error;
            for (const auto& m : res.mismatch) err += std::format("\n  {}: {} on the client, {} on the worker", m.name, m.client, m.worker);
            return err;
        }
        // Its line comes once what it does after its command is done;
        // if that fails, its line says it failed (ENGINE-006 rule 14).
        auto ended = [&](JobError e) {
            line(e ? "failed" : "succeeded");
            return e;
        };
        // After a failure, its outputs went only into session artifacts,
        // placed above: nothing is published, and no job reads them
        // (ENGINE-018 rule 5, CACHE-INV-002).
        if (req.after_failure) {
            ended(std::nullopt);
            ctx.CancelDependents();
            return std::nullopt;
        }
        // An http.put or github.release job publishes nothing (PUBLISH-001
        // rule 2).
        if (req.job && oci::NeverCached(req.job->kind)) return ended(std::nullopt);
        recordFingerprint(id, res.fingerprint);  // a compile's is known only now (IDENT-002)
        // Held for the build, and read from the shared cache (DIST-001).
        if (!sharedTree(res.fingerprint, req.name)) {
            return ended(std::format("{}: its artifact {} can't be read from the shared cache {}", req.name, ident::Hex(res.fingerprint), shared_->Url()));
        }
        // A check job's log: the source, the command, the output and the
        // result, as its worker wrote them into its artifact (DSL-044 rule
        // 9).
        if (checked && req.log_file && (cache_->Contains(ident::Hex(res.fingerprint)) || shared_->Fetch(res.fingerprint, req.name, stopCtx_.first))) {
            std::string why;
            if (auto text = readOutput(res.fingerprint, cxx::CheckLogFile, why)) {
                os::MkdirAll(filepath::Dir(*req.log_file), 0777);
                os::WriteFile(*req.log_file, *text, 0666);
            }
        }
        return ended(createJobs(id));  // ADR-0004
    }

    // The shared cache of jolt.workspace's cache { url } (CACHE-002), with
    // the workspace's ca and the token of JOLT_TOKEN or the token file
    // (SEC-001). A ca or token file that can't be used makes it unreachable
    // for the build, with a warning, as a missing token does.
    void openSharedCache() {
        cache::SharedCacheOptions o;
        o.url = *settings_.cache_url;
        if (settings_.ca) {
            std::string ca = below(root_, *settings_.ca);
            if (auto pem = readFile(ca)) o.ca_pem = *pem;
            else o.problem = std::format("can't read the ca {}", ca);
        }
        sec::TokenSource src;
        if (opts_.token) {
            src.env = opts_.token->env;
            src.file = opts_.token->file;
        } else {
            src = sec::TokenSource::FromEnvironment();
        }
        auto token = sec::LoadToken(src);
        if (auto* e = std::get_if<sec::TokenError>(&token)) {
            if (!o.problem) o.problem = e->message;
        } else {
            o.token = std::get<std::optional<std::string>>(token);
        }
        o.local = cache_.get();
        o.print = [this](const std::string& text) { emit(0, text); };
        // Its downloads and uploads, as download <job> and upload <job>
        // (ENGINE-006 rule 23).
        o.work = [this](std::string kind, std::string job) -> std::function<void(bool, const std::string*, bool)> {
            auto w = work_->Start(std::move(kind), std::move(job));
            return [w](bool moved, const std::string* error, bool cancelled) mutable {
                if (moved) w->Did();
                if (error) w->Fail(*error);
                if (cancelled) w->Cancel();
                w.reset();
            };
        };
        if (opts_.shared_timeout) o.timeout = *opts_.shared_timeout;
        if (opts_.shared_retry) o.retry = *opts_.shared_retry;
        if (opts_.shared_renew) o.renew = *opts_.shared_renew;
        shared_ = cache::SharedCache::Open(std::move(o));
        shared_->debug = [this](const std::string& line) { emit(2, line + "\n"); };
        // Include records too (IDENT-002).
        cache::SharedCache* s = shared_.get();
        Executor::SharedIncludeRecords records;
        records.get = [s](const ident::Digest& base) {
            std::vector<Executor::SharedIncludeRecords::Record> out;
            for (auto& r : s->IncludeRecords(base)) out.emplace_back(r.id, std::move(r.headers));
            return out;
        };
        records.matched = [s](const ident::Digest& fp, const ident::Digest& base, const ident::Digest& id) { s->Matched(fp, base, id); };
        records.added = [s](const std::string& job, const ident::Digest& base, const std::vector<ident::ReadHeader>& headers) {
            s->UploadIncludeRecord(job, base, headers);
        };
        executor_->SetSharedIncludeRecords(std::move(records));
    }

    // The builtin rules (CXX-002, CXX-003) and the builtin presets
    // (DSL-032), registered before any of the workspace's.
    std::optional<std::string> registerBuiltinRules() {
        for (const auto& [name, text] : builtin::RuleFiles()) {
            dsl::ParseResult pr = dsl::Parse(dsl::SourceFile{name, text, dsl::FileKind::rules});
            if (pr.error) return pr.error->String();
            auto file = std::make_shared<const dsl::File>(std::move(*pr.file));
            if (auto e = registerRules(file, builtinScope)) return *e;
            auto presets = dsl::CollectPresets(file);
            if (auto* e = std::get_if<dsl::Error>(&presets)) return e->String();
            if (auto e = registerPresets(std::move(std::get<std::vector<dsl::PresetDef>>(presets)), builtinScope)) return *e;
        }
        return std::nullopt;
    }

    void setTaint() {
        if (!opts_.force) return;
        std::random_device rd;
        std::uniform_int_distribution<std::uint64_t> bits;
        taint_ = std::format("{:016x}{:016x}", bits(rd), bits(rd));  // 128 bits (ENGINE-007)
    }

    // early, once discovery may have started (discovering): its jobs end
    // first, as the session must outlive them, and the output they emitted,
    // held, is dropped, as it would never have been there.
    SessionResult abandon(bool discovering, int code, std::string err) {
        if (discovering) build_.Run();
        return early(code, std::move(err));
    }

    // An error in jolt.workspace or an included one, a remote include that
    // can't be loaded, or a *.rules file, found before the build starts:
    // exit code 2, or 1 for a *.rules file (DSL-011 rule 10, DSL-024
    // rule 3, ENGINE-017 rule 7).
    // Whether a failed job's error is one of a recipe, a *.rules or a
    // *.classes file: of a job that parses one, reads a rules directory,
    // expands a component, checks the overrides or evaluates a task's
    // recipe (ENGINE-001, DSL-001, DSL-010; ENGINE-017 rule 7).
    static bool IsRecipeJob(const JobInfo& j) {
        return j.kind == "parse" || j.kind == "discover" || j.kind == "component" || j.kind == "instantiate" ||
               (j.kind == "check" && j.name == "overrides");
    }

    SessionResult recipeError(std::string err, int code = 2) {
        SessionResult r = early(code, std::move(err));
        r.recipe_error = r.exit_code == code;
        return r;
    }

    SessionResult early(int code, std::string err) {
        SessionResult r;
        r.exit_code = code;
        r.errors.push_back(std::move(err));
        r.summary = summary(r, std::nullopt);  // no job has run yet
        // Interrupted before the build started, as a Ctrl-C that ends
        // nix-shell (ENGINE-003).
        if (interrupted() || (opts_.interrupts && opts_.interrupts->len() > 0)) r.exit_code = 130;
        return r;
    }

    void parsingStarted() {
        std::lock_guard lock(mu_);
        ++parsing_;
    }
    void parsingDone() {
        std::lock_guard lock(mu_);
        if (--parsing_ == 0) changed_.Broadcast();
    }
    // The walk's jobs not yet finished; the last completes the workspace
    // index (DIST-001, ADR-0019).
    void walkStarted() { walking_.fetch_add(1); }
    void walkDone() {
        if (walking_.fetch_sub(1) != 1) return;
        // Reported as the job index <workspace root>, at the default level
        // if it hashed a file (ENGINE-006 rule 23).
        auto w = work_->Start("index", indexName());
        if (executor_->CompleteIndex().hashed) w->Did();
    }
    // The workspace root as index's line names it: relative to the current
    // directory, or . when it is the current directory (ENGINE-006).
    std::string indexName() const {
        auto [rel, err] = filepath::Rel(opts_.cwd, root_);
        return err ? root_ : rel.str();
    }

    // ---- discovery and parsing (ENGINE-001, DSL-001)

    void addParse(JobContext& ctx, const std::string& rel) {
        parsingStarted();
        ctx.build().Add(JobSpec{"parse", rel, {}, [this, rel](JobContext& ctx) -> JobError {
            struct Done {
                Session* s;
                ~Done() { s->parsingDone(); }
            } done{this};
            if (opts_.before_parse) opts_.before_parse(rel);
            auto r = parsedRecipe(rel);
            if (auto* e = std::get_if<std::string>(&r)) return *e;
            auto file = std::make_shared<const dsl::File>(std::move(std::get<dsl::File>(r)));
            const std::string ws = wsOf(rel);
            if (file->kind == dsl::FileKind::rules) return registerRules(file, ws);
            if (file->kind == dsl::FileKind::classes) return registerClasses(file, ws);
            if (file->kind != dsl::FileKind::build) return std::nullopt;
            auto tasks = dsl::CollectTasks(file);
            if (auto* e = std::get_if<dsl::Error>(&tasks)) return e->String();
            if (auto e = registerTasks(std::move(std::get<std::vector<dsl::TaskDef>>(tasks)))) return e;
            auto presets = dsl::CollectPresets(file);
            if (auto* e = std::get_if<dsl::Error>(&presets)) return e->String();
            if (auto e = registerPresets(std::move(std::get<std::vector<dsl::PresetDef>>(presets)), ws)) return e;
            auto overrides = dsl::CollectOverrides(file);
            if (auto* e = std::get_if<dsl::Error>(&overrides)) return e->String();
            if (auto& os = std::get<std::vector<dsl::OverrideDef>>(overrides); !os.empty()) {
                if (!overrideCheck_.exchange(true)) addOverrideCheck(ctx);
                if (auto e = registerOverrides(std::move(os), ws)) return e;
            }
            // Its components' tasks, once the classes they use are parsed (DSL-010).
            auto components = dsl::CollectComponents(file);
            if (auto* e = std::get_if<dsl::Error>(&components)) return e->String();
            for (auto& c : std::get<std::vector<dsl::ComponentDef>>(components)) addExpansion(ctx, std::move(c));
            return std::nullopt;
        }, /*runs_after_stop=*/true, [this] { parsingDone(); }});
    }

    // Stamps out a component's tasks (DSL-010). Tasks may still be generated
    // while expansions are pending, so waitForTask waits for them too.
    void addExpansion(JobContext& ctx, dsl::ComponentDef c) {
        {
            std::lock_guard lock(mu_);
            ++expanding_;
        }
        std::string name = c.name;
        ctx.build().Add(JobSpec{"component", name, {}, [this, c = std::move(c)](JobContext&) -> JobError {
            struct Done {
                Session* s;
                ~Done() {
                    std::lock_guard lock(s->mu_);
                    if (--s->expanding_ == 0) s->changed_.Broadcast();
                }
            } done{this};
            auto tasks = dsl::ExpandComponent(c, [this, ws = wsOf(c.file)](const std::string& n) { return waitFor(classes_, ws, n); });
            if (auto* e = std::get_if<dsl::Error>(&tasks)) {
                // After the build stopped for another job's error, a class
                // may be missing only because its recipe was never found.
                std::lock_guard lock(mu_);
                if (stopped_) return std::nullopt;
                return e->String();
            }
            return registerTasks(std::move(std::get<std::vector<dsl::TaskDef>>(tasks)));
        }, /*runs_after_stop=*/true, [this] {
            std::lock_guard lock(mu_);
            if (--expanding_ == 0) changed_.Broadcast();
        }});
    }

    // Where a task is defined, for errors: a file and line, or the component
    // that generates it.
    // A file of a remote workspace is named by its path in the archive's
    // root and the remote include's url (DSL-024).
    std::string definedAt(const dsl::TaskDef& t) const {
        if (!t.origin.empty()) return t.origin;
        if (const Workspace* w = remoteOf(t.file)) {
            return std::format("{} line {} of {}", t.file.substr(w->remote_root.size() + 1), t.pos.line, w->url);
        }
        return std::format("{} line {}", t.file, t.pos.line);
    }

    // The remote workspace a file belongs to (DSL-024), or null.
    const Workspace* remoteOf(const std::string& file) const {
        for (const auto& w : workspaces_) {
            if (w.remote && w.dir == w.remote_root && file.starts_with(w.dir + "/")) return &w;
        }
        return nullptr;
    }

    JobError registerTasks(std::vector<dsl::TaskDef> tasks) {
        std::lock_guard lock(mu_);
        // Task names are unique across the workspace (DSL-004, DSL-010).
        auto twice = [this](const dsl::TaskDef& x, const dsl::TaskDef& y) {
            const auto& a = x.file < y.file || (x.file == y.file && x.pos.line < y.pos.line) ? x : y;
            const auto& b = &a == &x ? y : x;
            return std::format("{}:{}:{}: the task \"{}\" is defined twice: at {} and {}", b.file, b.pos.line, b.pos.col, b.name, definedAt(a),
                               definedAt(b));
        };
        for (auto& t : tasks) {
            // Under its include entry's namespace (DSL-030).
            const std::string ws = wsOf(t.file);
            t.local = t.name;
            if (const Workspace* w = workspaceAt(ws); w && !w->prefix.empty()) t.name = w->prefix + "." + t.name;
            // One that an include entry's tasks doesn't list is apart: it
            // clashes only with its own workspace's tasks (DSL-030).
            if (hiddenBy(ws, t.name, "")) {
                auto& scope = hidden_[ws];
                if (auto it = scope.find(t.name); it != scope.end()) return twice(it->second, t);
                scope.emplace(t.name, std::move(t));
                continue;
            }
            const bool remote = remoteOf(t.file) != nullptr;
            // Two tasks of remote includes are an error even once a task of
            // the workspace root replaced the first (DSL-024).
            if (remote) {
                if (auto it = remoteTasks_.find(t.name); it != remoteTasks_.end()) return twice(it->second, t);
                remoteTasks_.emplace(t.name, t);
            }
            auto it = tasks_.find(t.name);
            if (it == tasks_.end()) {
                tasks_.emplace(t.name, std::move(t));
                continue;
            }
            // A task of the workspace root or a directory include of it
            // replaces a remote include's, with a note naming both (DSL-024).
            switch (ResolveTaskClash(remoteOf(it->second.file) != nullptr, remote)) {
            case TaskClash::error: return twice(it->second, t);
            case TaskClash::keep_first: notes_.push_back(replaced(it->second, t)); break;
            case TaskClash::use_second:
                notes_.push_back(replaced(t, it->second));
                it->second = std::move(t);
                break;
            }
        }
        changed_.Broadcast();
        return std::nullopt;
    }

    // The note that a task replaces a remote include's (DSL-024).
    std::string replaced(const dsl::TaskDef& local, const dsl::TaskDef& remote) const {
        return std::format("note: the task \"{}\" at {} replaces the task \"{}\" of a remote include at {}", local.name, definedAt(local), remote.name,
                           definedAt(remote));
    }

    // Preset names are unique across the workspace (DSL-020), each
    // workspace's presets its own (DSL-022).
    // A workspace preset can't take a builtin preset's name, nor start
    // with a builtin family (DSL-032 rule 2); the builtin rules and presets
    // are registered first.
    JobError registerPresets(std::vector<dsl::PresetDef> presets, const std::string& ws) {
        std::lock_guard lock(mu_);
        auto& scope = presets_[ws];
        for (auto& p : presets) {
            if (ws != builtinScope) {
                if (auto b = presets_.find(builtinScope); b != presets_.end()) {
                    if (auto it = b->second.find(p.name); it != b->second.end()) {
                        return std::format("{}:{}:{}: the preset preset.{} has the name of the builtin preset preset.{} that Jolt ships ({} line {}); "
                                           "a workspace preset takes another name",
                                           p.file, p.pos.line, p.pos.col, p.name, p.name, it->second.file, it->second.pos.line);
                    }
                }
                if (auto dot = p.name.find('.'); dot != std::string::npos) {
                    const std::string family = p.name.substr(0, dot);
                    auto builtins = rules_.find(builtinScope);
                    if (isListedBuiltinFamily(family) ||
                        (builtins != rules_.end() &&
                         std::any_of(builtins->second.begin(), builtins->second.end(), [&](const auto& r) { return r.second.family == family; }))) {
                        return std::format("{}:{}:{}: the preset preset.{} starts with the family {} of Jolt's builtin rules and presets; a "
                                           "workspace preset's name doesn't start with a builtin family",
                                           p.file, p.pos.line, p.pos.col, p.name, family);
                    }
                }
            }
            if (auto it = scope.find(p.name); it != scope.end()) {
                const auto& a = it->second.file < p.file || (it->second.file == p.file && it->second.pos.line < p.pos.line) ? it->second : p;
                const auto& b = &a == &it->second ? p : it->second;
                return std::format("{}:{}:{}: the preset \"{}\" is defined twice: at {} line {} and {} line {}", b.file, b.pos.line, b.pos.col, p.name,
                                   a.file, a.pos.line, b.file, b.pos.line);
            }
            scope.emplace(p.name, std::move(p));
        }
        changed_.Broadcast();
        return std::nullopt;
    }

    // A workspace has at most one override of a task (DSL-028).
    JobError registerOverrides(std::vector<dsl::OverrideDef> overrides, const std::string& ws) {
        std::lock_guard lock(mu_);
        auto& scope = overrides_[ws];
        for (auto& o : overrides) {
            if (auto it = scope.find(o.task); it != scope.end()) {
                const auto& a = it->second.file < o.file || (it->second.file == o.file && it->second.pos.line < o.pos.line) ? it->second : o;
                const auto& b = &a == &it->second ? o : it->second;
                return std::format("{}:{}:{}: the task \"{}\" is overridden twice in one workspace: at {} line {} and {} line {}; a workspace has one "
                                   "override of a task",
                                   b.file, b.pos.line, b.pos.col, o.task, a.file, a.pos.line, b.file, b.pos.line);
            }
            scope.emplace(o.task, std::move(o));
        }
        changed_.Broadcast();
        return std::nullopt;
    }

    // The jolt.workspace of the workspace in directory ws, for messages.
    static std::string workspaceFile(const std::string& ws) { return ws.empty() ? std::string("jolt.workspace") : ws + "/jolt.workspace"; }

    // Whether the workspace ws includes the workspace in, directly or
    // through other included workspaces (DSL-022).
    bool includes(const std::string& ws, const std::string& in) const {
        for (auto it = includer_.find(in); it != includer_.end(); it = includer_.find(it->second)) {
            if (it->second == ws) return true;
        }
        return false;
    }

    // The task amended by the overrides of the workspaces that include its
    // workspace, nearest first, the workspace root's last (DSL-028). With
    // mu_ held, once every recipe is parsed.
    dsl::TaskDef amended(const dsl::TaskDef& def) {
        dsl::TaskDef out = def;
        if (overrides_.empty()) return out;
        for (auto it = includer_.find(wsOf(def.file)); it != includer_.end(); it = includer_.find(it->second)) {
            const std::string& ws = it->second;
            const dsl::OverrideDef* o = nullptr;
            if (auto s = overrides_.find(ws); s != overrides_.end()) {
                if (auto t = s->second.find(nameIn(def.name, ws)); t != s->second.end()) o = &t->second;  // DSL-030
            }
            if (!o) continue;
            dsl::Amend(out, *o, [this, ws](const std::string& n) { return waitFor(presets_, ws, n); });
        }
        return out;
    }

    // Checks every override once every recipe is parsed (DSL-028): its task
    // exists, and is a task of a workspace its workspace includes. The first
    // error in the order of the overrides' files and lines. Added with the
    // first override found.
    void addOverrideCheck(JobContext& ctx) {
        ctx.build().Add(JobSpec{"check", "overrides", {}, [this](JobContext&) -> JobError {
            std::lock_guard lock(mu_);
            while (parsing_ > 0 || expanding_ > 0) changed_.Wait();
            std::vector<const dsl::OverrideDef*> all;
            for (const auto& [ws, scope] : overrides_) {
                for (const auto& [name, o] : scope) all.push_back(&o);
            }
            std::sort(all.begin(), all.end(), [](const dsl::OverrideDef* a, const dsl::OverrideDef* b) {
                return std::tie(a->file, a->pos.line, a->pos.col) < std::tie(b->file, b->pos.line, b->pos.col);
            });
            for (const dsl::OverrideDef* o : all) {
                const std::string ws = wsOf(o->file);
                auto at = [&](const std::string& msg) { return std::format("{}:{}:{}: {}", o->file, o->pos.line, o->pos.col, msg); };
                // Named as its workspace names it (DSL-030).
                const Workspace* ow = workspaceAt(ws);
                const std::string full = ow && !ow->prefix.empty() ? ow->prefix + "." + o->task : o->task;
                const dsl::TaskDef* t = nullptr;
                if (auto it = tasks_.find(full); it != tasks_.end()) t = &it->second;
                for (const auto& [hws, scope] : hidden_) {
                    if (auto it = scope.find(full); !t && it != scope.end() && (hws == ws || includes(ws, hws))) t = &it->second;
                }
                if (!t) return at(std::format("there is no task named \"{}\" to override", o->task));
                const std::string tws = wsOf(t->file);
                if (tws == ws) {
                    return at(std::format("the task \"{}\" at {} is a task of this override's own workspace: change the task itself; override amends "
                                          "a task of an included workspace",
                                          o->task, definedAt(*t)));
                }
                if (!includes(ws, tws)) {
                    return at(std::format("the task \"{}\" at {} is a task of the workspace of {}, which this override's workspace ({}) doesn't "
                                          "include; a workspace overrides tasks of the workspaces it includes",
                                          o->task, definedAt(*t), workspaceFile(tws), workspaceFile(ws)));
                }
            }
            return std::nullopt;
        }});
    }

    // Registers the classes of a *.classes file of the workspace ws's rules
    // directory (DSL-010, DSL-022).
    JobError registerClasses(std::shared_ptr<const dsl::File> file, const std::string& ws) {
        auto cs = dsl::CollectClasses(file);
        if (auto* e = std::get_if<dsl::Error>(&cs)) return e->String();
        std::lock_guard lock(mu_);
        for (auto& c : std::get<std::vector<dsl::ClassDef>>(cs)) {
            if (const auto* other = findIn(classes_, ws, c.name)) {
                return std::format("{}:{}:{}: the class \"{}\" is defined twice: at {} line {} and {} line {}", c.file, c.pos.line, c.pos.col,
                                   c.name, other->file, other->pos.line, c.file, c.pos.line);
            }
            classes_[ws].emplace(c.name, std::move(c));
        }
        changed_.Broadcast();
        return std::nullopt;
    }

    // The workspace a file belongs to (DSL-022): the directory of the
    // workspace whose root or rules directory holds it most closely, "" for
    // the workspace root. A workspace has any number of rules directories
    // (DSL-011).
    std::string wsOf(const std::string& file) const {
        std::string best;
        std::size_t len = 0;
        for (const auto& w : workspaces_) {
            std::vector<const std::string*> dirs{&w.dir};
            for (const auto& r : w.settings.rules) dirs.push_back(&r.dir);
            for (const std::string* dir : dirs) {
                if (dir->empty() || dir->size() < len) continue;
                if (file.starts_with(*dir + "/")) {
                    best = w.dir;
                    len = dir->size();
                }
            }
        }
        return best;
    }

    // Checks that each rules directory of a jolt.workspace exists and is a
    // directory; an error names it and its entry's file and line (DSL-011).
    std::optional<std::string> checkRulesDirs(const dsl::File& wsFile, const dsl::WorkspaceSettings& settings) const {
        for (const auto& r : settings.rules) {
            auto [info, err] = os::Stat(below(root_, r.dir));
            if (err) return dsl::Error{wsFile.path, r.pos, std::format("the rules directory \"{}\" doesn't exist", r.written)}.String();
            if (!info->IsDir()) return dsl::Error{wsFile.path, r.pos, std::format("the rules directory \"{}\" isn't a directory", r.written)}.String();
        }
        return std::nullopt;
    }

    // An error of loadIncludes, with its exit code: 2 for an error in a
    // jolt.workspace (DSL-011 rule 10) or a remote include that can't be
    // loaded (DSL-024 rule 3), 1 for one of a *.rules file, the local cache
    // or the file system.
    struct IncludeError {
        int code;
        std::string error;
        // An error of an include entry, an included jolt.workspace or its
        // *.rules files, or a remote include that can't be fetched or
        // unpacked or holds no jolt.workspace; not one of the local cache
        // or the file system (ENGINE-017 rule 7).
        bool recipe = true;
    };

    // Checks the include entries of the workspace root's jolt.workspace and
    // of every workspace it includes, at any depth, and reads their
    // jolt.workspace files (DSL-022).
    std::optional<IncludeError> loadIncludes() {
        const std::string canonRoot = weaklyCanonical(root_).first;
        struct Entry {
            std::string file;
            dsl::Pos pos;
        };
        std::map<std::string, Entry> included;  // by directory, relative to the root
        for (std::size_t w = 0; w < workspaces_.size(); ++w) {
            const std::string wdir = workspaces_[w].dir;
            const std::string wfile = wdir.empty() ? std::string("jolt.workspace") : wdir + "/jolt.workspace";
            const std::vector<dsl::IncludeEntry> entries = workspaces_[w].settings.include;
            const std::vector<std::string> exclude = workspaces_[w].settings.exclude;
            const std::string wroot = wdir.empty() ? canonRoot : below(canonRoot, wdir);
            const Workspace parent = workspaces_[w];
            for (const auto& inc : entries) {
                auto fail = [&](const std::string& msg) { return IncludeError{2, std::format("{}:{}:{}: {}", wfile, inc.pos.line, inc.pos.col, msg)}; };
                // Its namespace, a usage error before anything is fetched
                // (DSL-030).
                if (auto e = dsl::CheckNamespace(wfile, inc)) return IncludeError{2, e->String()};
                // Its tasks' namespace, composed with its includer's.
                auto named = [&](Workspace w) {
                    w.prefix = parent.prefix;
                    if (inc.has_namespace) w.prefix = w.prefix.empty() ? inc.namespace_ : w.prefix + "." + inc.namespace_;
                    w.listed = inc.tasks;
                    w.entry_file = wfile;
                    w.entry_pos = inc.pos;
                    return w;
                };
                if (inc.IsRemote()) {
                    // A remote include (DSL-024): its archive fetched or
                    // taken from the local cache, unpacked into
                    // .jolt/remote/<sha256>.
                    const std::string rel = ".jolt/remote/" + inc.sha256;
                    if (auto it = included.find(rel); it != included.end()) {
                        return fail(std::format("the remote include {} is included twice: here and at {} line {}", inc.url, it->second.file,
                                                it->second.pos.line));
                    }
                    included.emplace(rel, Entry{wfile, inc.pos});
                    auto ready = remoteInclude(inc);
                    if (auto* e = std::get_if<IncludeError>(&ready)) return IncludeError{e->code, fail(e->error).error, e->recipe};
                    if (!std::get<bool>(ready)) continue;  // jolt lsp, before any build fetched it (IDE-001)
                    auto loaded = includedSettings(rel);
                    if (auto* e = std::get_if<IncludeError>(&loaded)) return *e;
                    workspaces_.push_back(named(Workspace::Of(rel, std::get<dsl::WorkspaceSettings>(loaded), true, inc.url, rel)));
                    includer_[rel] = wdir;  // DSL-028
                    continue;
                }
                // Where it is, after symbolic links are resolved.
                auto [dir, cerr] = weaklyCanonical(below(wroot, inc.dir));
                if (cerr) return fail(std::format("can't read the included directory \"{}\": {}", inc.dir, errText(cerr)));
                auto [inWRel, inWErr] = filepath::Rel(wroot, dir);
                std::string inW = inWErr ? std::string() : inWRel.str();
                if (inW.empty() || inW == ".." || inW.starts_with("../")) {
                    return fail(std::format("the included directory \"{}\" is outside the workspace root {}", inc.dir,
                                            wdir.empty() ? std::string(".") : wdir));
                }
                if (inW == ".") return fail(std::format("the included directory \"{}\" is the workspace's own root", inc.dir));
                auto [dirInfo, serr] = os::Stat(dir);
                if (serr) return fail(std::format("the included directory \"{}\" doesn't exist", inc.dir));
                if (!dirInfo->IsDir()) return fail(std::format("the included \"{}\" isn't a directory", inc.dir));
                auto [relRel, relErr] = filepath::Rel(canonRoot, dir);
                std::string rel = relErr ? std::string() : relRel.str();
                // As written, too: the exclude list names directories as
                // the walk sees them, not where symbolic links lead.
                std::string written = filepath::Clean(wdir.empty() ? inc.dir : below(wdir, inc.dir)).str();
                while (written.ends_with("/")) written.pop_back();
                for (const auto& x : exclude) {
                    for (const std::string* d : {&rel, &written}) {
                        if (*d == x || d->starts_with(x + "/")) {
                            return fail(std::format("the included directory \"{}\" is excluded by the workspace's exclude list (\"{}\")", inc.dir,
                                                    x));
                        }
                    }
                }
                if (auto [wsInfo, werr] = os::Stat(filepath::Join(dir, "jolt.workspace")); werr || !wsInfo->Mode().IsRegular()) {
                    return fail(std::format("the included directory \"{}\" holds no jolt.workspace", inc.dir));
                }
                if (auto it = included.find(rel); it != included.end()) {
                    return fail(std::format("the workspace \"{}\" is included twice: here and at {} line {}", rel, it->second.file,
                                            it->second.pos.line));
                }
                included.emplace(rel, Entry{wfile, inc.pos});
                auto loaded = includedSettings(rel);
                if (auto* e = std::get_if<IncludeError>(&loaded)) return *e;
                // A directory of a remote workspace is remote too (DSL-024).
                workspaces_.push_back(named(Workspace::Of(rel, std::get<dsl::WorkspaceSettings>(loaded), parent.remote, parent.url, parent.remote_root)));
                includer_[rel] = wdir;  // DSL-028
            }
        }
        return std::nullopt;
    }

    // An included workspace's jolt.workspace, parsed and checked like any
    // (DSL-011, DSL-005); of its settings, only include, exclude and rules
    // are used, relative to its root (DSL-022).
    std::variant<dsl::WorkspaceSettings, IncludeError> includedSettings(const std::string& rel) {
        auto f = parsedRecipe(rel + "/jolt.workspace");
        if (auto* e = std::get_if<std::string>(&f)) return IncludeError{2, *e};
        auto settings = dsl::LoadWorkspaceSettings(std::get<dsl::File>(f));
        if (auto* e = std::get_if<dsl::Error>(&settings)) return IncludeError{2, e->String()};
        if (auto e = checkRulesDirs(std::get<dsl::File>(f), std::get<dsl::WorkspaceSettings>(settings))) return IncludeError{2, *e};
        // Its configurations name its own toolchains (DSL-023).
        auto toolchains = loadToolchains(std::get<dsl::WorkspaceSettings>(settings));
        if (auto* e = std::get_if<std::string>(&toolchains)) return IncludeError{1, *e};
        auto configs = dsl::LoadConfigs(std::get<dsl::File>(f), std::get<dsl::Toolchains>(toolchains));
        if (auto* e = std::get_if<dsl::Error>(&configs)) return IncludeError{2, e->String()};
        // Its host_toolchain is checked, and not used (DSL-022).
        const auto& s = std::get<dsl::WorkspaceSettings>(settings);
        auto hostTc = dsl::HostToolchain(s.host_toolchain, s.host_toolchain_pos, std::get<dsl::File>(f).path, std::get<dsl::Toolchains>(toolchains));
        if (auto* e = std::get_if<dsl::Error>(&hostTc)) return IncludeError{2, e->String()};
        return std::get<dsl::WorkspaceSettings>(settings);
    }

    // Opens the local cache (CACHE-001), once.
    std::optional<std::string> openCache() {
        if (cache_) return std::nullopt;
        auto lc = cache::LocalCache::Open(opts_.cache_dir.empty() ? cache::DefaultDirectory() : opts_.cache_dir);
        if (auto* e = std::get_if<std::string>(&lc)) return *e;
        cache_ = std::move(std::get<std::unique_ptr<cache::LocalCache>>(lc));
        return std::nullopt;
    }

    // Makes a remote include's root .jolt/remote/<sha256> (DSL-024): its
    // archive from the local cache, which keeps it under a key made of its
    // sha256, or else fetched over HTTPS as DOWNLOAD-001 fetches a file and
    // checked against sha256; unpacked with DOWNLOAD-001's checks, without
    // its one top-level directory if every entry lies below it; with a
    // jolt.workspace at its root. The archive is kept in the local cache
    // only once all of that holds. Once there, the unpacked root is used
    // as it is and nothing is fetched. False if it isn't there and can't be
    // made: for jolt lsp, which doesn't touch the cache (IDE-001). An error
    // names the url. One of fetching, the hash, the unpack checks or the
    // missing jolt.workspace is found before the build starts, with exit
    // code 2 (DSL-024 rule 3, ENGINE-003 rule 13); one of the local cache
    // or of the file system has exit code 1.
    std::variant<bool, IncludeError> remoteInclude(const dsl::IncludeEntry& inc) {
        const std::string remote = filepath::Join(root_, ".jolt", "remote").str();
        const std::string dest = filepath::Join(remote, inc.sha256).str();
        if (auto [fi, err] = os::Stat(dest); !err && fi->IsDir()) return true;
        if (check_) return false;
        if (auto e = openCache()) return IncludeError{1, *e, false};
        download::Job j;
        j.method = "GET";
        j.url = inc.url;
        j.redirect = "follow";
        j.sha256 = inc.sha256;
        j.filename = dsl::RemoteIncludeFilename(inc.url);
        std::random_device rd;
        const std::string work = filepath::Join(remote, std::format(".tmp-{}-{:08x}{:08x}", inc.sha256, rd(), rd())).str();
        struct Cleanup {
            std::string p;
            ~Cleanup() { os::RemoveAll(p); }
        } cleanup{work};
        os::RemoveAll(work);
        if (auto err = os::MkdirAll(filepath::Join(work, "archive"), 0777)) {
            return IncludeError{1, std::format("the remote include {}: can't create {}: {}", inc.url, work, errText(err)), false};
        }
        const std::string file = below(filepath::Join(work, "archive").str(), j.filename);
        const std::string key = ident::Hex(ident::HashBytes("jolt remote include archive\n" + inc.sha256));
        bool cached = cache_->Has(key) && !cache_->ExtractFile(key, j.filename, file);
        if (!cached) {
            if (auto e = download::Fetch(j, file, opts_.http)) return IncludeError{2, std::format("the remote include can't be fetched: {}", *e)};
        }
        // Its root: the one top-level directory that holds every entry,
        // dropped as DOWNLOAD-001's strip drops it, or else the archive's.
        auto entries = download::Entries(j, file);
        if (auto* e = std::get_if<std::string>(&entries)) return IncludeError{2, std::format("the remote include {}: {}", inc.url, *e)};
        if (download::TopDirectory(std::get<std::vector<download::Entry>>(entries))) j.strip = 1;
        const std::string tree = filepath::Join(work, "tree").str();
        if (auto e = download::Unpack(j, file, tree)) return IncludeError{2, std::format("the remote include {}: {}", inc.url, *e)};
        if (auto [fi, err] = os::Lstat(filepath::Join(tree, "jolt.workspace")); err || !fi->Mode().IsRegular()) {
            return IncludeError{2, std::format("the remote include {} holds no jolt.workspace at its root", inc.url)};
        }
        if (!cached) {
            if (auto e = cache_->Store(key, filepath::Join(work, "archive").str(), {j.filename}, "")) {
                return IncludeError{1, std::format("the remote include {}: can't keep its archive in the local cache: {}", inc.url, *e), false};
            }
        }
        // Another build of this checkout may have placed it first.
        if (auto err = os::Rename(tree, dest)) {
            if (auto [fi, serr] = os::Stat(dest); serr || !fi->IsDir()) {
                return IncludeError{1, std::format("the remote include {}: can't place it in {}: {}", inc.url, dest, errText(err)), false};
            }
        }
        return true;
    }

    // The toolchains a workspace's configurations can name: the builtin ones
    // and the definitions of the *.rules files of its rules directories
    // (DSL-023, DSL-011), read before the build starts, since
    // configurations need them. Discovery parses these files again for
    // their rules.
    std::variant<dsl::Toolchains, std::string> loadToolchains(const dsl::WorkspaceSettings& settings) {
        if (settings.rules.empty()) return dsl::BuiltinToolchains();
        std::set<std::string> files;
        for (const auto& r : settings.rules) {
            files::RecordDir(below(root_, r.dir));  // a rules directory jolt monitor watches (ENGINE-017)
            auto [entries, rerr] = os::ReadDir(below(root_, r.dir));
            for (const auto& e : entries) {
                std::string name = e->Name().str();
                if (name.ends_with(".rules") && e->Type().IsRegular()) files.insert(below(r.dir, name));
            }
            // Rules files only an editor has, not yet saved (IDE-001).
            for (const auto& [rel, text] : opts_.sources) {
                if (rel.ends_with(".rules") && directlyIn(rel, r.dir)) files.insert(rel);
            }
        }
        std::vector<dsl::ToolchainDef> defs;
        for (const auto& rel : files) {
            auto f = parsedRecipe(rel);
            if (auto* e = std::get_if<std::string>(&f)) return *e;
            auto rf = dsl::CollectRules(std::make_shared<const dsl::File>(std::move(std::get<dsl::File>(f))));
            if (auto* e = std::get_if<dsl::Error>(&rf)) return e->String();
            for (auto& d : std::get<dsl::RuleFile>(rf).toolchains) defs.push_back(std::move(d));
        }
        auto resolved = dsl::ResolveToolchains(defs);
        if (auto* e = std::get_if<dsl::Error>(&resolved)) return e->String();
        return std::get<dsl::Toolchains>(resolved);
    }

    void startDiscovery() {
        // Jobs start as they are added: until every discovery job below is,
        // the recipes count as being parsed, so that a component can't miss
        // a class in the rules directory because its job wasn't added yet
        // (DSL-010).
        parsingStarted();
        struct Done {
            Session* s;
            ~Done() { s->parsingDone(); }
        } done{this};
        // The workspace index shares the walk (DIST-001, ADR-0019): a build
        // and jolt inspect, which compute fingerprints, index the workspace
        // as it is walked; the last walk job to finish completes the index,
        // before any lookup reads it.
        const bool indexing = executor_ && !list_ && !check_ && opts_.run_jobs;
        if (indexing) {
            ident::WorkspaceIndex& index = executor_->Index();
            if (opts_.verbosity >= 2) index.SetHashed([this](const std::string& path) { jobEmit(2, std::format("index: hashed {}\n", path)); });
            // Its summary, as the executor's debug lines, from the walk's last job.
            index.SetDebug([this](const std::string& line) { jobEmit(2, line + "\n"); });
            index.ExpectWalk();
            walkStarted();
        }
        // The workspace root's tree and each included workspace's, each
        // with its own exclude list (ENGINE-001, DSL-022).
        for (const auto& w : workspaces_) {
            DiscoverOptions o;
            o.root = root_;
            o.start = w.dir;
            o.exclude = std::set<std::string>(w.settings.exclude.begin(), w.settings.exclude.end());
            // Never watched by jolt monitor (ENGINE-017 rule 2).
            for (const auto& x : o.exclude) files::RecordExcluded(below(root_, x));
            o.on_recipe = [this](JobContext& ctx, const std::string& rel) { addParse(ctx, rel); };
            o.before_listing = opts_.before_discover;
            if (indexing) {
                ident::WorkspaceIndex* index = &executor_->Index();
                o.on_listing = [index](std::optional<ident::IndexEntry> dir, std::vector<ident::IndexEntry> entries) {
                    index->AddListing(std::move(dir), std::move(entries));
                };
                o.on_unlisted = [index](const std::string& dir) { index->AddUnlisted(dir); };
                o.on_error = [index] { index->WalkFailed(); };
                o.job_added = [this] {
                    parsingStarted();
                    walkStarted();
                };
                o.job_done = [this] {
                    parsingDone();
                    walkDone();
                };
            } else {
                o.job_added = [this] { parsingStarted(); };
                o.job_done = [this] { parsingDone(); };
            }
            AddDiscovery(build_, std::move(o));
        }
        if (indexing) walkDone();
        // Recipes only an editor has, not yet saved (IDE-001).
        for (const auto& [rel, text] : opts_.sources) {
            if (dsl::KindOf(rel) == dsl::FileKind::workspace || !os::Stat(below(root_, rel)).second) continue;
            parsingStarted();
            build_.Add(JobSpec{"discover", rel, {}, [this, rel](JobContext& ctx) -> JobError {
                addParse(ctx, rel);
                parsingDone();
                return std::nullopt;
            }, /*runs_after_stop=*/true, [this] { parsingDone(); }});
        }
        // Each rules directory of each workspace (DSL-011, DSL-022).
        for (const auto& w : workspaces_) {
            for (const auto& r : w.settings.rules) {
                std::string rules = r.dir;
                parsingStarted();
                build_.Add(JobSpec{"discover", rules.empty() ? std::string(".") : rules, {}, [this, rules](JobContext& ctx) -> JobError {
                    struct Done {
                        Session* s;
                        ~Done() { s->parsingDone(); }
                    } done{this};
                    files::RecordDir(below(root_, rules));  // a rules directory jolt monitor watches (ENGINE-017)
                    auto [entries, err] = os::ReadDir(below(root_, rules));
                    for (const auto& e : entries) {
                        std::string name = e->Name().str();
                        if (!e->Type().IsRegular()) continue;
                        if (name.ends_with(".rules") || name.ends_with(".classes")) addParse(ctx, below(rules, name));
                    }
                    if (err) return std::format("{}: can't read the rules directory: {}", rules.empty() ? std::string(".") : rules, errText(err));
                    return std::nullopt;
                }, /*runs_after_stop=*/true, [this] { parsingDone(); }});
            }
        }
    }

    // Registers the rules, system libraries and host programs of a *.rules
    // file of the workspace ws's rules directory, or a builtin one
    // (DSL-008, DSL-015, DSL-018, DSL-022).
    JobError registerRules(std::shared_ptr<const dsl::File> file, const std::string& ws) {
        auto rf = dsl::CollectRules(file);
        if (auto* e = std::get_if<dsl::Error>(&rf)) return e->String();
        std::lock_guard lock(mu_);
        for (auto& r : std::get<dsl::RuleFile>(rf).rules) {
            if (const auto* other = findIn(rules_, ws, r.name)) {
                return std::format("{}:{}:{}: the rule \"{}\" is defined twice: at {} line {} and {} line {}", r.file, r.pos.line, r.pos.col,
                                   r.name, other->file, other->pos.line, r.file, r.pos.line);
            }
            // The builtin rules' families (cxx, cmake, meson, http,
            // googletest, oci) are theirs, whether a task uses the rule or not
            // (DSL-008). The builtin rules are registered first.
            auto builtins = rules_.find(builtinScope);
            if (ws != builtinScope &&
                (isListedBuiltinFamily(r.family) ||
                 (builtins != rules_.end() &&
                  std::any_of(builtins->second.begin(), builtins->second.end(), [&](const auto& b) { return b.second.family == r.family; })))) {
                return std::format("{}:{}:{}: the rule \"{}\" is in the family \"{}\" of Jolt's builtin rules; a workspace rule has a family of "
                                   "its own, as rule pp.gen",
                                   r.file, r.pos.line, r.pos.col, r.name, r.family);
            }
            rules_[ws].emplace(r.name, std::move(r));
        }
        for (auto& l : std::get<dsl::RuleFile>(rf).syslibs) {
            if (const auto* other = findIn(syslibs_, ws, l.name)) {
                return std::format("{}:{}:{}: the system library \"{}\" is defined twice: at {} line {} and {} line {}", l.file, l.pos.line,
                                   l.pos.col, l.name, other->file, other->pos.line, l.file, l.pos.line);
            }
            syslibs_[ws].emplace(l.name, std::move(l));
        }
        for (auto& h : std::get<dsl::RuleFile>(rf).hosts) {
            if (const auto* other = findIn(hosts_, ws, h.name)) {
                return std::format("{}:{}:{}: the host program \"{}\" is defined twice: at {} line {} and {} line {}", h.file, h.pos.line,
                                   h.pos.col, h.name, other->file, other->pos.line, h.file, h.pos.line);
            }
            hosts_[ws].emplace(h.name, std::move(h));
        }
        changed_.Broadcast();
        return std::nullopt;
    }

    // Waits until the workspace ws's recipes see a definition of name, or
    // every recipe and rules file has been parsed.
    template <typename T>
    std::optional<T> waitFor(Scoped<T>& m, const std::string& ws, const std::string& name) {
        std::lock_guard lock(mu_);
        for (;;) {
            if (const T* def = findIn(m, ws, name)) return *def;
            if (parsing_ == 0) return std::nullopt;
            changed_.Wait();
        }
    }

    // Whether a rule, builtin or of any workspace's rules directory,
    // declares the task-scope address, or a use block of any task of the
    // build reads it, once every recipe has been parsed and every component
    // expanded (DSL-027 rule 5, DSL-008 rule 11, DSL-020 rule 8).
    bool declaredAnywhere(const std::string& address) {
        std::lock_guard lock(mu_);
        while (parsing_ > 0 || expanding_ > 0) changed_.Wait();
        if (!ruleAddresses_) {
            ruleAddresses_.emplace();
            for (const auto& [scope, defs] : rules_) {
                for (const auto& [name, def] : defs) {
                    for (const auto& s : def.stmt->body->stmts) {
                        if (s.kind == dsl::Stmt::Kind::param) ruleAddresses_->insert(dsl::Address(def, s.name));
                    }
                }
            }
            // Also the use blocks of the overrides that amend it (DSL-028).
            for (const auto& [name, def] : tasks_) ruleAddresses_->merge(dsl::UseBlockReads(amended(def)));
        }
        return ruleAddresses_->contains(address);
    }

    // Checks the use preset lines of every config block and exec block of
    // jolt.workspace once the build's recipes are discovered, whether or not
    // the build uses the configuration: a preset that doesn't exist, or an
    // address no rule declares and no use block reads, fails the build
    // (DSL-027 rule 9). An exec block's presets are those of <name>.exec.
    void addConfigPresetsCheck() {
        const bool any = std::any_of(configs_.begin(), configs_.end(),
                                     [](const auto& c) { return !c.second.presets.empty() || !c.second.exec_presets.empty(); });
        if (!any) return;
        build_.Add(JobSpec{"check", "presets of the configurations", {}, [this](JobContext&) -> JobError {
            const dsl::ConfigPresets presets{[this](const std::string& n) { return waitFor(presets_, std::string(), n); },
                                             [this](const std::string& a) { return declaredAnywhere(a); }};
            {
                std::lock_guard lock(mu_);
                while (parsing_ > 0 || expanding_ > 0) changed_.Wait();
                // A preset may be missing only because its recipe failed to
                // parse, which is the error to report.
                if (stopped_) return std::nullopt;
            }
            for (const auto& [name, c] : configs_) {
                for (const auto& [n, list] : {std::pair{name, &c.presets}, std::pair{name + ".exec", &c.exec_presets}}) {
                    if (auto e = dsl::CheckConfigPresets(n, *list, presets)) {
                        workspaceFailed_ = true;  // DSL-011 rule 10
                        return e->String();
                    }
                }
            }
            return std::nullopt;
        }, /*runs_after_stop=*/true});
    }

    // Checks the tasks of every include entry that lists them once every
    // recipe is parsed and every component expanded (DSL-030 rule 7): each
    // names, as the included workspace names it, a task that workspace
    // sees, and not an abstract one; an error names it, the included
    // workspace and the include entry's file and line.
    void addIncludeTasksCheck() {
        if (std::none_of(workspaces_.begin(), workspaces_.end(), [](const Workspace& w) { return w.listed.has_value(); })) return;
        build_.Add(JobSpec{"check", "tasks of the include entries", {}, [this](JobContext&) -> JobError {
            std::lock_guard lock(mu_);
            while (parsing_ > 0 || expanding_ > 0) changed_.Wait();
            // A task may be missing only because its recipe failed to parse,
            // which is the error to report.
            if (stopped_) return std::nullopt;
            for (const auto& y : workspaces_) {
                if (!y.listed) continue;
                const std::string shown = shownDir(y.dir);
                for (const auto& n : *y.listed) {
                    const dsl::TaskDef* found = nullptr;
                    auto consider = [&](const std::string& ws, const dsl::TaskDef& t) {
                        if (found || (ws != y.dir && !includes(y.dir, ws))) return;
                        if (nameIn(t.name, y.dir) != n || hiddenBy(ws, t.name, y.dir)) return;
                        found = &t;
                    };
                    for (const auto& [name, t] : tasks_) consider(wsOf(t.file), t);
                    for (const auto& [name, t] : remoteTasks_) consider(wsOf(t.file), t);  // also one the root replaced (DSL-024)
                    for (const auto& [ws, scope] : hidden_) {
                        for (const auto& [name, t] : scope) consider(ws, t);
                    }
                    // An error in a jolt.workspace (DSL-011 rule 10).
                    auto at = [&](const std::string& msg) {
                        workspaceFailed_ = true;
                        return std::format("{}:{}:{}: {}", y.entry_file, y.entry_pos.line, y.entry_pos.col, msg);
                    };
                    if (!found) return at(std::format("the include entry's tasks lists \"{}\", but the included workspace {} defines no task \"{}\"", n, shown, n));
                    if (found->abstract_) {
                        return at(std::format("the include entry's tasks lists \"{}\", but the task \"{}\" of the included workspace {} is abstract (at {}): "
                                              "only tasks derived from it can be built",
                                              n, n, shown, definedAt(*found)));
                    }
                }
            }
            return std::nullopt;
        }, /*runs_after_stop=*/true});
    }

    // An inheriting task with its base's statements first, through the
    // whole chain of bases (DSL-019); an error for a missing base or a cycle.
    std::optional<std::string> compose(dsl::TaskDef& def) {
        std::vector<std::string> chain{def.name};
        std::string file = def.file;  // where the base being looked for is named
        while (!def.base.empty()) {
            // Named as the workspace of the file that names it names it
            // (DSL-030), whether its include entry lists it or not.
            auto base = resolveTask(wsOf(file), def.base, nullptr, /*visible=*/false);
            if (!base) return std::format("{}:{}:{}: there is no task named \"{}\" to inherit from", file, def.base_pos.line, def.base_pos.col, def.base);
            if (std::find(chain.begin(), chain.end(), base->name) != chain.end()) {
                std::string cycle;
                for (const auto& n : chain) cycle += std::format("\"{}\" -> ", n);
                return std::format("{}:{}:{}: a cycle of tasks inheriting from each other: {}\"{}\"", file, def.base_pos.line, def.base_pos.col, cycle,
                                   base->name);
            }
            chain.push_back(base->name);
            // The base's statements go first, then its own base's ahead of those.
            dsl::TaskDef b = *base;
            std::string next = b.base;
            dsl::Pos nextPos = b.base_pos;
            b.base.clear();
            dsl::TaskDef composed = dsl::Inherit(def, b);
            composed.base = next;
            composed.base_pos = nextPos;
            file = b.file;
            def = std::move(composed);
        }
        return std::nullopt;
    }

    // Waits until the task is defined, or every recipe has been parsed and
    // every component expanded.
    // A remote include's task, once no recipe that may replace it is left
    // (DSL-024); an included workspace's, once no recipe that may override
    // it is left (DSL-028). Named as the workspace root names it (DSL-030).
    std::optional<dsl::TaskDef> waitForTask(const std::string& name, std::string* unlisted = nullptr) { return resolveTask("", name, unlisted); }

    // The workspace in directory dir, or null.
    const Workspace* workspaceAt(const std::string& dir) const {
        for (const auto& w : workspaces_) {
            if (w.dir == dir) return &w;
        }
        return nullptr;
    }

    // A workspace's directory as names show it: relative to the workspace
    // root, or a remote include's url (DSL-030 rule 6).
    std::string shownDir(const std::string& dir) const {
        const Workspace* w = workspaceAt(dir);
        return w && w->remote && w->dir == w->remote_root ? w->url : dir;
    }

    // A task's full name as the workspace v names it: without v's namespace
    // (DSL-030).
    std::string nameIn(const std::string& full, const std::string& v) const {
        const Workspace* w = workspaceAt(v);
        if (!w || w->prefix.empty()) return full;
        return full.starts_with(w->prefix + ".") ? full.substr(w->prefix.size() + 1) : full;
    }

    // The included workspace whose include entry's tasks doesn't list the
    // task of full name full of the workspace ws, which the recipes of the
    // workspace v therefore don't see; null if they see it (DSL-030). A
    // list restricts what is outside the included workspace, not its own
    // recipes and those of the workspaces it includes.
    const Workspace* hiddenBy(const std::string& ws, const std::string& full, const std::string& v) const {
        for (std::string y = ws; !y.empty();) {
            const Workspace* w = workspaceAt(y);
            if (!w) break;
            if (w->listed && v != y && !includes(y, v)) {
                const std::string n = nameIn(full, y);
                if (std::find(w->listed->begin(), w->listed->end(), n) == w->listed->end()) return w;
            }
            auto it = includer_.find(y);
            if (it == includer_.end()) break;
            y = it->second;
        }
        return nullptr;
    }

    // The error for a task that an include entry's tasks doesn't list
    // (DSL-030).
    static std::string unlistedError(const std::string& name, const Workspace& w) {
        return std::format("the task \"{}\" isn't seen here: the include entry at {}:{} doesn't list it in its tasks", name, w.entry_file,
                           w.entry_pos.line);
    }

    // The task that the recipes of the workspace v name name (DSL-030
    // rule 4): as v names its tasks, under its namespace, its own first;
    // else as the workspace that includes it names them, and so on up to
    // the workspace root. A task that an include entry's tasks hides from
    // v sets unlisted to the error, unless visible is false (a base,
    // DSL-019). Waits as waitForTask does.
    std::optional<dsl::TaskDef> resolveTask(const std::string& v, const std::string& name, std::string* unlisted = nullptr, bool visible = true) {
        std::lock_guard lock(mu_);
        for (;;) {
            bool done = parsing_ == 0 && expanding_ == 0;
            // The workspace root's own task, at once (DSL-024, DSL-028).
            if (v.empty()) {
                if (auto it = tasks_.find(name); it != tasks_.end() && (done || (!remoteOf(it->second.file) && wsOf(it->second.file).empty()))) {
                    return amended(it->second);
                }
            }
            if (done) break;
            changed_.Wait();
        }
        for (std::string at = v;;) {
            const Workspace* w = workspaceAt(at);
            const std::string full = w && !w->prefix.empty() ? w->prefix + "." + name : name;
            // A task the workspace root doesn't see: at's own first, then
            // those of other workspaces that v sees.
            const dsl::TaskDef* found = nullptr;
            std::string foundWs;
            const Workspace* hider = nullptr;
            auto consider = [&](const std::string& ws, const std::map<std::string, dsl::TaskDef>& scope) {
                if (found) return;
                auto it = scope.find(full);
                if (it == scope.end()) return;
                const Workspace* h = visible ? hiddenBy(ws, full, v) : nullptr;
                if (h) {
                    if (!hider) hider = h;
                    return;
                }
                found = &it->second;
                foundWs = ws;
            };
            if (auto own = hidden_.find(at); own != hidden_.end()) consider(at, own->second);
            for (const auto& [ws, scope] : hidden_) {
                if (ws != at) consider(ws, scope);
            }
            if (found) {
                dsl::TaskDef d = amended(*found);
                // Named apart from a task of the same name of another
                // workspace (DSL-030 rule 6, as DSL-022 names a system
                // library).
                bool clash = tasks_.contains(full);
                for (const auto& [ws, scope] : hidden_) clash = clash || (ws != foundWs && scope.contains(full));
                if (clash) d.name = std::format("{} in {}", full, shownDir(foundWs));
                return d;
            }
            if (auto it = tasks_.find(full); it != tasks_.end()) return amended(it->second);
            if (hider) {
                if (unlisted) *unlisted = unlistedError(name, *hider);
                return std::nullopt;
            }
            if (at.empty()) return std::nullopt;
            auto inc = includer_.find(at);
            at = inc == includer_.end() ? std::string() : inc->second;
        }
    }

    // ---- configurations (DSL-005)

    std::variant<const dsl::Config*, std::string> config(const std::optional<std::string>& name) {
        std::lock_guard lock(mu_);
        std::string n = name ? *name : settings_.default_config.value_or("host");
        if (auto it = configs_.find(n); it != configs_.end()) return &it->second;
        if (auto it = derived_.find(n); it != derived_.end()) return &it->second;
        if (n == "host") {
            if (!host_) {
                // The toolchain host_toolchain names (DSL-011); otherwise
                // the one found on PATH: in a build that has a Nix
                // environment, its PATH (DIST-005).
                if (hostToolchain_) {
                    host_ = dsl::HostConfig(*hostToolchain_);
                } else {
                    auto h = nix_ ? dsl::HostConfig(nix_->Variable("PATH").value_or("")) : dsl::HostConfig();
                    if (auto* e = std::get_if<std::string>(&h)) return *e;
                    host_ = std::get<dsl::Config>(h);
                }
                std::string note = std::format("the builtin configuration host uses {} for {}/{}", host_->CxxToolchain()->name,
                                               host_->attrs["os"].Plain(), host_->attrs["arch"].Plain());
                if (hostNoteIsNew(note)) notes_.push_back(std::move(note));
            }
            return &*host_;
        }
        return std::format("there is no configuration named \"{}\" in jolt.workspace", n);
    }

    // Whether the build prints what the builtin configuration host uses
    // (DSL-005 rule 8): the first build of the checkout that uses host
    // does, and one for which it differs from what the last one printed,
    // which the local cache keeps for the checkout, beside its index.
    // Kept as the note is made, since the client prints every note of a
    // build that ends. jolt inspect, jolt list and jolt lsp print no notes
    // and keep nothing of them.
    bool hostNoteIsNew(const std::string& note) {
        if (inspect_ || list_ || check_) return true;
        const std::string file = ident::HostNoteFileOf(cache_ ? cache_->Dir() : opts_.cache_dir.empty() ? cache::DefaultDirectory() : opts_.cache_dir, root_);
        if (auto [data, err] = os::ReadFile(file); !err && gopp::asStringView(data) == note) return false;
        // A file that can't be written only makes the next build print it again.
        (void)ident::WriteCacheFile(file, note);
        return true;
    }

    // The builtin configuration host for an execution platform (RUST-001
    // rule 8, DIST-001): host itself on its own, the client's; on another,
    // host with that platform as its target and execution platform, and
    // the same toolchains, of the same kinds and versions, found for that
    // platform: with --remote, the identities the scheduler chose among
    // its workers.
    std::variant<const dsl::Config*, std::string> hostConfigFor(const std::string& os, const std::string& arch) {
        auto h = config(std::string("host"));
        if (auto* e = std::get_if<std::string>(&h)) return *e;
        const dsl::Config* host = std::get<const dsl::Config*>(h);
        if (os.empty() || arch.empty() || (host->exec_os == os && host->exec_arch == arch)) return host;
        std::lock_guard lock(mu_);
        auto it = hostFor_.find(os + "/" + arch);
        if (it == hostFor_.end()) {
            dsl::Config c = *host;
            c.attrs["os"] = dsl::Value::String(os);
            c.attrs["arch"] = dsl::Value::String(arch);
            c.exec_os = os;
            c.exec_arch = arch;
            it = hostFor_.emplace(os + "/" + arch, std::move(c)).first;
        }
        return &it->second;
    }

    // The configuration a task pins with use config.<name> (DSL-007): the
    // pin and its configuration, or none if it pins none.
    struct Pinned {
        dsl::PinnedConfig pin;
        const dsl::Config* config;
    };
    std::variant<std::optional<Pinned>, std::string> pinned(const dsl::TaskDef& def) {
        auto p = dsl::PinnedConfigOf(def);
        if (auto* e = std::get_if<dsl::Error>(&p)) return e->String();
        const auto& pin = std::get<std::optional<dsl::PinnedConfig>>(p);
        if (!pin) return std::optional<Pinned>();
        auto c = config(pin->name);
        if (auto* e = std::get_if<std::string>(&c)) return std::format("{}:{}:{}: {}", pin->file, pin->pos.line, pin->pos.col, *e);
        return std::optional<Pinned>(Pinned{*pin, std::get<const dsl::Config*>(c)});
    }

    // The error for building a task that pins its configuration in another
    // one (DSL-007).
    static std::string pinnedElsewhere(const dsl::TaskDef& def, const Pinned& p, const std::string& other) {
        return std::format("the task \"{}\" is built in the configuration \"{}\" ({}), not in \"{}\"", def.name, p.config->name, p.pin.Where(),
                           other);
    }

    // The configuration of a @exec dependency of a task instance
    // in c: c's execution platform as the target, with c's toolchain.
    const dsl::Config* execConfig(const dsl::Config& c) {
        const bool samePlatform = c.exec_os == c.attrs.at("os").Plain() && c.exec_arch == c.attrs.at("arch").Plain();
        // Its execution platform gets its exec block's presets, not its own
        // (DSL-027): without either, it is the configuration itself.
        if (samePlatform && c.presets.empty() && c.exec_presets.empty()) return &c;
        std::lock_guard lock(mu_);
        std::string name = c.name + ".exec";
        auto it = derived_.find(name);
        if (it == derived_.end() && samePlatform) {
            // The configuration with the presets of its exec block, and the
            // builtin toolchain of the kind of a toolchain that a task
            // provides, as toolchainConfig gives its toolchain task, which
            // is built in the same configuration <name>.exec (DSL-016).
            dsl::Config e = c;
            e.name = name;
            e.presets = c.exec_presets;
            e.exec_presets.clear();
            for (auto& x : e.toolchains) {
                if (!x.task.empty()) x = dsl::BuiltinToolchains().at(x.kind);
            }
            it = derived_.emplace(name, std::move(e)).first;
        }
        if (it == derived_.end()) {
            dsl::Config e;
            e.name = name;
            e.attrs["os"] = dsl::Value::String(c.exec_os);
            e.attrs["arch"] = dsl::Value::String(c.exec_arch);
            if (auto t = c.attrs.find("toolchain"); t != c.attrs.end()) e.attrs["toolchain"] = t->second;
            // The builtin toolchains of its toolchains' kinds: a definition's
            // version, drivers and task are for c's target (DSL-023).
            for (const auto& t : c.toolchains) e.toolchains.push_back(dsl::BuiltinToolchains().at(t.kind));
            e.exec_os = c.exec_os;
            e.exec_arch = c.exec_arch;
            e.presets = c.exec_presets;  // DSL-027
            it = derived_.emplace(name, std::move(e)).first;
        }
        return &it->second;
    }

    // The configuration a configuration's toolchain task is built in: its
    // execution platform (DSL-016), with the builtin toolchain of its
    // toolchain's kind instead of the one the task provides, so that the
    // toolchain task gets the machine's toolchain.
    const dsl::Config* toolchainConfig(const dsl::Config& c) {
        const dsl::Config* e = execConfig(c);
        // Any toolchain a task provides: C/C++ (DSL-016) or python
        // (PYTHON-001 rule 10).
        if (std::none_of(e->toolchains.begin(), e->toolchains.end(), [](const dsl::Toolchain& t) { return !t.task.empty(); })) return e;
        std::lock_guard lock(mu_);
        std::string name = c.name + ".exec";
        auto it = derived_.find(name);
        if (it == derived_.end()) {
            dsl::Config d = *e;
            d.name = name;
            for (auto& x : d.toolchains) {
                if (!x.task.empty()) x = dsl::BuiltinToolchains().at(x.kind);
            }
            it = derived_.emplace(name, std::move(d)).first;
        }
        return &it->second;
    }

    // The toolchain that a configuration's toolchain provides through its
    // definition's task, from the task's export toolchain (DSL-016, DSL-023).
    std::variant<TaskToolchain, std::string> toolchainFromTask(JobContext& ctx, const dsl::Config& cfg, const std::string& task,
                                                               const Instance* self) {
        const dsl::Toolchain& named = *cfg.CxxToolchain();
        auto def = waitForTask(task);
        if (!def) {
            return std::format("{}:{}:{}: the toolchain \"{}\" of the configuration \"{}\" has task = {}, but there is no task named \"{}\"", named.file,
                               named.pos.line, named.pos.col, named.name, cfg.name, task, task);
        }
        std::string root;
        {
            std::lock_guard lock(mu_);
            root = self->root;
        }
        auto r = resolve(ctx, *def, {}, *toolchainConfig(cfg), self, root);
        if (!r.error.empty()) return r.error;
        std::lock_guard lock(mu_);
        {
            auto st = waitSettledLocked(r.name);
            if (st == Instance::State::failed) return std::format("the toolchain task \"{}\" of the configuration \"{}\" failed", r.name, cfg.name);
            if (st != Instance::State::evaluated) return std::string();  // stopped
        }
        const Instance& inst = instances_.at(r.name);
        auto exp = inst.exports.find("toolchain");
        if (exp == inst.exports.end()) {
            return std::format("the configuration \"{}\" takes its toolchain from the task \"{}\", which has no export toolchain", cfg.name, task);
        }
        const auto& f = exp->second;
        auto field = [&](const std::string& n) -> const dsl::Value* {
            auto it = f.find(n);
            return it == f.end() ? nullptr : &it->second;
        };
        const dsl::Value* kind = field("kind");
        if (!kind) return std::format("the export toolchain of the task \"{}\" has no kind", task);
        TaskToolchain tt;
        tt.kind = kind->Plain();
        tt.task = r.name;
        if (tt.kind != named.kind) {
            return std::format("the configuration \"{}\" has toolchain = \"{}\", a {} toolchain, but the task \"{}\" provides a {} toolchain", cfg.name,
                               named.name, named.kind, task, tt.kind);
        }
        if (tt.kind != "gcc" && tt.kind != "clang" && tt.kind != "msvc") {
            return std::format("{} toolchains from a task aren't implemented yet (the task \"{}\")", tt.kind, task);
        }
        // Its paths are relative to the outputs of the task's jobs.
        auto outputOf = [&](const std::string& n, const dsl::Value& v, bool dir) -> std::variant<dsl::Value, std::string> {
            if (v.kind == dsl::Value::Kind::path && !v.producer.empty()) return v;
            std::string p = v.kind == dsl::Value::Kind::path ? v.text : v.Plain();
            while (dir && p.size() > 1 && p.ends_with("/")) p.pop_back();
            for (const auto& j : inst.info.jobs) {
                for (const auto& o : j.outputs) {
                    // An output, a file or directory below an output
                    // directory, or a directory that holds outputs.
                    if (o == p || (o.ends_with("/") && p.starts_with(o)) || (dir && o.starts_with(p + "/"))) return dsl::Value::Generated(j.id, p);
                }
            }
            return std::format("the export toolchain of the task \"{}\" names {} = \"{}\", which none of its jobs outputs", task, n, p);
        };
        auto output = [&](const std::string& n, bool dir) -> std::variant<dsl::Value, std::string> {
            const dsl::Value* v = field(n);
            if (!v) return std::format("the export toolchain of the task \"{}\" has no {}", task, n);
            return outputOf(n, *v, dir);
        };
        // msvc names cl, link and lib, and the directories of the msvc CRT
        // and the Windows SDK; gcc and clang cc, cxx and ar (DSL-016 rule 1).
        const bool msvc = tt.kind == "msvc";
        for (auto [n, to] : msvc ? std::vector{std::pair{"cl", &tt.cc}, std::pair{"lib", &tt.ar}}
                                 : std::vector{std::pair{"cc", &tt.cc}, std::pair{"cxx", &tt.cxx}, std::pair{"ar", &tt.ar}}) {
            auto v = output(n, false);
            if (auto* e = std::get_if<std::string>(&v)) return *e;
            *to = std::get<dsl::Value>(v);
        }
        if (msvc) {
            tt.cxx = tt.cc;
            auto l = output("link", false);
            if (auto* e = std::get_if<std::string>(&l)) return *e;
            tt.link = std::get<dsl::Value>(l);
            for (auto [n, to] : {std::pair{"incpaths", &tt.incpaths}, std::pair{"libpaths", &tt.libpaths}}) {
                const dsl::Value* v = field(n);
                if (!v) return std::format("the export toolchain of the task \"{}\" has no {}", task, n);
                std::vector<dsl::Value> items = v->kind == dsl::Value::Kind::list ? std::vector<dsl::Value>(v->items.begin(), v->items.end())
                                                                                  : std::vector<dsl::Value>{*v};
                for (const auto& item : items) {
                    auto d = outputOf(n, item, true);
                    if (auto* e = std::get_if<std::string>(&d)) return *e;
                    to->push_back(std::get<dsl::Value>(d));
                }
            }
        }
        if (!msvc && field("sysroot")) {
            auto v = output("sysroot", true);
            if (auto* e = std::get_if<std::string>(&v)) return *e;
            tt.sysroot = std::get<dsl::Value>(v);
        }
        // gcc's gcov, or clang's llvm-profdata and llvm-cov, which a test
        // job of a coverage configuration converts its data with, if it
        // names them (COVERAGE-001 rule 4).
        if (!msvc) {
            for (auto [n, to] : {std::pair{"gcov", &tt.gcov}, std::pair{"llvm_profdata", &tt.llvm_profdata}, std::pair{"llvm_cov", &tt.llvm_cov}}) {
                if (!field(n)) continue;
                auto v = output(n, false);
                if (auto* e = std::get_if<std::string>(&v)) return *e;
                *to = std::get<dsl::Value>(v);
            }
        }
        // The clang-tidy that rule.cxx.tidy runs, if it names one (CXX-010,
        // DSL-016 rule 1).
        if (!msvc && field("clang_tidy")) {
            auto v = output("clang_tidy", false);
            if (auto* e = std::get_if<std::string>(&v)) return *e;
            tt.clang_tidy = std::get<dsl::Value>(v);
        }
        // The objcopy, dsymutil and strip that split a program's debug
        // information, if it names them (CXX-015 rule 9, DSL-016 rule 1).
        if (!msvc) {
            for (auto [n, to] : {std::pair{"objcopy", &tt.objcopy}, std::pair{"dsymutil", &tt.dsymutil}, std::pair{"strip", &tt.strip}}) {
                if (!field(n)) continue;
                auto v = output(n, false);
                if (auto* e = std::get_if<std::string>(&v)) return *e;
                *to = std::get<dsl::Value>(v);
            }
        }
        // The resource compiler, windres, llvm-rc or rc, if it names one
        // (CXX-017 rule 10, DSL-016 rule 1).
        if (field("rc")) {
            auto v = output("rc", false);
            if (auto* e = std::get_if<std::string>(&v)) return *e;
            tt.rc = std::get<dsl::Value>(v);
        }
        // The directories of the shared libraries that the programs built
        // with it need at run time, if it names them (DSL-034 rules 6 and 8).
        if (const dsl::Value* v = field("runtime_libpaths")) {
            if (msvc) {
                return std::format("the export toolchain of the task \"{}\", of kind {}, names runtime_libpaths, which a gcc or clang toolchain names", task,
                                   tt.kind);
            }
            std::vector<dsl::Value> items = v->kind == dsl::Value::Kind::list ? std::vector<dsl::Value>(v->items.begin(), v->items.end())
                                                                              : std::vector<dsl::Value>{*v};
            for (const auto& item : items) {
                auto d = outputOf("runtime_libpaths", item, true);
                if (auto* e = std::get_if<std::string>(&d)) return *e;
                tt.runtime_libpaths.push_back(std::get<dsl::Value>(d));
            }
        }
        tt.env = inst.env;  // DSL-016
        return tt;
    }

    // The argument ${toolchain.python}: the python toolchain's interpreter
    // (PYTHON-001).
    static dsl::Value interpreterArg() {
        dsl::Value v = dsl::Value::String("");
        v.segments.push_back(dsl::Segment{dsl::Segment::Kind::placeholder, python::InterpreterPlaceholder});
        return v;
    }

    // Whether a task instance's jobs run python: python jobs, pytest's and
    // rule.mkdocs's.
    static bool usesPython(const dsl::TaskEvaluation& te) {
        return std::any_of(te.jobs.begin(), te.jobs.end(),
                           [](const dsl::DeclaredJob& j) { return dsl::RunsPython(j) || python::IsPytest(j.kind) || docs::IsMkdocs(j.kind); });
    }

    // The interpreter that a configuration's python toolchain takes from
    // its definition's task, from the task's export toolchain { kind =
    // python  python = "<path>" } (PYTHON-001 rule 10): the output directory
    // of the task's job that holds it, which jobs read whole, as its
    // standard library is there, and its path. An empty error: the build
    // stopped for another job's error.
    std::variant<std::pair<dsl::Value, dsl::Value>, std::string> pythonFromTask(JobContext& ctx, const dsl::Config& cfg, const dsl::Toolchain& named,
                                                                                 const Instance* self) {
        auto def = waitForTask(named.task);
        if (!def) {
            return std::format("{}:{}:{}: the toolchain \"{}\" of the configuration \"{}\" has task = {}, but there is no task named \"{}\"", named.file,
                               named.pos.line, named.pos.col, named.name, cfg.name, named.task, named.task);
        }
        std::string root;
        {
            std::lock_guard lock(mu_);
            root = self->root;
        }
        auto r = resolve(ctx, *def, {}, *toolchainConfig(cfg), self, root);
        if (!r.error.empty()) return r.error;
        std::lock_guard lock(mu_);
        {
            auto st = waitSettledLocked(r.name);
            if (st == Instance::State::failed) return std::format("the toolchain task \"{}\" of the configuration \"{}\" failed", r.name, cfg.name);
            if (st != Instance::State::evaluated) return std::string();  // stopped
        }
        const Instance& inst = instances_.at(r.name);
        auto exp = inst.exports.find("toolchain");
        if (exp == inst.exports.end()) {
            return std::format("the configuration \"{}\" takes its python toolchain from the task \"{}\", which has no export toolchain", cfg.name,
                               named.task);
        }
        const auto& f = exp->second;
        auto kind = f.find("kind");
        if (kind == f.end()) return std::format("the export toolchain of the task \"{}\" has no kind", named.task);
        if (kind->second.Plain() != "python") {
            return std::format("the configuration \"{}\" has toolchain = \"{}\", a python toolchain, but the task \"{}\" provides a {} toolchain", cfg.name,
                               named.name, named.task, kind->second.Plain());
        }
        auto exe = f.find("python");
        if (exe == f.end()) return std::format("the export toolchain of the task \"{}\" has no python", named.task);
        const dsl::Value& v = exe->second;
        std::string p = v.kind == dsl::Value::Kind::path ? v.text : v.Plain();
        // Relative to the outputs of the task's jobs (DSL-016 rule 2).
        for (const auto& j : inst.info.jobs) {
            if (!v.producer.empty() && v.producer != j.id) continue;
            for (const auto& o : j.outputs) {
                if (o == p) return std::pair{dsl::Value::Generated(j.id, o), dsl::Value::Generated(j.id, p)};
                std::string dir = o.ends_with("/") ? o : o + "/";
                if (p.starts_with(dir)) return std::pair{dsl::Value::Generated(j.id, o), dsl::Value::Generated(j.id, p)};
            }
        }
        return std::format("the export toolchain of the task \"{}\" names python = \"{}\", which none of its jobs outputs", named.task, p);
    }

    // The argument ${toolchain.perl}: the perl toolchain's interpreter
    // (PERL-001 rule 10).
    static dsl::Value perlArg() {
        dsl::Value v = dsl::Value::String("");
        v.segments.push_back(dsl::Segment{dsl::Segment::Kind::placeholder, perl::InterpreterPlaceholder});
        return v;
    }

    // Whether a job uses perl: its command holds ${toolchain.perl}
    // (PERL-001 rule 10).
    static bool usesPerl(const dsl::DeclaredJob& j) {
        auto in = [](const dsl::Value& a) {
            return std::any_of(a.segments.begin(), a.segments.end(), [](const dsl::Segment& s) {
                return s.kind == dsl::Segment::Kind::placeholder && s.text == perl::InterpreterPlaceholder;
            });
        };
        // In its command, or in a file it runs, as rule.autotools's
        // wrappers of autoreconf's programs.
        const dsl::ValuesView run(j.run);  // not made for it, if it is in runs (DSL-008)
        return std::any_of(run.begin(), run.end(), in) ||
               std::any_of(j.files.begin(), j.files.end(), [&](const auto& f) { return std::any_of(f.second.begin(), f.second.end(), in); });
    }
    static bool usesPerl(const dsl::TaskEvaluation& te) {
        return std::any_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) { return usesPerl(j); });
    }

    // The interpreter that a configuration's perl toolchain takes from its
    // definition's task, from the task's export toolchain { kind = perl
    // perl = "<path>" } (PERL-001 rule 12), as pythonFromTask finds a
    // python interpreter: the output directory of the task's job that holds
    // it, which jobs read whole, and its path. An empty error: the build
    // stopped for another job's error.
    std::variant<std::pair<dsl::Value, dsl::Value>, std::string> perlFromTask(JobContext& ctx, const dsl::Config& cfg, const dsl::Toolchain& named,
                                                                               const Instance* self) {
        auto def = waitForTask(named.task);
        if (!def) {
            return std::format("{}:{}:{}: the toolchain \"{}\" of the configuration \"{}\" has task = {}, but there is no task named \"{}\"", named.file,
                               named.pos.line, named.pos.col, named.name, cfg.name, named.task, named.task);
        }
        std::string root;
        {
            std::lock_guard lock(mu_);
            root = self->root;
        }
        auto r = resolve(ctx, *def, {}, *toolchainConfig(cfg), self, root);
        if (!r.error.empty()) return r.error;
        std::lock_guard lock(mu_);
        {
            auto st = waitSettledLocked(r.name);
            if (st == Instance::State::failed) return std::format("the toolchain task \"{}\" of the configuration \"{}\" failed", r.name, cfg.name);
            if (st != Instance::State::evaluated) return std::string();  // stopped
        }
        const Instance& inst = instances_.at(r.name);
        auto exp = inst.exports.find("toolchain");
        if (exp == inst.exports.end()) {
            return std::format("the configuration \"{}\" takes its perl toolchain from the task \"{}\", which has no export toolchain", cfg.name,
                               named.task);
        }
        const auto& f = exp->second;
        auto kind = f.find("kind");
        if (kind == f.end()) return std::format("the export toolchain of the task \"{}\" has no kind", named.task);
        if (kind->second.Plain() != "perl") {
            return std::format("the configuration \"{}\" has toolchain = \"{}\", a perl toolchain, but the task \"{}\" provides a {} toolchain", cfg.name,
                               named.name, named.task, kind->second.Plain());
        }
        auto exe = f.find("perl");
        if (exe == f.end()) return std::format("the export toolchain of the task \"{}\" has no perl", named.task);
        const dsl::Value& v = exe->second;
        std::string p = v.kind == dsl::Value::Kind::path ? v.text : v.Plain();
        // Relative to the outputs of the task's jobs (DSL-016 rule 2).
        for (const auto& j : inst.info.jobs) {
            if (!v.producer.empty() && v.producer != j.id) continue;
            for (const auto& o : j.outputs) {
                if (o == p) return std::pair{dsl::Value::Generated(j.id, o), dsl::Value::Generated(j.id, p)};
                std::string dir = o.ends_with("/") ? o : o + "/";
                if (p.starts_with(dir)) return std::pair{dsl::Value::Generated(j.id, o), dsl::Value::Generated(j.id, p)};
            }
        }
        return std::format("the export toolchain of the task \"{}\" names perl = \"{}\", which none of its jobs outputs", named.task, p);
    }

    // The image a configuration's root names (SANDBOX-008): the image
    // artifact of its root task, built in the configuration @<config>
    // names or in host, once the task's instance is evaluated. An error
    // names the configuration, the task and the reason; an empty one, that
    // the build stopped for another job's error.
    std::variant<RootImage, std::string> rootImage(JobContext& ctx, const dsl::Config& cfg, const Instance* self) {
        const dsl::Config::Root& root = *cfg.root;
        auto def = waitForTask(root.task);
        if (!def) {
            return std::format("jolt.workspace:{}:{}: the configuration \"{}\" has root = task {}, but there is no task named \"{}\"", root.pos.line,
                               root.pos.col, cfg.name, root.task, root.task);
        }
        auto in = config(root.config);
        if (auto* e = std::get_if<std::string>(&in)) return std::format("the root task \"{}\" of the configuration \"{}\": {}", root.task, cfg.name, *e);
        std::string requestRoot;
        {
            std::lock_guard lock(mu_);
            requestRoot = self->root;
        }
        auto r = resolve(ctx, *def, {}, *std::get<const dsl::Config*>(in), self, requestRoot);
        if (!r.error.empty()) return r.error;
        std::lock_guard lock(mu_);
        // A task that pins its configuration (DSL-007) may pin this one:
        // its image can't be built inside itself.
        if (instances_.at(r.name).info.config == cfg.name) {
            return std::format("the configuration \"{}\" has root = task {}, which is built in \"{}\" itself; a root task is built outside the "
                               "configurations whose jobs run in its image",
                               cfg.name, root.task, cfg.name);
        }
        {
            auto st = waitSettledLocked(r.name);
            if (st == Instance::State::failed) return std::format("the root task \"{}\" of the configuration \"{}\" failed", r.name, cfg.name);
            if (st != Instance::State::evaluated) return std::string();  // stopped
        }
        const Instance& inst = instances_.at(r.name);
        auto exp = inst.exports.find("image");
        if (exp == inst.exports.end()) {
            return std::format("the configuration \"{}\" has root = task {}, but the task \"{}\" publishes no image: a root task publishes an image "
                               "artifact, as rule.oci.pull and rule.oci.build do",
                               cfg.name, root.task, root.task);
        }
        const auto& f = exp->second;
        // One path of a field, an output of the task's jobs.
        auto path = [&](const char* n) -> std::optional<dsl::Value> {
            auto it = f.find(n);
            if (it == f.end()) return std::nullopt;
            const dsl::Value& v = it->second.kind == dsl::Value::Kind::list && it->second.items.size() == 1 ? it->second.items.front() : it->second;
            if (v.kind != dsl::Value::Kind::path || v.producer.empty()) return std::nullopt;
            return v;
        };
        auto archive = path("archive"), digest = path("digest");
        if (!archive || !digest) {
            return std::format("the configuration \"{}\" has root = task {}, but the image of the task \"{}\" has no {}: a root task publishes its "
                               "image as an OCI image archive and its digest{}",
                               cfg.name, root.task, root.task, archive ? "digest" : "archive",
                               f.contains("rootfs") ? ", not as rootfs/ (rule.oci.build with oci.extract = true)" : "");
        }
        // Its platform is the configuration's execution platform (rule 1).
        auto pl = f.find("platform");
        std::string platform = pl != f.end() && pl->second.IsPlainString() ? pl->second.Plain() : std::string();
        const std::string want = cfg.exec_os + "/" + cfg.exec_arch;
        // An image index: its image of that platform (DOCKER-006 rule 6).
        if (auto ps = f.find("platforms"); ps != f.end() && ps->second.kind == dsl::Value::Kind::list && !ps->second.items.empty()) {
            std::string list;
            for (const auto& p : ps->second.items) {
                const std::string x = p.Plain();
                list += (list.empty() ? "" : ", ") + x;
                if (platform.empty() && (x == want || x.starts_with(want + "/"))) platform = x;
            }
            if (platform.empty()) {
                return std::format("the configuration \"{}\" runs its jobs on {}, but the image index of its root task \"{}\" has no image for it; "
                                   "it has {}",
                                   cfg.name, want, root.task, list);
            }
            RootImage ri{r.name, platform, *archive, *digest};
            ri.index = true;
            return ri;
        }
        if (platform != want && !platform.starts_with(want + "/")) {
            return std::format("the configuration \"{}\" runs its jobs on {}, but the image of its root task \"{}\" is for {}", cfg.name, want,
                               root.task, platform.empty() ? std::string("no platform") : platform);
        }
        return RootImage{r.name, platform, *archive, *digest};
    }

    // ---- instantiation (ENGINE-002)

    // One parameter's value from jolt build -d (DSL-004): the option as
    // given, the task, the parameter and the value as text.
    struct DefaultOption {
        std::string option;
        std::string task;
        std::string param;
        std::string value;
        bool none = false;  // an unquoted none (DSL-033)
    };
    std::vector<DefaultOption> defaults_;
    std::atomic<bool> defaultsFailed_{false};
    std::atomic<bool> noneFailed_{false};  // a request binds none to a param that can't be none (DSL-033)
    std::atomic<bool> workspaceFailed_{false};  // a check of jolt.workspace after parsing failed (DSL-011 rule 10)

    // The jobs that resolve the build requests, or the request of the task
    // named default without any; Run counted them in unsettled_ already.
    void addRequests(const std::vector<Request>& requests) {
        if (requests.empty()) {
            Request def;
            def.text = "default";
            def.task = "default";
            addRequest(def, /*is_default=*/true, 0);
        }
        for (std::size_t k = 0; k < requests.size(); ++k) addRequest(requests[k], false, k);
    }

    // Checks every -d once every recipe has been parsed, then adds the
    // requests; with an error, adds none, so no task instance is
    // instantiated (DSL-004, ENGINE-002 rule 5).
    // The job is named after the options as given, their arguments
    // separated by commas: check -d lib:debug=true,net:opt=2.
    void addDefaultsCheck(const std::vector<Request>& requests) {
        std::string name = "-d ";
        for (std::size_t k = 0; k < opts_.defaults.size(); ++k) name += (k ? "," : "") + opts_.defaults[k].second;
        build_.Add(JobSpec{"check", std::move(name), {}, [this, requests](JobContext&) -> JobError {
            {
                std::lock_guard lock(mu_);
                while (parsing_ > 0 || expanding_ > 0) changed_.Wait();
            }
            if (auto e = checkDefaults()) {
                defaultsFailed_ = true;
                for (std::size_t k = 0; k < std::max<std::size_t>(1, requests.size()); ++k) settle();
                return e;
            }
            addRequests(requests);
            return std::nullopt;
        }});
    }

    // The first -d that names no task, a parameter the task doesn't
    // declare, a value not of its type or outside its allowed values, or
    // the same parameter as another -d with another value (DSL-004).
    std::optional<std::string> checkDefaults() {
        for (std::size_t k = 0; k < defaults_.size(); ++k) {
            const DefaultOption& d = defaults_[k];
            for (std::size_t j = 0; j < k; ++j) {
                const DefaultOption& o = defaults_[j];
                if (o.task == d.task && o.param == d.param && (o.value != d.value || o.none != d.none)) {
                    return std::format("{}: the parameter \"{}\" of \"{}\" gets another value from the other option {}", o.option, d.param,
                                       d.task, d.option);
                }
            }
            std::string unlisted;
            auto def = waitForTask(d.task, &unlisted);
            if (!def && !unlisted.empty()) return std::format("{}: {}", d.option, unlisted);  // DSL-030
            if (!def) return std::format("{}: there is no task named \"{}\" in the workspace", d.option, d.task);
            auto declared = dsl::DeclaredParams(*def);
            if (auto* e = std::get_if<dsl::Error>(&declared)) return e->String();
            const auto& params = std::get<std::vector<dsl::ParamDecl>>(declared);
            const dsl::ParamDecl* p = nullptr;
            std::string list;
            for (const auto& q : params) {
                if (q.name == d.param) p = &q;
                list += (list.empty() ? "" : ", ") + std::format("\"{}\"", q.name);
            }
            if (!p) {
                return std::format("{}: the task \"{}\" has no parameter \"{}\"; its parameters are: {}", d.option, d.task, d.param,
                                   list.empty() ? std::string("none") : list);
            }
            auto v = dsl::ParamFromText(*def, *p, d.value, d.none);
            if (auto* e = std::get_if<std::string>(&v)) return std::format("{}: {}", d.option, *e);
        }
        return std::nullopt;
    }

    // A request's or requires entry's bindings, and, for each parameter
    // they don't bind that a -d gives, that value (DSL-004).
    std::vector<dsl::Binding> withDefaults(const dsl::TaskDef& def, const std::vector<dsl::Binding>& bindings) const {
        std::vector<dsl::Binding> out = bindings;
        for (const auto& d : defaults_) {
            if (d.task != def.name) continue;
            bool bound = std::any_of(out.begin(), out.end(), [&](const dsl::Binding& b) { return b.name == d.param; });
            if (!bound) {
                out.push_back(dsl::Binding{d.param, d.value, "", {}});
                out.back().none = d.none;
            }
        }
        return out;
    }

    // The -d option that gives a parameter of a task its value, or "".
    std::string defaultOption(const std::string& task, const std::string& param) const {
        for (const auto& d : defaults_) {
            if (d.task == task && d.param == param) return d.option;
        }
        return {};
    }

    // Adds the job that resolves a build request; Run counted it in
    // unsettled_ already.
    void addRequest(const Request& r, bool is_default, std::size_t index) {
        build_.Add(JobSpec{"request", r.text, {}, [this, r, is_default, index](JobContext& ctx) -> JobError {
            struct Settled {
                Session* s;
                ~Settled() { s->settle(); }
            } settled{this};
            auto cfg = config(r.config);
            if (auto* e = std::get_if<std::string>(&cfg)) return *e;
            std::string unlisted;
            auto def = waitForTask(r.task, &unlisted);
            if (!def) {
                if (is_default) return std::string("no task given, and the workspace has no task named default");
                if (!unlisted.empty()) return std::format("{} (requested as \"{}\")", unlisted, r.text);  // DSL-030
                return std::format("there is no task named \"{}\" in the workspace (requested as \"{}\")", r.task, r.text);
            }
            // An abstract task is only a base (DSL-019).
            if (def->abstract_) {
                return std::format("the task \"{}\" (requested as \"{}\") is abstract: only tasks derived from it can be built", def->name, r.text);
            }
            if (auto e = compose(*def)) return e;
            if (auto e = noneBindings(*def, r)) {
                noneFailed_ = true;
                return e;
            }
            if (r.config) {
                auto pin = pinned(*def);
                if (auto* e = std::get_if<std::string>(&pin)) return *e;
                const auto& p = std::get<std::optional<Pinned>>(pin);
                if (p && p->config->name != std::get<const dsl::Config*>(cfg)->name) {
                    return pinnedElsewhere(*def, *p, std::get<const dsl::Config*>(cfg)->name);
                }
            }
            if (inspect_) {
                if (auto e = inspectDefinition(*def, r)) return e;
                if (!inspection_.unbound.empty()) return std::nullopt;  // nothing more to show (ENGINE-009)
            }
            auto res = resolve(ctx, *def, r.bindings, *std::get<const dsl::Config*>(cfg), nullptr, r.text, /*requested=*/!r.output);
            if (!res.error.empty()) return res.error;
            if (opts_.compdb) {
                // The database's task instances, in the order of the
                // requests (IDE-002 rule 3).
                std::lock_guard lock(mu_);
                compdbRoots_.emplace_back(index, res.name);
            }
            if (r.output) {
                // One job, once its task instance is evaluated (ENGINE-010).
                std::lock_guard lock(mu_);
                auto& inst = instances_.at(res.name);
                if (inst.state == Instance::State::evaluated) return wantJob(res.name, *r.output);
                inst.wanted.push_back(*r.output);
            }
            if (inspect_) {
                std::lock_guard lock(mu_);
                inspectInstance_ = res.name;
            }
            return std::nullopt;
        }});
    }

    // The error of an unquoted none the request binds to a param whose type
    // is neither optional nor string, a usage error (DSL-033).
    static std::optional<std::string> noneBindings(const dsl::TaskDef& def, const Request& r) {
        if (std::none_of(r.bindings.begin(), r.bindings.end(), [](const dsl::Binding& b) { return b.none; })) return std::nullopt;
        auto declared = dsl::DeclaredParams(def);
        if (!std::holds_alternative<std::vector<dsl::ParamDecl>>(declared)) return std::nullopt;  // reported when bound
        for (const auto& b : r.bindings) {
            if (!b.none) continue;
            for (const auto& p : std::get<std::vector<dsl::ParamDecl>>(declared)) {
                if (p.name != b.name) continue;
                if (auto e = dsl::NoneForParam(def, p)) return std::format("{} (requested as \"{}\")", *e, r.text);
            }
        }
        return std::nullopt;
    }

    // Whether a task's body has a use rule. line, also in switch cases
    // (DSL-008).
    static bool usesRule(const dsl::TaskDef& def) {
        auto inBody = [](auto& self, const dsl::Body& b) -> bool {
            for (const auto& st : b.stmts) {
                if (st.kind == dsl::Stmt::Kind::use && !st.target.empty() && st.target[0] == "rule") return true;
                if (st.kind == dsl::Stmt::Kind::switch_) {
                    for (const auto& c : st.cases) {
                        if (self(self, c.body)) return true;
                    }
                }
            }
            return false;
        };
        return def.stmt && def.stmt->body && inBody(inBody, *def.stmt->body);
    }

    // Evaluates the tasks the checked recipe defines, once every recipe is
    // parsed and every component expanded (IDE-001).
    void addCheck() {
        build_.Add(JobSpec{"check", *checkFile_, {}, [this](JobContext& ctx) -> JobError {
            // The recipe's workspace: its tasks are named, and resolved, as
            // its own recipes name them (DSL-030 rule 4), also those an
            // include entry's tasks hides from the workspace root.
            std::vector<std::string> names;
            std::vector<std::string> amends;  // the tasks its overrides amend, as the root names them
            std::string view;
            {
                std::lock_guard lock(mu_);
                while (parsing_ > 0 || expanding_ > 0) changed_.Wait();
                view = wsOf(*checkFile_);
                auto add = [&](const std::string& name, const dsl::TaskDef& def) {
                    // An abstract task gets no diagnostics of its own (DSL-019, IDE-001).
                    if (def.file == *checkFile_ && def.origin.empty() && !def.abstract_) names.push_back(nameIn(name, view));
                };
                for (const auto& [name, def] : tasks_) add(name, def);
                for (const auto& [ws, scope] : hidden_) {
                    for (const auto& [name, def] : scope) add(name, def);
                }
                // And the tasks its overrides amend (DSL-028).
                for (const auto& [ws, scope] : overrides_) {
                    for (const auto& [name, o] : scope) {
                        if (o.file == *checkFile_ && tasks_.contains(name) && std::find(amends.begin(), amends.end(), name) == amends.end()) amends.push_back(name);
                    }
                }
            }
            auto cfg = config(std::nullopt);
            if (auto* e = std::get_if<std::string>(&cfg)) return *e;
            std::vector<std::pair<std::string, std::optional<dsl::TaskDef>>> defs;
            for (const auto& n : names) defs.emplace_back(n, resolveTask(view, n));
            for (const auto& n : amends) {
                if (std::find(names.begin(), names.end(), n) == names.end()) defs.emplace_back(n, waitForTask(n));
            }
            for (auto& [n, def] : defs) {
                if (!def) continue;
                if (auto e = compose(*def)) return e;
                auto declared = dsl::DeclaredParams(*def);
                if (auto* e = std::get_if<dsl::Error>(&declared)) return e->String();
                const auto& ps = std::get<std::vector<dsl::ParamDecl>>(declared);
                if (std::any_of(ps.begin(), ps.end(), [](const dsl::ParamDecl& p) { return !p.default_value; })) continue;
                if (absentIn(*def, *std::get<const dsl::Config*>(cfg))) continue;  // not in this configuration (DSL-013)
                auto res = resolve(ctx, *def, {}, *std::get<const dsl::Config*>(cfg), nullptr, n);
                if (!res.error.empty()) return res.error;
            }
            return std::nullopt;
        }});
    }

    struct Resolved {
        std::string name;   // the task instance, when error is empty
        std::string error;
        bool self = false;  // a requires entry of the task instance that names it (ENGINE-019)
    };

    // Why a task doesn't exist in a configuration, if it doesn't: a class or
    // component generates it in a case of a switch that doesn't apply there
    // (DSL-013).
    std::optional<std::string> absentIn(const dsl::TaskDef& def, const dsl::Config& cfg) {
        if (def.guards.empty()) return std::nullopt;
        dsl::EvalContext ectx{def.file, root_, nullptr};
        auto holds = dsl::GuardsHold(def.guards, cfg, ectx);
        if (auto* e = std::get_if<dsl::Error>(&holds)) return e->String();
        if (std::get<bool>(holds)) return std::nullopt;
        const dsl::Guard& g = def.guards.back();
        return std::format("the task \"{}\" doesn't exist in the configuration \"{}\": {} generates it only where a case of the switch in {} line {} "
                           "applies",
                           def.name, cfg.name, definedAt(def), g.file, g.stmt->pos.line);
    }

    // Binds the task's parameters, names the task instance, and adds the job
    // that instantiates it unless it exists. parent is the requiring
    // instance, if any; direct, that parent requires it directly, as a
    // requires entry or a tool, so that a request of parent may pass on to
    // it (ENGINE-004).
    Resolved resolve(JobContext& ctx, const dsl::TaskDef& def, const std::vector<dsl::Binding>& bindings,
                                                   const dsl::Config& given, const Instance* parent, const std::string& root,
                                                   bool requested = false, bool direct = false, bool entry = false) {
        if (opts_.before_resolve) opts_.before_resolve(def.name, parent ? parent->info.name : std::string());
        // A task that pins its configuration is built in it, whichever
        // configuration requires it (DSL-007).
        auto pin = pinned(def);
        if (auto* e = std::get_if<std::string>(&pin)) return Resolved{{}, *e};
        const auto& p = std::get<std::optional<Pinned>>(pin);
        const dsl::Config& cfg = p ? *p->config : given;
        if (auto why = absentIn(def, cfg)) return Resolved{{}, *why};
        dsl::EvalContext ectx{def.file, root_, nullptr};
        auto bound = dsl::BindParams(def, defaults_.empty() ? bindings : withDefaults(def, bindings), cfg, ectx);
        if (auto* e = std::get_if<dsl::Error>(&bound)) return Resolved{{}, e->String()};
        dsl::BoundParams params = std::get<dsl::BoundParams>(bound);
        // Named with the parameters bound to values other than their
        // default (ENGINE-002).
        std::string name = dsl::InstanceName(def.name, dsl::PrintedParams(def, params, cfg, ectx), cfg.name);

        std::lock_guard lock(mu_);
        if (parent) {
            // A requires entry that names its own task instance (ENGINE-019
            // rule 4).
            if (entry && name == parent->info.name) return Resolved{name, {}, true};
            addEdgeLocked(parent->info.name, name, /*hard=*/!entry);
            auto inGroup = groupOf_.find(name), parentInGroup = groupOf_.find(parent->info.name);
            // A requires entry between two of one group: every task instance
            // on a path of entries between them is in it already. Not a
            // tool, a toolchain task or a root, which is the cycle error.
            const bool grouped = entry && inGroup != groupOf_.end() && parentInGroup != groupOf_.end() && inGroup->second == parentInGroup->second;
            if (auto cycle = grouped ? std::nullopt : findCycle(name, parent->info.name)) {
                // Task instances may require each other (ENGINE-019): they
                // are evaluated together. Not through a tool, a toolchain
                // task or a root, which is evaluated before what uses it.
                bool hard = false;
                for (std::size_t k = 0; k + 1 < cycle->size(); ++k) hard = hard || hardEdges_.contains({(*cycle)[k], (*cycle)[k + 1]});
                const std::vector<std::size_t> on = onCyclesLocked(name, parent->info.name);
                // Through another path of the cycle than the one found.
                if (!hard && !hardNodeEdges_.empty()) {
                    std::vector<bool> isOn(nodeNames_.size());
                    for (std::size_t x : on) isOn[x] = true;
                    for (std::size_t x : on) {
                        if (hard) break;
                        for (std::size_t y : nodeEdges_[x]) {
                            if (!isOn[y] || !hardNodeEdges_.contains({x, y})) continue;
                            if (auto through = findCycle(*nodeNames_[y], *nodeNames_[x])) {
                                cycle = std::move(through);
                                hard = true;
                                break;
                            }
                        }
                    }
                }
                if (hard) {
                    std::string s;
                    for (const auto& n : *cycle) s += (s.empty() ? "" : " -> ") + std::format("\"{}\"", n);
                    return Resolved{{}, "a dependency cycle: " + s};
                }
                std::vector<std::string> names;
                names.reserve(on.size());
                for (std::size_t x : on) names.push_back(*nodeNames_[x]);
                joinLocked(names);
            }
            // Under the same lock as requestLocked, so that a request of
            // parent made before or after reaches it either way.
            Instance& p = instances_.at(parent->info.name);
            if (direct && p.passes_request) {
                p.passes_to.insert(name);
                if (p.requested) requested = true;
            }
        }
        if (auto it = instances_.find(name); it != instances_.end()) {
            if (!parent) it->second.on_command_line = true;
            if (requested) requestLocked(name);
            return Resolved{name, {}};
        }
        std::size_t depth = parent ? parent->depth + 1 : 1;
        if (depth > maxChain) {
            return Resolved{{}, std::format("the chain of dependencies from \"{}\" is longer than {} task instances; it reached \"{}\"",
                                            root, maxChain, name)};
        }
        Instance inst;
        inst.info.name = name;
        inst.info.task = def.name;
        inst.info.config = cfg.name;
        inst.depth = depth;
        inst.root = root;
        inst.requested = requested;
        inst.on_command_line = !parent;
        inst.passes_request = (def.name == "default" && depth == 1) || !usesRule(def);
        inst.params = params;
        const dsl::Config* cp = &cfg;
        ++unsettled_;  // until instantiate ends (ENGINE-007)
        inst.job = ctx.build().Add(JobSpec{"instantiate", name, {}, [this, def, params, cp, name](JobContext& c) -> JobError {
            return instantiate(c, def, params, *cp, name);
        }});
        instances_.emplace(name, std::move(inst));
        return Resolved{name, {}};
    }

    // The python toolchain's environment of a configuration, its packages
    // file read once per build: an error names the file, the line and the
    // entry, or the definition, the path and where it is set (PYTHON-001
    // rule 3).
    std::variant<PythonEnv, std::string> pythonEnv(const dsl::Config& cfg, const dsl::Toolchain& py) {
        {
            std::lock_guard lock(mu_);
            if (auto it = pythonEnvs_.find(cfg.name); it != pythonEnvs_.end()) return it->second;
        }
        PythonEnv env;
        env.toolchain = py.name;
        if (!py.packages.empty()) {
            env.packages = true;
            auto [data, err] = os::ReadFile(filepath::Join(root_, py.packages).str());
            if (err) {
                return std::format("{}:{}:{}: the packages file \"{}\" of the toolchain \"{}\" can't be read: {}", py.packages_file, py.packages_pos.line,
                                   py.packages_pos.col, py.packages, py.name, std::string(err->Error().view()));
            }
            env.requirements = std::string(gopp::asStringView(data));
            auto reqs = python::ParseRequirements(env.requirements);
            if (auto* e = std::get_if<python::RequirementError>(&reqs)) {
                return std::format("{}:{}: the entry \"{}\": {}", py.packages, e->line, e->entry, e->message);
            }
            for (const auto& r : std::get<std::vector<python::Requirement>>(reqs)) {
                env.pytest = env.pytest || r.normalized == "pytest";
                env.mkdocs = env.mkdocs || r.normalized == "mkdocs";
            }
            const std::string key = std::format("python.env@{}/{}", cfg.name, py.name);
            env.wheels = key + "#python.wheels";
            env.venv = key + "#python.venv";
            // Below deps, where no task's artifact is: a task's name has no @.
            env.at = std::format("{}/{}@python/venv", cfg.name, py.name);
        }
        std::lock_guard lock(mu_);
        auto [it, added] = pythonEnvs_.emplace(cfg.name, std::move(env));
        if (added && it->second.packages) venvAt_[it->second.venv] = it->second.at;
        return it->second;
    }

    // The library of a configuration's perl toolchain, its modules file
    // read once per build: an error names the file, the line and the
    // entry, or the definition, the path and where it is set (PERL-001
    // rule 4).
    std::variant<PerlEnv, std::string> perlEnv(const dsl::Config& cfg, const dsl::Toolchain& pl) {
        {
            std::lock_guard lock(mu_);
            if (auto it = perlEnvs_.find(cfg.name); it != perlEnvs_.end()) return it->second;
        }
        PerlEnv env;
        env.toolchain = pl.name;
        if (!pl.modules.empty()) {
            env.modules = true;
            env.path = pl.modules;
            auto [data, err] = os::ReadFile(filepath::Join(root_, pl.modules).str());
            if (err) {
                return std::format("{}:{}:{}: the modules file \"{}\" of the toolchain \"{}\" can't be read: {}", pl.modules_file, pl.modules_pos.line,
                                   pl.modules_pos.col, pl.modules, pl.name, std::string(err->Error().view()));
            }
            env.text = std::string(gopp::asStringView(data));
            auto parsed = perl::ParseModules(env.text);
            if (auto* e = std::get_if<perl::ModulesError>(&parsed)) return std::format("{}:{}: the entry \"{}\": {}", pl.modules, e->line, e->entry, e->message);
            for (const auto& m : std::get<std::vector<perl::Module>>(parsed)) env.archives.push_back(m.archive);
            const std::string key = std::format("perl.lib@{}/{}", cfg.name, pl.name);
            env.fetch = key + "#perl.fetch";
            env.lib = key + "#perl.lib";
            // Below deps, where no task's artifact is: a task's name has no @.
            env.at = std::format("{}/{}@perl/lib", cfg.name, pl.name);
        }
        std::lock_guard lock(mu_);
        auto [it, added] = perlEnvs_.emplace(cfg.name, std::move(env));
        if (added && it->second.modules) perlLibAt_[it->second.lib] = it->second.at;
        return it->second;
    }

    // The packages of a configuration's dotnet toolchain, its lock file
    // read and checked once per build: an error names the toolchain, the
    // lock file and why, and says to run jolt generate nuget.lock (DOTNET-001 rule
    // 7).
    std::variant<DotnetEnv, std::string> dotnetEnv(const dsl::Config& cfg, const dsl::Toolchain& d) {
        {
            std::lock_guard lock(mu_);
            if (auto it = dotnetEnvs_.find(cfg.name); it != dotnetEnvs_.end()) return it->second;
        }
        DotnetEnv env;
        env.toolchain = d.name;
        if (!d.nuget_packages.empty()) {
            env.packages = true;
            env.path = d.lock;
            std::optional<std::string> text;
            if (auto [data, err] = os::ReadFile(filepath::Join(root_, d.lock).str()); !err) text = std::string(gopp::asStringView(data));
            auto checked = dotnet::CheckLock(d.name, d.lock, text, d.nuget_packages, d.target_framework);
            if (auto* e = std::get_if<std::string>(&checked)) return std::format("{}:{}:{}: {}", d.lock_at.file, d.lock_at.pos.line, d.lock_at.pos.col, *e);
            env.lock = std::get<dotnet::Lock>(std::move(checked));
            env.text = *text;
            // Named by the toolchain and the configuration (DOTNET-001
            // rule 8, ENGINE-006 rule 8).
            env.job = std::format("dotnet.packages@{}/{}#dotnet.packages", cfg.name, d.name);
        }
        std::lock_guard lock(mu_);
        return dotnetEnvs_.emplace(cfg.name, std::move(env)).first->second;
    }

    // Makes a task instance's dotnet.compile and dotnet.bin jobs use its
    // configuration's dotnet toolchain, with the packages their nuget
    // fields name and all the lock's entries those depend on, by their
    // keys in lower case and sha512s, read from the dotnet.packages job's
    // artifact (DOTNET-001 rules 8 and 11, DOTNET-003 rules 4 to 6 and 8).
    // With an SDK a task provides, the jobs read its dotnet root (rule 4).
    std::optional<std::string> useDotnetToolchain(const dsl::Config& cfg, dsl::TaskEvaluation& te,
                                                  const std::optional<std::pair<dsl::Value, dsl::Value>>& sdk) {
        if (std::none_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) { return dotnet::UsesToolchain(j); })) return std::nullopt;
        const dsl::Toolchain* d = cfg.DotnetToolchain();
        if (!d) return std::nullopt;  // an evaluation error of the rules already (DOTNET-003 rule 9)
        auto found = dotnetEnv(cfg, *d);
        if (auto* e = std::get_if<std::string>(&found)) return *e;
        const DotnetEnv& env = std::get<DotnetEnv>(found);
        if (sdk) {
            // For the jobs that run the configuration's .NET programs as
            // tools (DOTNET-003 rule 7).
            std::lock_guard lock(mu_);
            auto& known = dotnetEnvs_.at(cfg.name);
            if (!known.sdk) known.sdk = sdk;
        }
        for (auto& j : te.jobs.Mut()) {
            if (!dotnet::UsesToolchain(j)) continue;
            // A dotnet.bin job of a definition that sets target_framework
            // needs nothing of the SDK (DOTNET-003 rule 8).
            if (sdk) withDotnetSdk(j, *d, *sdk, j.kind != "dotnet.bin" || d->target_framework.empty());
            std::vector<dsl::Value> lines;
            if (env.packages) {
                std::vector<std::string> keys;
                if (auto it = j.fields.find(dotnet::NugetField); it != j.fields.end()) {
                    for (const auto& k : it->second.items) keys.push_back(k.Plain());
                }
                for (const auto& k : dotnet::Closure(env.lock, keys)) {
                    auto e = env.lock.entries.find(k);
                    if (e == env.lock.entries.end()) continue;
                    lines.push_back(dsl::Value::String(std::format("{}/{} {}", dotnet::Lower(e->second.id), dotnet::Lower(e->second.version), e->second.sha512)));
                }
                j.fields[dotnet::LockTextField] = dsl::Value::String(env.text);
                j.inputs.push_back(dsl::Value::Generated(env.job, "packages/"));
                j.fields[dotnet::PackagesField] = dsl::Value::Generated(env.job, "packages");
            }
            j.files.emplace_back(dotnet::PackagesFile, std::move(lines));
        }
        return std::nullopt;
    }

    // Makes job read the dotnet root of the SDK a task provides (DOTNET-001
    // rule 4) if it runs the SDK, and names the task, the definition and its
    // target_framework.
    static void withDotnetSdk(dsl::DeclaredJob& job, const dsl::Toolchain& d, const std::pair<dsl::Value, dsl::Value>& sdk, bool runs) {
        if (runs) {
            job.inputs.push_back(sdk.first);
            job.fields[dotnet::TaskRootField] = sdk.second;
        }
        job.fields[dotnet::TaskFrameworkField] = dsl::Value::String(d.target_framework);
        job.fields[dotnet::TaskField] = dsl::Value::String(d.task);
        job.fields[dotnet::ToolchainField] = dsl::Value::String(d.name);
    }

    // The SDK that a configuration's dotnet toolchain takes from its
    // definition's task, from the task's export toolchain { kind = dotnet
    // root = "<path>" } (DOTNET-001 rule 4), as javaFromTask finds a JDK:
    // the output directory of the task's job that holds it, which jobs read
    // whole, and the root's path. An empty error: the build stopped for
    // another job's error.
    std::variant<std::pair<dsl::Value, dsl::Value>, std::string> dotnetFromTask(JobContext& ctx, const dsl::Config& cfg, const dsl::Toolchain& named,
                                                                                 const Instance* self) {
        auto def = waitForTask(named.task);
        if (!def) {
            return std::format("{}:{}:{}: the toolchain \"{}\" of the configuration \"{}\" has task = {}, but there is no task named \"{}\"", named.file,
                               named.pos.line, named.pos.col, named.name, cfg.name, named.task, named.task);
        }
        std::string root;
        {
            std::lock_guard lock(mu_);
            root = self->root;
        }
        auto r = resolve(ctx, *def, {}, *toolchainConfig(cfg), self, root);
        if (!r.error.empty()) return r.error;
        std::lock_guard lock(mu_);
        {
            auto st = waitSettledLocked(r.name);
            if (st == Instance::State::failed) return std::format("the toolchain task \"{}\" of the configuration \"{}\" failed", r.name, cfg.name);
            if (st != Instance::State::evaluated) return std::string();  // stopped
        }
        const Instance& inst = instances_.at(r.name);
        auto exp = inst.exports.find("toolchain");
        if (exp == inst.exports.end()) {
            return std::format("the configuration \"{}\" takes its dotnet toolchain from the task \"{}\", which has no export toolchain", cfg.name,
                               named.task);
        }
        const auto& f = exp->second;
        auto kind = f.find("kind");
        if (kind == f.end()) return std::format("the export toolchain of the task \"{}\" has no kind", named.task);
        if (kind->second.Plain() != "dotnet") {
            return std::format("the configuration \"{}\" has toolchain = \"{}\", a dotnet toolchain, but the task \"{}\" provides a {} toolchain", cfg.name,
                               named.name, named.task, kind->second.Plain());
        }
        auto at = f.find("root");
        if (at == f.end()) return std::format("the export toolchain of the task \"{}\" has no root", named.task);
        const dsl::Value& v = at->second;
        std::string p = v.kind == dsl::Value::Kind::path ? v.text : v.Plain();
        while (p.size() > 1 && p.ends_with("/")) p.pop_back();
        // Relative to the outputs of the task's jobs (DSL-016 rule 2).
        for (const auto& j : inst.info.jobs) {
            if (!v.producer.empty() && v.producer != j.id) continue;
            for (const auto& o : j.outputs) {
                std::string dir = o.ends_with("/") ? o : o + "/";
                if (o == p || dir == p + "/" || p.starts_with(dir)) return std::pair{dsl::Value::Generated(j.id, o), dsl::Value::Generated(j.id, p)};
            }
        }
        return std::format("the export toolchain of the task \"{}\" names root = \"{}\", which none of its jobs outputs", named.task, p);
    }

    // The source of a dotnet toolchain's packages and where it is set:
    // client.conf's, else the definition's, else nuget.org (DOTNET-001
    // rule 9).
    std::pair<std::string, std::string> nugetSourceOf(const dsl::Toolchain& d) const {
        if (nugetSource_) return {*nugetSource_, nugetSourceFrom_};
        if (!d.source.empty()) return {d.source, std::format("{} line {}", d.source_at.file, d.source_at.pos.line)};
        return {dotnet::DefaultSource, "the default"};
    }

    // Declares the dotnet.packages job of a configuration's dotnet
    // toolchain, once per build, as a job of the first task instance that
    // uses it (DOTNET-001 rule 8), with the source client.conf names, or
    // else the definition's (rule 9).
    void declareDotnetPackages(const std::string& name, const dsl::Config& cfg, const dsl::TaskEvaluation& te) {
        bool uses = false;
        for (const auto& j : te.jobs) uses = uses || j.fields.contains(dotnet::PackagesField);
        if (!uses) return;
        std::lock_guard lock(mu_);
        auto it = dotnetEnvs_.find(cfg.name);
        if (it == dotnetEnvs_.end() || !it->second.packages || it->second.declared) return;
        DotnetEnv& env = it->second;
        env.declared = true;
        const dsl::Toolchain& d = *cfg.DotnetToolchain();
        auto [source, from] = nugetSourceOf(d);
        dsl::DeclaredJob job;
        job.id = env.job;
        job.kind = "dotnet.packages";
        job.file = d.file;
        job.pos = d.pos;
        job.rule = "dotnet";
        job.fields[dotnet::LockTextField] = dsl::Value::String(env.text);
        job.fields[dotnet::LockPathField] = dsl::Value::String(env.path);
        job.fields[dotnet::SourceField] = dsl::Value::String(source);
        job.fields[dotnet::SourceFileField] = dsl::Value::String(from);
        job.outputs = {"packages/"};
        Instance& inst = instances_.at(name);
        const std::string label = std::format("{}@{}", env.toolchain, cfg.name);
        Declared dj;
        dj.req.name = std::format("{} {}", label, job.kind);
        dj.req.config = &cfg;
        if (!logDir_.empty()) dj.req.log_file = filepath::Join(logDir_, encode(cfg.name), encode(label), encode(job.kind) + ".log").str();
        dj.instance = name;
        dj.index = inst.info.jobs.size();
        inst.info.jobs.push_back(job);
        dj.job = std::make_shared<dsl::DeclaredJob>(std::move(job));
        declaredOf_[name].insert(dj.job->id);
        declared_.insert_or_assign(dj.job->id, std::move(dj));
    }

    // Makes a task instance's jobs that use perl use its configuration's
    // perl toolchain, or the builtin perl if it names none: a task's
    // interpreter, and with modules, the library directory (PERL-001 rules
    // 8, 10 to 12). In a configuration with an image root, they run the
    // image's perl.
    std::optional<std::string> usePerlToolchain(const dsl::Config& cfg, dsl::TaskEvaluation& te,
                                                const std::optional<std::pair<dsl::Value, dsl::Value>>& interpreter) {
        if (!usesPerl(te) || cfg.root) return std::nullopt;
        const dsl::Toolchain& pl = cfg.PerlToolchainOrBuiltin();
        auto found = perlEnv(cfg, pl);
        if (auto* e = std::get_if<std::string>(&found)) return *e;
        const PerlEnv& env = std::get<PerlEnv>(found);
        if (interpreter) {
            std::lock_guard lock(mu_);
            auto& known = perlEnvs_.at(cfg.name);
            if (!known.interpreter) {
                known.interpreter_dir = interpreter->first;
                known.interpreter = interpreter->second;
            }
        }
        for (auto& j : te.jobs.Mut()) {
            if (!usesPerl(j)) continue;
            if (interpreter) {
                j.inputs.push_back(interpreter->first);
                j.fields[perl::TaskInterpreterField] = interpreter->second;
            }
            if (!env.modules) continue;
            j.inputs.push_back(dsl::Value::Generated(env.lib, "lib/"));
            j.fields[perl::LibField] = dsl::Value::Generated(env.lib, "lib");
            j.fields[perl::ModulesField] = dsl::Value::String(env.text);
        }
        return std::nullopt;
    }

    // Declares the perl.fetch and perl.lib jobs of a configuration's perl
    // toolchain, once per build, as jobs of the first task instance that
    // uses them (PERL-001 rules 5 and 7). They are named by the toolchain
    // and the configuration (ENGINE-006 rule 8).
    void declarePerlEnv(const std::string& name, const dsl::Config& cfg, const dsl::TaskEvaluation& te) {
        bool uses = false;
        for (const auto& j : te.jobs) uses = uses || j.fields.contains(perl::LibField);
        if (!uses) return;
        std::lock_guard lock(mu_);
        auto it = perlEnvs_.find(cfg.name);
        if (it == perlEnvs_.end() || !it->second.modules || it->second.declared) return;
        PerlEnv& env = it->second;
        env.declared = true;
        const dsl::Toolchain& pl = cfg.PerlToolchainOrBuiltin();
        auto lines = [](std::string_view text) {
            std::vector<dsl::Value> out;
            for (std::size_t at = 0; at < text.size();) {
                std::size_t nl = text.find('\n', at);
                if (nl == std::string_view::npos) nl = text.size();
                out.push_back(dsl::Value::String(std::string(text.substr(at, nl - at))));
                at = nl + 1;
            }
            return out;
        };
        auto placed = [](const char* placeholder, const std::string& file) {
            dsl::Value v = dsl::Value::String("");
            v.segments.push_back(dsl::Segment{dsl::Segment::Kind::placeholder, placeholder});
            v.segments.push_back(dsl::Segment{dsl::Segment::Kind::text, "/" + file});
            return v;
        };
        // The mirror, from the client's CPAN_MIRROR (PERL-001 rule 5).
        const std::string mirror = perl::MirrorOf(opts_.cpan_mirror.value_or(os::Getenv("CPAN_MIRROR").str()));
        dsl::DeclaredJob fetch;
        fetch.id = env.fetch;
        fetch.kind = "perl.fetch";
        fetch.file = pl.file;
        fetch.pos = pl.pos;
        fetch.rule = "perl";
        fetch.files.emplace_back(perl::ModulesFile, lines(env.text));
        fetch.fields[perl::ModulesPathField] = dsl::Value::String(env.path);
        fetch.fields[perl::MirrorField] = dsl::Value::String(mirror);
        fetch.outputs = {"archives/"};
        dsl::DeclaredJob lib;
        lib.id = env.lib;
        lib.kind = "perl.lib";
        lib.file = pl.file;
        lib.pos = pl.pos;
        lib.rule = "perl";
        {
            auto& run = lib.run.Mut();
            run.push_back(perlArg());
            run.push_back(placed("tmp", perl::LibScriptFile));
            dsl::Value archives = dsl::Value::String("");
            archives.segments.push_back(dsl::Segment{dsl::Segment::Kind::path, "archives", env.fetch});
            run.push_back(std::move(archives));
            run.push_back(placed("out", "lib"));
            run.push_back(dsl::Value::String(env.path));
            run.push_back(placed("tmp", perl::LibErrorFile));
            for (const auto& a : env.archives) run.push_back(dsl::Value::String(a));
        }
        lib.files.emplace_back(perl::LibScriptFile, lines(perl::LibScript()));
        lib.inputs.push_back(dsl::Value::Generated(env.fetch, "archives/"));
        lib.outputs = {"lib/"};
        if (env.interpreter) {
            lib.inputs.push_back(*env.interpreter_dir);
            lib.fields[perl::TaskInterpreterField] = *env.interpreter;
        }
        Instance& inst = instances_.at(name);
        const std::string label = std::format("{}@{}", env.toolchain, cfg.name);
        for (auto* j : {&fetch, &lib}) {
            Declared d;
            if (j == &lib) d.producers.insert(env.fetch);
            if (j == &lib && env.interpreter) d.producers.insert(env.interpreter->producer);
            d.req.name = std::format("{} {}", label, j->kind);
            d.req.config = &cfg;
            if (!logDir_.empty()) d.req.log_file = filepath::Join(logDir_, encode(cfg.name), encode(label), encode(j->kind) + ".log").str();
            d.instance = name;
            d.index = inst.info.jobs.size();
            inst.info.jobs.push_back(*j);
            d.job = std::make_shared<dsl::DeclaredJob>(std::move(*j));
            declaredOf_[name].insert(d.job->id);
            declared_.insert_or_assign(d.job->id, std::move(d));
        }
    }

    // The repository a java toolchain's jars are fetched from, and the file
    // that set it: client.conf's, or the definition's, or Maven Central
    // (JAVA-001 rule 8).
    std::pair<std::string, std::string> mavenRepository(const dsl::Toolchain& jt) const {
        if (mavenRepository_) return {*mavenRepository_, mavenRepositoryFrom_};
        if (!jt.repository.empty()) return {java::RepositoryOf(jt.repository), std::format("{} line {}", jt.repository_file, jt.repository_pos.line)};
        return {java::DefaultRepository, "the default"};
    }

    // Checks the lock file of the java toolchain of each requested
    // configuration that sets artifacts (JAVA-001 rule 6), and records the
    // repository each one's jars come from for jolt inspect and jolt build
    // -v (rule 8).
    std::optional<std::string> checkJavaLocks(const std::vector<Request>& requests) {
        std::set<std::string> names;
        const std::string def = settings_.default_config.value_or("host");
        if (requests.empty()) names.insert(def);
        for (const auto& r : requests) names.insert(r.config.value_or(def));
        std::set<std::string> seen;
        for (const auto& n : names) {
            auto it = configs_.find(n);
            if (it == configs_.end()) continue;
            const dsl::Toolchain* jt = it->second.JavaToolchain();
            if (!jt || jt->artifacts.list.empty() || !seen.insert(jt->name).second) continue;
            auto found = javaEnv(it->second, *jt);
            if (auto* e = std::get_if<std::string>(&found)) return *e;
            auto [url, from] = mavenRepository(*jt);
            cluster_.push_back({"maven repository of " + jt->name, url, from});
        }
        return std::nullopt;
    }

    // The Maven artifacts of a configuration's java toolchain, its lock
    // file read and checked once per build (JAVA-001 rule 6).
    std::variant<JavaEnv, std::string> javaEnv(const dsl::Config& cfg, const dsl::Toolchain& jt) {
        {
            std::lock_guard lock(mu_);
            if (auto it = javaEnvs_.find(cfg.name); it != javaEnvs_.end()) return it->second;
        }
        JavaEnv env;
        env.toolchain = jt.name;
        if (!jt.artifacts.list.empty()) {
            env.artifacts = true;
            env.path = jt.lock;
            std::optional<std::string> text;
            if (auto [data, err] = os::ReadFile(filepath::Join(root_, jt.lock).str()); !err) text = std::string(gopp::asStringView(data));
            auto checked = java::CheckLock(text, jt.name, jt.lock, jt.artifacts.list, jt.boms.list, jt.exclusions.list);
            if (auto* e = std::get_if<std::string>(&checked)) return *e;
            env.text = *text;
            env.repository = mavenRepository(jt).first;
            const std::string key = std::format("java.artifacts@{}/{}", cfg.name, jt.name);
            env.job = key + "#java.artifacts";
            // Below deps, where no task's artifact is: a task's name has no @.
            env.at = std::format("{}/{}@java/{}", cfg.name, jt.name, java::ArtifactsDir);
        }
        std::lock_guard lock(mu_);
        auto [it, added] = javaEnvs_.emplace(cfg.name, std::move(env));
        if (added && it->second.artifacts) javaJarsAt_[it->second.job] = it->second.at;
        return it->second;
    }

    // The JDK that a configuration's java toolchain takes from its
    // definition's task, from the task's export toolchain { kind = java
    // home = "<path>" } (JAVA-001 rule 3), as perlFromTask finds a perl
    // interpreter: the output directory of the task's job that holds it,
    // which jobs read whole, and the home's path. An empty error: the build
    // stopped for another job's error.
    std::variant<std::pair<dsl::Value, dsl::Value>, std::string> javaFromTask(JobContext& ctx, const dsl::Config& cfg, const dsl::Toolchain& named,
                                                                               const Instance* self) {
        auto def = waitForTask(named.task);
        if (!def) {
            return std::format("{}:{}:{}: the toolchain \"{}\" of the configuration \"{}\" has task = {}, but there is no task named \"{}\"", named.file,
                               named.pos.line, named.pos.col, named.name, cfg.name, named.task, named.task);
        }
        std::string root;
        {
            std::lock_guard lock(mu_);
            root = self->root;
        }
        auto r = resolve(ctx, *def, {}, *toolchainConfig(cfg), self, root);
        if (!r.error.empty()) return r.error;
        std::lock_guard lock(mu_);
        {
            auto st = waitSettledLocked(r.name);
            if (st == Instance::State::failed) return std::format("the toolchain task \"{}\" of the configuration \"{}\" failed", r.name, cfg.name);
            if (st != Instance::State::evaluated) return std::string();  // stopped
        }
        const Instance& inst = instances_.at(r.name);
        auto exp = inst.exports.find("toolchain");
        if (exp == inst.exports.end()) {
            return std::format("the configuration \"{}\" takes its java toolchain from the task \"{}\", which has no export toolchain", cfg.name,
                               named.task);
        }
        const auto& f = exp->second;
        auto kind = f.find("kind");
        if (kind == f.end()) return std::format("the export toolchain of the task \"{}\" has no kind", named.task);
        if (kind->second.Plain() != "java") {
            return std::format("the configuration \"{}\" has toolchain = \"{}\", a java toolchain, but the task \"{}\" provides a {} toolchain", cfg.name,
                               named.name, named.task, kind->second.Plain());
        }
        auto home = f.find("home");
        if (home == f.end()) return std::format("the export toolchain of the task \"{}\" has no home", named.task);
        const dsl::Value& v = home->second;
        std::string p = v.kind == dsl::Value::Kind::path ? v.text : v.Plain();
        while (p.size() > 1 && p.ends_with("/")) p.pop_back();
        // Relative to the outputs of the task's jobs (DSL-016 rule 2).
        for (const auto& j : inst.info.jobs) {
            if (!v.producer.empty() && v.producer != j.id) continue;
            for (const auto& o : j.outputs) {
                std::string dir = o.ends_with("/") ? o : o + "/";
                if (o == p || dir == p + "/" || p.starts_with(dir)) return std::pair{dsl::Value::Generated(j.id, o), dsl::Value::Generated(j.id, p)};
            }
        }
        return std::format("the export toolchain of the task \"{}\" names home = \"{}\", which none of its jobs outputs", named.task, p);
    }

    // The node and npm that a configuration's node toolchain takes from its
    // definition's task, from the task's export toolchain { kind = node
    // node = "<path>" npm = "<path>" } (NODE-001 rule 2), as javaFromTask
    // finds a JDK: for each, the output of the task's job that holds it,
    // which jobs read whole, and its path. An empty error: the build stopped
    // for another job's error.
    std::variant<NodeFromTask, std::string> nodeFromTask(JobContext& ctx, const dsl::Config& cfg, const dsl::Toolchain& named, const Instance* self) {
        auto def = waitForTask(named.task);
        if (!def) {
            return std::format("{}:{}:{}: the toolchain \"{}\" of the configuration \"{}\" has task = {}, but there is no task named \"{}\"", named.file,
                               named.pos.line, named.pos.col, named.name, cfg.name, named.task, named.task);
        }
        std::string root;
        {
            std::lock_guard lock(mu_);
            root = self->root;
        }
        auto r = resolve(ctx, *def, {}, *toolchainConfig(cfg), self, root);
        if (!r.error.empty()) return r.error;
        std::lock_guard lock(mu_);
        {
            auto st = waitSettledLocked(r.name);
            if (st == Instance::State::failed) return std::format("the toolchain task \"{}\" of the configuration \"{}\" failed", r.name, cfg.name);
            if (st != Instance::State::evaluated) return std::string();  // stopped
        }
        const Instance& inst = instances_.at(r.name);
        auto exp = inst.exports.find("toolchain");
        if (exp == inst.exports.end()) {
            return std::format("the configuration \"{}\" takes its node toolchain from the task \"{}\", which has no export toolchain", cfg.name,
                               named.task);
        }
        const auto& f = exp->second;
        auto kind = f.find("kind");
        if (kind == f.end()) return std::format("the export toolchain of the task \"{}\" has no kind", named.task);
        if (kind->second.Plain() != "node") {
            return std::format("the configuration \"{}\" has toolchain = \"{}\", a node toolchain, but the task \"{}\" provides a {} toolchain", cfg.name,
                               named.name, named.task, kind->second.Plain());
        }
        auto locate = [&](const char* field) -> std::variant<std::pair<dsl::Value, dsl::Value>, std::string> {
            auto it = f.find(field);
            if (it == f.end()) return std::format("the export toolchain of the task \"{}\" has no {}", named.task, field);
            const dsl::Value& v = it->second;
            std::string p = v.kind == dsl::Value::Kind::path ? v.text : v.Plain();
            while (p.size() > 1 && p.ends_with("/")) p.pop_back();
            // Relative to the outputs of the task's jobs (DSL-016 rule 2).
            for (const auto& j : inst.info.jobs) {
                if (!v.producer.empty() && v.producer != j.id) continue;
                for (const auto& o : j.outputs) {
                    std::string dir = o.ends_with("/") ? o : o + "/";
                    if (o == p || dir == p + "/" || p.starts_with(dir)) return std::pair{dsl::Value::Generated(j.id, o), dsl::Value::Generated(j.id, p)};
                }
            }
            return std::format("the export toolchain of the task \"{}\" names {} = \"{}\", which none of its jobs outputs", named.task, field, p);
        };
        auto n = locate("node");
        if (auto* e = std::get_if<std::string>(&n)) return *e;
        auto m = locate("npm");
        if (auto* e = std::get_if<std::string>(&m)) return *e;
        return NodeFromTask{std::get<0>(n), std::get<0>(m)};
    }

    // Makes a task instance's jobs that run node use the node and npm a
    // task provides (NODE-001 rule 2).
    void useNodeToolchain(dsl::TaskEvaluation& te, const std::optional<NodeFromTask>& from) {
        if (!from) return;
        for (auto& j : te.jobs.Mut()) {
            if (!node::RunsNode(j.kind)) continue;
            for (const auto* p : {&from->node, &from->npm}) {
                if (std::find(j.inputs.begin(), j.inputs.end(), p->first) == j.inputs.end()) j.inputs.push_back(p->first);
            }
            j.fields[node::TaskNodeField] = from->node.second;
            j.fields[node::TaskNpmField] = from->npm.second;
        }
    }

    // Makes a task instance's jobs use its configuration's toolchains, with
    // what tasks provide of them: the jobs its for each blocks over
    // outputs("<dir>/<pattern>") create, as its declared jobs (DSL-031;
    // PYTHON-001, PERL-001, DOTNET-001, JAVA-001, NODE-001).
    std::optional<std::string> useToolchains(const std::string& name, const dsl::TaskDef& def, const dsl::Config& cfg, dsl::TaskEvaluation& te,
                                             const ToolchainsFromTasks& from) {
        if (auto e = usePythonToolchain(name, def, cfg, te, from.python)) return *e;
        if (auto e = usePerlToolchain(cfg, te, from.perl)) return std::format("{}: {}", name, *e);
        if (auto e = useDotnetToolchain(cfg, te, from.dotnet)) return std::format("{}: {}", name, *e);
        if (auto e = useJavaToolchain(cfg, te, from.java)) return std::format("{}: {}", name, *e);
        useNodeToolchain(te, from.node);
        return std::nullopt;
    }
    // Declares the jobs of the toolchains' packages that a task instance's
    // jobs read, if no task instance has.
    void declareToolchainJobs(const std::string& name, const dsl::Config& cfg, const dsl::TaskEvaluation& te) {
        declarePythonEnv(name, cfg, te);
        declarePerlEnv(name, cfg, te);
        declareDotnetPackages(name, cfg, te);
        declareJavaEnv(name, cfg, te);
    }

    // Makes a task instance's Java jobs use its configuration's java
    // toolchain: the JDK a task provides, the lock's text, which the
    // toolchain's identity covers, and the jars of the java.artifacts job
    // (JAVA-001 rules 2, 3, 7 and 10).
    std::optional<std::string> useJavaToolchain(const dsl::Config& cfg, dsl::TaskEvaluation& te,
                                                const std::optional<std::pair<dsl::Value, dsl::Value>>& home) {
        const dsl::Toolchain* jt = cfg.JavaToolchain();
        if (!jt) return std::nullopt;
        if (std::none_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) { return java::ReadsArtifacts(j.kind); })) return std::nullopt;
        auto found = javaEnv(cfg, *jt);
        if (auto* e = std::get_if<std::string>(&found)) return *e;
        const JavaEnv& env = std::get<JavaEnv>(found);
        for (auto& j : te.jobs.Mut()) {
            if (!java::ReadsArtifacts(j.kind)) continue;
            if (home && java::UsesJdk(j.kind)) {
                j.inputs.push_back(home->first);
                j.fields[java::TaskHomeField] = home->second;
            }
            if (!env.artifacts) continue;
            j.inputs.push_back(dsl::Value::Generated(env.job, std::string(java::ArtifactsDir) + "/"));
            j.fields[java::ArtifactsField] = dsl::Value::Generated(env.job, java::ArtifactsDir);
            if (java::UsesJdk(j.kind)) j.fields[java::LockTextField] = dsl::Value::String(env.text);
        }
        return std::nullopt;
    }

    // A short hex digest of text, for the ids of the Go build caches.
    static std::string shortHash(std::string_view text) {
        std::uint64_t h = 14695981039346656037ull;
        for (unsigned char c : text) {
            h ^= c;
            h *= 1099511628211ull;
        }
        return std::format("{:016x}", h);
    }

    // Makes a task instance's go.build, go.test and go.list jobs start from
    // the Go build caches of their settings (GO-001 rule 9): one go.stdcache
    // job per configuration and settings, shared by every Go task of the
    // build, and one go.depcache job per module and settings, when its
    // go.sum lists a module to fetch.
    void useGoCaches(const std::string& name, const dsl::TaskDef& def, const dsl::Config& cfg, dsl::TaskEvaluation& te) {
        const std::string ws = wsOf(def.file);
        for (auto& j : te.jobs.Mut()) {
            auto key = golang::CacheKey(j);
            if (!key) continue;
            const std::string stdKey = cfg.name + "\n" + *key;
            const std::string stdId = std::format("go.stdcache@{}/{}#go.stdcache", cfg.name, shortHash(stdKey));
            std::string depId;
            const std::string sum = golang::GoSumOf(j);
            if (!sum.empty()) {
                auto [data, err] = os::ReadFile(filepath::Join(root_, sum).str());
                if (!err && golang::HasDependencyModules(std::string(gopp::asStringView(data)))) {
                    depId = std::format("go.depcache@{}/{}#go.depcache", cfg.name, shortHash(stdKey + "\n" + sum));
                }
            }
            // Each go job that reads the go.depcache job can make it
            // (declareGoCaches).
            if (!depId.empty() && !golang::DepCacheJob(depId, j, stdId)) depId.clear();
            {
                std::lock_guard lock(mu_);
                const dsl::Toolchain* go = cfg.GoToolchain();
                const std::string settings = golang::CacheLabel(j);
                if (!goCaches_.contains(stdId)) {
                    goCaches_.emplace(stdId, GoCache{"", std::format("{}@{} go.stdcache{}", go ? go->name : std::string("go"), cfg.name, settings), ""});
                }
                if (!depId.empty() && !goCaches_.contains(depId)) {
                    const std::string module = sum.size() > 7 ? sum.substr(0, sum.size() - 7) : std::string(".");
                    goCaches_.emplace(depId, GoCache{stdId, std::format(" go.depcache {}{}", module, settings), ws});
                }
            }
            golang::WithCaches(j, stdId, depId);
        }
    }

    // Declares the Go build caches a task instance's go jobs read that no
    // instance declared yet, as its jobs, made from the first of its go jobs
    // that reads each (GO-001 rule 9). Called once its jobs are declared:
    // the go.modules job a go.depcache job reads is its own, and those of
    // another instance that read the caches it declares aren't looked up
    // before they are declared, nor before what they read is.
    void declareGoCaches(const std::string& name, const dsl::Config& cfg, const dsl::TaskEvaluation& te, const std::optional<TaskToolchain>& taskToolchain) {
        std::vector<std::pair<std::string, const dsl::DeclaredJob*>> ids;  // each cache, and the first go job that reads it
        for (const auto& j : te.jobs) {
            if (!golang::CacheKey(j)) continue;
            for (const auto& in : j.inputs) {
                if (in.text != "gocache/" || in.producer.empty()) continue;
                if (std::none_of(ids.begin(), ids.end(), [&](const auto& x) { return x.first == in.producer; })) ids.emplace_back(in.producer, &j);
            }
        }
        if (ids.empty()) return;
        std::lock_guard lock(mu_);
        Instance& inst = instances_.at(name);
        for (const auto& [id, reader] : ids) {
            auto it = goCaches_.find(id);
            if (it == goCaches_.end() || it->second.declared) continue;
            dsl::DeclaredJob job;
            if (it->second.std.empty()) {
                job = golang::StdCacheJob(id, *reader, LogicalCpus());
            } else if (auto dep = golang::DepCacheJob(id, *reader, it->second.std)) {
                job = std::move(*dep);
            } else {
                continue;  // useGoCaches gave the job no go.depcache job then
            }
            it->second.declared = true;
            Declared d;
            for (const auto& in : job.inputs) {
                if (!in.producer.empty()) d.producers.insert(in.producer);
            }
            d.req.name = it->second.std.empty() ? it->second.label : name + it->second.label;
            d.req.config = &cfg;
            d.req.workspace = it->second.workspace;
            if (!logDir_.empty()) d.req.log_file = filepath::Join(logDir_, encode(cfg.name), encode(d.req.name) + ".log").str();
            withRoot(d, inst.image_root);  // SANDBOX-008
            if (golang::UsesCgo(job)) withToolchainAndEnv(d, taskToolchain, {});
            d.instance = name;
            d.index = inst.info.jobs.size();
            inst.info.jobs.push_back(job);
            d.job = std::make_shared<dsl::DeclaredJob>(job);
            declaredOf_[name].insert(id);
            declared_.insert_or_assign(id, std::move(d));
        }
    }

    // Declares the java.artifacts job of a configuration's java toolchain,
    // once per build, as a job of the first task instance that uses it
    // (JAVA-001 rule 7). It is named by the toolchain and the configuration
    // (ENGINE-006 rule 8).
    void declareJavaEnv(const std::string& name, const dsl::Config& cfg, const dsl::TaskEvaluation& te) {
        bool uses = false;
        for (const auto& j : te.jobs) uses = uses || j.fields.contains(java::ArtifactsField);
        if (!uses) return;
        std::lock_guard lock(mu_);
        auto it = javaEnvs_.find(cfg.name);
        if (it == javaEnvs_.end() || !it->second.artifacts || it->second.declared) return;
        JavaEnv& env = it->second;
        env.declared = true;
        const dsl::Toolchain* jt = cfg.JavaToolchain();
        std::vector<dsl::Value> lines;
        for (std::size_t at = 0; at < env.text.size();) {
            std::size_t nl = env.text.find('\n', at);
            if (nl == std::string::npos) nl = env.text.size();
            lines.push_back(dsl::Value::String(env.text.substr(at, nl - at)));
            at = nl + 1;
        }
        dsl::DeclaredJob fetch;
        fetch.id = env.job;
        fetch.kind = "java.artifacts";
        fetch.file = jt ? jt->file : std::string();
        fetch.pos = jt ? jt->pos : dsl::Pos{};
        fetch.rule = "java";
        // Its fingerprint covers the lock's text only, not the repository
        // (rule 10).
        fetch.files.emplace_back(java::LockFile, std::move(lines));
        fetch.fields[java::LockPathField] = dsl::Value::String(env.path);
        fetch.fields[java::RepositoryField] = dsl::Value::String(env.repository);
        fetch.outputs = {std::string(java::ArtifactsDir) + "/"};
        Instance& inst = instances_.at(name);
        const std::string label = std::format("{}@{}", env.toolchain, cfg.name);
        Declared d;
        d.req.name = std::format("{} {}", label, fetch.kind);
        d.req.config = &cfg;
        if (!logDir_.empty()) d.req.log_file = filepath::Join(logDir_, encode(cfg.name), encode(label), encode(fetch.kind) + ".log").str();
        d.instance = name;
        d.index = inst.info.jobs.size();
        inst.info.jobs.push_back(fetch);
        d.job = std::make_shared<dsl::DeclaredJob>(std::move(fetch));
        declaredOf_[name].insert(d.job->id);
        declared_.insert_or_assign(d.job->id, std::move(d));
    }

    // Makes a task instance's python and pytest jobs run its configuration's
    // python toolchain: its interpreter, or its environment's with -I and
    // -B, reading the environment (PYTHON-001 rule 9). A rule that runs it
    // in a configuration that names none, or rule.pytest with a toolchain
    // whose packages don't include pytest, is an evaluation error
    // (PYTHON-002 rule 9); so is rule.mkdocs's, with mkdocs, naming the
    // task's location too (DOCS-001 rule 8).
    std::optional<std::string> usePythonToolchain(const std::string& name, const dsl::TaskDef& def, const dsl::Config& cfg, dsl::TaskEvaluation& te,
                                                  const std::optional<std::pair<dsl::Value, dsl::Value>>& interpreter) {
        bool pytest = false, python = false, mkdocs = false;
        for (const auto& j : te.jobs) {
            pytest = pytest || python::IsPytest(j.kind);
            python = python || dsl::RunsPython(j);
            mkdocs = mkdocs || docs::IsMkdocs(j.kind);
        }
        if (!pytest && !python && !mkdocs) return std::nullopt;
        const std::string at = std::format("{}:{}:{}", def.file, def.pos.line, def.pos.col);
        const dsl::Toolchain* py = cfg.PythonToolchain();
        if (!py) {
            if (mkdocs) {
                return std::format("{}: {}: the task \"{}\" uses rule.mkdocs, which runs the python toolchain, but the configuration \"{}\" names no "
                                   "python toolchain",
                                   at, name, def.name, cfg.name);
            }
            if (!pytest) return std::nullopt;  // python jobs run host python3 (DSL-025)
            return std::format("{}: the task \"{}\" uses rule.pytest, which runs the python toolchain, but the configuration \"{}\" names no python "
                               "toolchain",
                               name, def.name, cfg.name);
        }
        auto found = pythonEnv(cfg, *py);
        if (auto* e = std::get_if<std::string>(&found)) return *e;
        const PythonEnv& env = std::get<PythonEnv>(found);
        if (interpreter) {
            std::lock_guard lock(mu_);
            auto& known = pythonEnvs_.at(cfg.name);
            if (!known.interpreter) {
                known.interpreter_dir = interpreter->first;
                known.interpreter = interpreter->second;
            }
        }
        if (pytest && !env.pytest) {
            return std::format("{}: the task \"{}\" uses rule.pytest, but the packages of the toolchain \"{}\" don't include pytest{}", name, def.name,
                               py->name, env.packages ? std::format(": {} has no entry for pytest", py->packages) : std::string(": it sets no packages"));
        }
        if (mkdocs && !env.mkdocs) {
            return std::format("{}: {}: the task \"{}\" uses rule.mkdocs, but the packages of the toolchain \"{}\" don't include mkdocs{}", at, name,
                               def.name, py->name,
                               env.packages ? std::format(": {} has no entry for mkdocs", py->packages) : std::string(": it sets no packages"));
        }
        for (auto& j : te.jobs.Mut()) {
            const bool pyRun = dsl::RunsPython(j);
            if (!pyRun && !python::RunsPytest(j.kind) && !docs::IsMkdocs(j.kind)) continue;
            if (pyRun) {
                // The toolchain's interpreter instead of host python3; with
                // packages, with the site module, for the environment's
                // site-packages.
                auto& run = j.run.Mut();
                run[0] = interpreterArg();
                if (env.packages && run.size() > 2 && run[2].IsPlainString() && run[2].Plain() == "-S") run.erase(run.begin() + 2);
                std::erase(j.hosts, std::string("python3"));
            }
            // A task's interpreter, with what it reads beside it (rule 10).
            if (interpreter) {
                j.inputs.push_back(interpreter->first);
                j.fields[python::TaskInterpreterField] = interpreter->second;
            }
            if (!env.packages) continue;
            j.inputs.push_back(dsl::Value::Generated(env.venv, "venv/"));
            j.fields[python::EnvField] = dsl::Value::Generated(env.venv, "venv/bin/python");
        }
        return std::nullopt;
    }

    // ---- bills of materials (SBOM-001)

    // A configuration by its name: a workspace's, one derived for @exec,
    // or a builtin host configuration. Called with mu_ held.
    const dsl::Config* configNamedLocked(const std::string& n) {
        if (auto it = configs_.find(n); it != configs_.end()) return &it->second;
        if (auto it = derived_.find(n); it != derived_.end()) return &it->second;
        for (const auto& [k, c] : hostFor_) {
            if (c.name == n) return &c;
        }
        if (host_ && host_->name == n) return &*host_;
        return nullptr;
    }

    // The closure of an sbom job's task instance (SBOM-001 rule 2), with
    // what its jobs fetch, and the jobs whose artifacts it reads, which
    // become its producers (rule 13): versions and toolchains come once
    // its fingerprint is computed (fillSbomPlan).
    void planSbom(Declared& d, const std::string& subject) {
        auto plan = std::make_shared<sbom::Plan>();
        auto f = sbom::CheckFormat(d.job->fields, d.req.task);
        plan->format = std::holds_alternative<std::string>(f) ? std::get<std::string>(f) : std::string("cyclonedx");
        plan->subject = subject;
        std::lock_guard lock(mu_);
        std::set<std::string> seen{subject};
        std::vector<std::string> stack{subject};
        std::set<std::string> tools;
        std::map<std::string, sbom::TaskPlan> tasks;
        while (!stack.empty()) {
            const std::string x = std::move(stack.back());
            stack.pop_back();
            const Instance& inst = instances_.at(x);
            sbom::TaskPlan t;
            t.instance = x;
            t.task = inst.info.task;
            t.config = inst.info.config;
            t.cfg = configNamedLocked(t.config);
            if (t.cfg) {
                t.os = t.cfg->attrs.at("os").Plain();
                t.arch = t.cfg->attrs.at("arch").Plain();
            }
            t.subject = x == subject;
            // A task of a remote include records its url and sha256 (rule 4).
            if (auto def = tasks_.find(inst.info.task); def != tasks_.end()) {
                const std::string ws = wsOf(def->second.file);
                for (const auto& w : workspaces_) {
                    if (w.dir != ws || !w.remote) continue;
                    t.include_url = w.url;
                    t.include_sha256 = filepath::Base(w.remote_root.empty() ? w.dir : w.remote_root).str();
                }
            }
            // Its system libraries (rule 6), as their own instances.
            for (const auto& dep : inst.info.deps) {
                auto it = instances_.find(dep);
                if (it == instances_.end() || !it->second.info.task.starts_with("syslib.")) continue;
                const std::string lib = it->second.info.task.substr(7);
                const std::string inWs = dep.find(" in ") == std::string::npos ? std::string() : dep.substr(dep.find(" in ") + 4);
                sbom::TaskPlan::Syslib l;
                l.ref = inWs.empty() ? "syslib:" + lib : std::format("syslib:{} in {}", lib, inWs);
                l.name = lib;
                if (!it->second.syslib_modules.empty()) l.pkgconfig = it->second.syslib_modules.front().second;
                else if (auto s = it->second.syslibs.find(lib); s != it->second.syslibs.end()) l.libs = s->second;
                t.syslibs.push_back(std::move(l));
            }
            // Its edges: a tool, a toolchain task or a root, and a requires
            // entry with @exec, are build-time (rule 3).
            if (auto e = edges_.find(x); e != edges_.end()) {
                for (const auto& to : e->second) {
                    if (!instances_.contains(to)) continue;
                    const bool build = hardEdges_.contains({x, to}) || inst.exec_deps.contains(to);
                    t.edges.emplace_back(to, build);
                    if (build) tools.insert(to);
                    if (seen.insert(to).second) stack.push_back(to);
                }
            }
            // What its jobs fetch, and the artifacts the document reads.
            for (const auto& id : declaredOf(x)) {
                const Declared& j = declared_.at(id);
                if (!j.job || !j.created_by.empty()) continue;
                const std::string& kind = j.job->kind;
                sbom::PlannedJob pj{id, j.job->fields, j.req.workspace};
                if (kind == "http") t.http.push_back(std::move(pj));
                else if (kind == "git") t.git.push_back(std::move(pj));
                else if (kind == "oci.pull") t.oci.push_back(std::move(pj));
                else if (kind == "go.modules") t.go_modules.push_back(std::move(pj));
                else if (kind == "rust.crates") t.rust_crates.push_back(std::move(pj));
                else if (kind == "sbom.license") t.license = id;
                if (kind == "go.modules" || kind == "rust.crates" || kind == "sbom.license") d.producers.insert(id);
                // A python toolchain's packages (rule 7).
                if ((j.job->fields.contains(python::EnvField) || python::IsPytest(kind)) && t.cfg) {
                    if (auto py = pythonEnvs_.find(t.cfg->name); py != pythonEnvs_.end() && py->second.packages && !py->second.wheels.empty() &&
                                                                 declared_.contains(py->second.wheels)) {
                        d.producers.insert(py->second.wheels);
                    }
                }
            }
            tasks.emplace(x, std::move(t));
        }
        for (auto& [x, t] : tasks) {
            t.tool = tools.contains(x);
            plan->tasks.push_back(std::move(t));
        }
        d.req.sbom = std::move(plan);
    }

    // The versions of the jobs bills of materials record (SBOM-001 rule 4),
    // and the toolchains they run, by job id: their fingerprints with every
    // input by content (RunRequest::version), the same on every machine.
    gopp::sync::Mutex versionsMu_;
    std::map<std::string, ident::Digest> versions_;
    std::map<std::string, std::vector<sbom::ToolchainUse>> toolchainsUsed_;

    std::variant<ident::Digest, std::string> versionOf(const std::string& id) {
        {
            std::lock_guard lock(versionsMu_);
            if (auto it = versions_.find(id); it != versions_.end()) return it->second;
        }
        RunRequest req;
        std::shared_ptr<const dsl::DeclaredJob> job;
        std::set<std::string> producers;
        {
            std::lock_guard lock(mu_);
            declareDeferredLocked(std::string(declared_.at(id).instance));
            const Declared& d = declared_.at(id);
            req = d.req;
            job = d.job;
            producers = d.producers;
        }
        for (const auto& p : producers) {
            auto v = versionOf(p);
            if (auto* e = std::get_if<std::string>(&v)) return *e;
            req.producers[p] = std::get<ident::Digest>(v);
        }
        req.job = job.get();
        req.describe = true;
        req.lookup_only = true;
        req.version = true;
        req.own_toolchain = true;
        req.salt.clear();
        req.taint.clear();
        // An sbom job's own closure isn't part of a version (rule 4).
        if (job->kind == "sbom") req.sbom = std::make_shared<sbom::Plan>();
        RunResult r = executor_->Run(req);
        if (r.error) return *r.error;
        if (r.unknown) return std::format("{}: its fingerprint can't be computed before the jobs it reads have run", req.name);
        std::lock_guard lock(versionsMu_);
        versions_[id] = r.fingerprint;
        toolchainsUsed_[id] = std::move(r.toolchains_used);
        return r.fingerprint;
    }

    // The sbom job's plan with the version of each task instance, the
    // BLAKE3 of the sorted fingerprints of its declared jobs other than
    // sbom jobs, and the toolchains they run (SBOM-001 rules 4 and 7).
    std::variant<std::shared_ptr<const sbom::Plan>, std::string> fillSbomPlan(const std::string& id) {
        std::shared_ptr<const sbom::Plan> given;
        {
            std::lock_guard lock(mu_);
            given = declared_.at(id).req.sbom;
        }
        if (!given) return std::string("the sbom job has no closure");
        auto plan = std::make_shared<sbom::Plan>(*given);
        for (auto& t : plan->tasks) {
            std::vector<std::string> ids;
            {
                std::lock_guard lock(mu_);
                for (const auto& j : declaredOf(t.instance)) {
                    const Declared& d = declared_.at(j);
                    if (d.job && d.created_by.empty() && d.job->kind != "sbom") ids.push_back(j);
                }
            }
            std::vector<std::string> fps;
            t.toolchains.clear();
            for (const auto& j : ids) {
                auto v = versionOf(j);
                if (auto* e = std::get_if<std::string>(&v)) return std::format("the version of \"{}\": {}", t.instance, *e);
                fps.push_back(ident::Hex(std::get<ident::Digest>(v)));
                std::vector<sbom::ToolchainUse> uses;
                {
                    std::lock_guard lock(versionsMu_);
                    uses = toolchainsUsed_[j];
                }
                std::lock_guard lock(mu_);
                for (auto u : uses) {
                    if (!u.task_instance.empty()) {
                        auto p = declared_.find(u.task_instance);
                        u.task_instance = p == declared_.end() ? std::string() : p->second.instance;
                    }
                    if (u.kind == "python" && t.cfg) {
                        if (auto py = pythonEnvs_.find(t.cfg->name); py != pythonEnvs_.end() && py->second.packages && declared_.contains(py->second.wheels)) {
                            u.wheels = py->second.wheels;
                        }
                    }
                    if (std::find(t.toolchains.begin(), t.toolchains.end(), u) == t.toolchains.end()) t.toolchains.push_back(std::move(u));
                }
            }
            std::sort(fps.begin(), fps.end());
            std::string all;
            for (const auto& f : fps) all += f + "\n";
            t.version = ident::Hex(ident::HashBytes(all));
            std::sort(t.toolchains.begin(), t.toolchains.end(), [](const auto& a, const auto& b) { return std::tie(a.name, a.kind) < std::tie(b.name, b.kind); });
        }
        std::lock_guard lock(mu_);
        declared_.at(id).req.sbom = plan;
        return std::shared_ptr<const sbom::Plan>(plan);
    }

    // Declares the python.wheels and python.venv jobs of a configuration's
    // python toolchain, once per build, as jobs of the first task instance
    // that uses them (PYTHON-001 rules 4 and 7). They are named by the
    // toolchain and the configuration (ENGINE-006).
    void declarePythonEnv(const std::string& name, const dsl::Config& cfg, const dsl::TaskEvaluation& te) {
        bool uses = false;
        for (const auto& j : te.jobs) uses = uses || j.fields.contains(python::EnvField);
        if (!uses) return;
        std::lock_guard lock(mu_);
        auto it = pythonEnvs_.find(cfg.name);
        if (it == pythonEnvs_.end() || !it->second.packages || it->second.declared) return;
        PythonEnv& env = it->second;
        env.declared = true;
        const dsl::Toolchain* py = cfg.PythonToolchain();
        auto lines = [](std::string_view text) {
            std::vector<dsl::Value> out;
            for (std::size_t at = 0; at < text.size();) {
                std::size_t nl = text.find('\n', at);
                if (nl == std::string_view::npos) nl = text.size();
                out.push_back(dsl::Value::String(std::string(text.substr(at, nl - at))));
                at = nl + 1;
            }
            return out;
        };
        auto tmp = [](const std::string& file) {
            dsl::Value v = dsl::Value::String("");
            v.segments.push_back(dsl::Segment{dsl::Segment::Kind::placeholder, "tmp"});
            v.segments.push_back(dsl::Segment{dsl::Segment::Kind::text, "/" + file});
            return v;
        };
        auto start = [&](dsl::DeclaredJob& j, const char* script, std::string_view text) {
            j.file = py ? py->file : std::string();
            if (py) j.pos = py->pos;
            j.rule = "python";
            auto& run = j.run.Mut();
            run.push_back(interpreterArg());
            for (const char* a : {"-I", "-S", "-B"}) run.push_back(dsl::Value::String(a));
            run.push_back(tmp(script));
            j.files.emplace_back(script, lines(text));
        };
        // The index, from the client's PIP_INDEX_URL (PYTHON-001 rule 5).
        const std::string index = python::IndexOf(opts_.pip_index_url.value_or(os::Getenv("PIP_INDEX_URL").str()));
        dsl::DeclaredJob wheels;
        wheels.id = env.wheels;
        wheels.kind = "python.wheels";
        start(wheels, python::ProbeFile, python::ProbeScript());
        wheels.run.Mut().push_back(tmp(python::ProbeOutput));
        wheels.files.emplace_back(python::RequirementsFile, lines(env.requirements));
        wheels.files.emplace_back(python::IndexFileName, std::vector<dsl::Value>{dsl::Value::String(index)});
        wheels.fields["packages"] = dsl::Value::String(py ? py->packages : std::string());
        wheels.outputs = {"wheels/"};
        dsl::DeclaredJob venv;
        venv.id = env.venv;
        venv.kind = "python.venv";
        start(venv, python::VenvFile, python::VenvScript());
        dsl::Value out = dsl::Value::String("");
        out.segments.push_back(dsl::Segment{dsl::Segment::Kind::placeholder, "out"});
        out.segments.push_back(dsl::Segment{dsl::Segment::Kind::text, "/venv"});
        venv.run.Mut().push_back(std::move(out));
        venv.run.Mut().push_back(tmp(python::LayoutOutput));
        venv.inputs.push_back(dsl::Value::Generated(env.wheels, "wheels/"));
        venv.fields["prefix"] = dsl::Value::String(env.at);
        venv.outputs = {"venv/"};
        if (env.interpreter) {
            for (auto* j : {&wheels, &venv}) {
                j->inputs.push_back(*env.interpreter_dir);
                j->fields[python::TaskInterpreterField] = *env.interpreter;
            }
        }
        Instance& inst = instances_.at(name);
        const std::string label = std::format("{}@{}", env.toolchain, cfg.name);
        for (auto* j : {&wheels, &venv}) {
            Declared d;
            if (j == &venv) d.producers.insert(env.wheels);
            if (env.interpreter) d.producers.insert(env.interpreter->producer);
            d.req.name = std::format("{} {}", label, j->kind);
            d.req.config = &cfg;
            if (!logDir_.empty()) d.req.log_file = filepath::Join(logDir_, encode(cfg.name), encode(label), encode(j->kind) + ".log").str();
            d.instance = name;
            d.index = inst.info.jobs.size();
            inst.info.jobs.push_back(*j);
            d.job = std::make_shared<dsl::DeclaredJob>(std::move(*j));
            declaredOf_[name].insert(d.job->id);
            declared_.insert_or_assign(d.job->id, std::move(d));
        }
    }

    // Records the jobs a task instance's rules declare (ENGINE-004,
    // ENGINE-005).
    void declareJobs(const std::string& name, const dsl::TaskDef& def, const dsl::BoundParams& params, const dsl::Config& cfg,
                     const dsl::TaskEvaluation& te, const std::set<std::string>& reads, const std::map<std::string, ToolFiles>& tools,
                     const std::map<std::string, ToolFiles>& programs,
                     const SharedMap<std::string, std::string>& staged, const std::map<std::string, std::vector<std::string>>& syslibs,
                     const SyslibModules& syslibModules, const SyslibModules& syslibModuleHeaders,
                     const std::optional<TaskToolchain>& taskToolchain, const std::vector<ExportedEnv>& env, std::size_t first = 0) {
        declareJobsOf(name, def, params, cfg, te.jobs.Share(), te.jobs, te.env, reads, tools, programs, staged, syslibs, syslibModules, syslibModuleHeaders,
                      taskToolchain, env, first, /*held=*/false);
    }

    // The session's mutex for a function that is called with it held or
    // without: taken unless it is held.
    struct UnlessHeld {
        gopp::sync::Mutex* mu;
        UnlessHeld(gopp::sync::Mutex& m, bool held) : mu(held ? nullptr : &m) {
            if (mu) mu->lock();
        }
        ~UnlessHeld() {
            if (mu) mu->unlock();
        }
        UnlessHeld(const UnlessHeld&) = delete;
        UnlessHeld& operator=(const UnlessHeld&) = delete;
    };

    // Declares jobs of a task instance, the first of them its job number
    // first: from its evaluation (declareJobs), or, with mu_ held, those
    // whose declaration was left for later (declareDeferredLocked), which
    // replace what stood for them and keep their lookups.
    void declareJobsOf(const std::string& name, const dsl::TaskDef& def, const dsl::BoundParams& params, const dsl::Config& cfg,
                       const std::shared_ptr<const std::vector<dsl::DeclaredJob>>& storage, std::span<const dsl::DeclaredJob> jobs,
                       const std::vector<std::string>& jobsEnv, const std::set<std::string>& reads,
                       const std::map<std::string, ToolFiles>& tools, const std::map<std::string, ToolFiles>& programs,
                       const SharedMap<std::string, std::string>& staged, const std::map<std::string, std::vector<std::string>>& syslibs,
                       const SyslibModules& syslibModules, const SyslibModules& syslibModuleHeaders,
                       const std::optional<TaskToolchain>& taskToolchain, const std::vector<ExportedEnv>& env, std::size_t first, bool held) {
        std::vector<std::pair<std::string, dsl::Value>> configReads;
        for (const auto& r : reads) configReads.emplace_back(r, cfg.attrs.at(r));
        std::optional<RootImage> imageRoot;
        {
            UnlessHeld lock(mu_, held);
            imageRoot = instances_.at(name).image_root;
        }
        // Its compiles' candidate lists, one per list they share, made
        // meanwhile (IDENT-002).
        std::vector<std::pair<std::shared_ptr<const dsl::DeclaredJob>, std::string>> prepare;
        std::set<const void*> preparing;
        // The jobs made so far, each in the node declared_ gets, with their
        // ids: made before the session's mutex is taken.
        using DeclaredNode = std::map<std::string, Declared>::node_type;
        std::vector<DeclaredNode> made;
        made.reserve(jobs.size());
        std::map<std::string, Declared> nodes;
        std::set<std::string> madeIds;
        auto make = [&](Declared d) {
            const std::string id = d.job->id;
            madeIds.insert(id);
            made.push_back(nodes.extract(nodes.insert_or_assign(id, std::move(d)).first));
        };
        // Records the jobs made so far, in their order: the session's mutex
        // is taken once for them, not once for each, which the evaluations
        // of a large build would queue for, and what a job replaces is
        // freed after it.
        auto record = [&] {
            std::vector<DeclaredNode> replaced;
            {
                UnlessHeld lock(mu_, held);
                declaredOf_[name].merge(madeIds);
                for (DeclaredNode& node : made) {
                    Declared& d = node.mapped();
                    const dsl::DeclaredJob& job = *d.job;
                    // A test job of a coverage configuration: the workspace of each
                    // compile whose notes file it reads; a coverage.report job: the
                    // workspaces the root includes (COVERAGE-001 rules 7 and 11).
                    if (auto notes = job.fields.find("notes"); cxx::googletest::RunsProgram(job.kind) && notes != job.fields.end()) {
                        for (const auto& n : notes->second.items) {
                            if (auto it = declared_.find(n.producer); it != declared_.end()) d.req.coverage_workspaces[n.producer] = it->second.req.workspace;
                        }
                    }
                    if (job.kind == "coverage.report") {
                        for (const auto& w : workspaces_) {
                            if (!w.dir.empty() && !w.remote) d.req.included_workspaces.push_back(w.dir);
                        }
                    }
                    // A cxx.tidy job: the workspaces below its own, whose files
                    // aren't its workspace's (CXX-010 rule 5, DSL-022).
                    if (job.kind == "cxx.tidy") {
                        const std::string& own = d.req.workspace;
                        for (const auto& w : workspaces_) {
                            if (w.dir.empty() || w.remote || w.dir == own) continue;
                            if (own.empty()) d.req.included_workspaces.push_back(w.dir);
                            else if (w.dir.starts_with(own + "/")) d.req.included_workspaces.push_back(w.dir.substr(own.size() + 1));
                        }
                    }
                    auto at = declared_.insert(std::move(node));
                    if (!at.inserted) {
                        std::swap(at.position->second, at.node.mapped());
                        // What stood for a job whose declaration was left
                        // for later may have a lookup, which stays its.
                        if (held) at.position->second.engine = at.node.mapped().engine;
                        replaced.push_back(std::move(at.node));
                    }
                }
            }
            made.clear();
            madeIds.clear();
        };
        for (std::size_t k = 0; k < jobs.size(); ++k) {
            // jolt compdb gives a compile that uses a precompiled header the
            // force-include of its header instead, which needs no cxx.pch
            // job (IDE-002, CXX-016 rule 15).
            std::optional<dsl::DeclaredJob> plain;
            if (opts_.compdb && jobs[k].kind == "cxx.compile") {
                if (auto run = cxx::WithoutPrecompiledHeader(jobs[k].fields, jobs[k].run.Get())) {
                    plain = jobs[k];
                    plain->run = dsl::CowVector<dsl::Value>(std::move(*run));
                    plain->fields.erase(cxx::PrecompiledField);
                }
            }
            const auto& job = plain ? *plain : jobs[k];
            Declared d;
            // The SDK a task provides for the .NET program it runs as a tool
            // (DOTNET-001 rule 4, DOTNET-003 rule 7).
            std::optional<std::pair<dsl::Value, dsl::Value>> toolDotnetSdk;
            // Of the inputs that aren't plain workspace paths: a compile's
            // kept list of candidate headers isn't walked for them.
            job.inputs.ForEachOther([&](const dsl::Value& in) {
                if (!in.producer.empty()) d.producers.insert(in.producer);
            });
            for (const auto& c : job.candidates) {  // IDENT-002
                if (!c.producer.empty()) d.producers.insert(c.producer);
            }
            // Its arguments where their list holds them: those of a
            // task's compiles are lists in runs that share what they
            // begin with (DSL-008), not made for this.
            for (const auto& a : dsl::ValuesView(job.run)) {
                for (const auto& seg : a.segments) {
                    if (!seg.producer.empty()) d.producers.insert(seg.producer);
                }
            }
            for (const auto& [file, lines] : job.files) {
                for (const auto& l : lines) {
                    for (const auto& seg : l.segments) {
                        if (!seg.producer.empty()) d.producers.insert(seg.producer);
                    }
                }
            }
            // Its tools' files, and the jobs that produce them (DSL-008).
            for (const auto& t : job.tools) {
                auto it = tools.find(t);
                if (it == tools.end()) continue;
                d.req.tools[t] = it->second;
                for (const auto& f : it->second.files) {
                    if (!f.producer.empty()) d.producers.insert(f.producer);
                }
                // A .NET program's: the job gets the dotnet toolchain of
                // the tool task's configuration (DOTNET-003 rule 7).
                if (it->second.program && !it->second.program->producer.empty()) {
                    UnlessHeld lock(mu_, held);
                    if (auto dj = declared_.find(it->second.program->producer); dj != declared_.end() && dj->second.job && dj->second.job->kind == "dotnet.bin") {
                        d.req.dotnet_config = dj->second.req.config;
                        // Its SDK, if a task provides it (DOTNET-001 rule 4).
                        if (auto env = dotnetEnvs_.find(d.req.dotnet_config->name); env != dotnetEnvs_.end() && env->second.sdk) {
                            toolDotnetSdk = env->second.sdk;
                            d.producers.insert(toolDotnetSdk->first.producer);
                        }
                    }
                }
            }
            // The program a googletest job runs, staged with its bin
            // artifact as a tool (CXX-007).
            if (auto it = programs.find(job.id); it != programs.end()) {
                d.req.tools[cxx::googletest::ProgramTool] = it->second;
                for (const auto& f : it->second.files) {
                    if (!f.producer.empty()) d.producers.insert(f.producer);
                }
            }
            d.req.name = std::format("{} {} {}", name, job.kind, job.outputs.empty() ? std::string() : job.outputs.front());
            // A tree job by its task and kind alone (FILES-001).
            if (job.kind == "tree") d.req.name = std::format("{} tree", name);
            // An artifact.layout job by its artifact (DSL-037).
            if (job.kind == dsl::LayoutKind && job.fields.contains("artifact")) d.req.name = std::format("{} {} {}", name, job.kind, job.fields.at("artifact").Plain());
            // An http job is named by the file it downloads (DOWNLOAD-001).
            if (job.kind == "http") {
                auto checked = download::Check(job.fields, def.name);
                if (auto* j = std::get_if<download::Job>(&checked)) d.req.name = std::format("{} http {}", name, j->filename);
            }
            // A go.modules job by its module directory (GO-003).
            if (job.kind == "go.modules") {
                auto checked = golang::CheckModules(job.fields, def.name);
                if (auto* j = std::get_if<golang::ModulesJob>(&checked)) d.req.name = std::format("{} go.modules {}", name, j->module.empty() ? std::string(".") : j->module);
            }
            // A go.build job by its program, a go.test job with parallel =
            // false by its packages, a go.list job by its patterns (GO-001,
            // GO-002).
            if (job.kind == "go.build" && !job.outputs.empty()) d.req.name = std::format("{} go.build {}", name, job.outputs.front());
            if ((job.kind == "go.test" || job.kind == "go.list") && job.fields.contains("packages")) {
                d.req.name = std::format("{} {} {}", name, job.kind, job.fields.at("packages").Plain());
            }
            // A rust.crates job by its workspace directory, a rust.build job
            // by its binary, a rust.test or rust.list job by its package, or
            // the workspace directory (RUST-001, RUST-002, RUST-003).
            if (job.kind == "rust.crates") {
                auto checked = rust::CheckCrates(job.fields, def.name);
                if (auto* j = std::get_if<rust::CratesJob>(&checked)) d.req.name = std::format("{} rust.crates {}", name, j->workspace.empty() ? std::string(".") : j->workspace);
            }
            if (job.kind == "rust.build" && !job.outputs.empty()) d.req.name = std::format("{} rust.build {}", name, job.outputs.front());
            if ((job.kind == "rust.test" || job.kind == "rust.list") && job.fields.contains("workspace")) {
                std::string what = job.fields.contains("package") ? job.fields.at("package").Plain() : std::string();
                if (what.empty()) {
                    const dsl::Value& w = job.fields.at("workspace");
                    what = w.kind == dsl::Value::Kind::list && !w.items.empty() ? w.items.front().text : w.text;
                }
                d.req.name = std::format("{} {} {}", name, job.kind, what);
            }
            // A git job by the repository it checks out, the last part of
            // its url's path (DOWNLOAD-002).
            if (job.kind == "git" && job.fields.contains("url")) {
                std::string repo = job.fields.at("url").Plain();
                repo = repo.substr(0, repo.find_first_of("?#"));
                while (repo.ends_with("/")) repo.pop_back();
                repo = repo.substr(repo.rfind('/') + 1);
                if (repo.ends_with(".git")) repo.resize(repo.size() - 4);
                if (!repo.empty()) d.req.name = std::format("{} git {}", name, repo);
            }
            // A oci.push job, which writes nothing, by the archive it
            // pushes (DOCKER-003).
            std::string label = job.outputs.empty() ? std::string() : job.outputs.front();
            // An oci.build job by the stage it builds (DOCKER-001).
            if (job.kind == "oci.build" && job.fields.contains("stage_label")) {
                label = job.fields.at("stage_label").Plain();
                d.req.name = std::format("{} oci.build {}", name, label);
            }
            // An oci.run job by its stage and the Dockerfile's line (DOCKER-004).
            if (job.kind == "oci.run" && job.fields.contains("stage_label") && job.fields.contains("run_line")) {
                label = std::format("{} line {}", job.fields.at("stage_label").Plain(), job.fields.at("run_line").i);
                d.req.name = std::format("{} oci.run {}", name, label);
            }
            // One platform's job of an index, by the platform (DOCKER-006).
            if ((job.kind == "oci.build" || job.kind == "oci.run") && job.fields.contains("platform_label")) {
                label += " " + job.fields.at("platform_label").Plain();
                d.req.name += " " + job.fields.at("platform_label").Plain();
            }
            if (job.kind == "oci.push" && job.fields.contains("archive")) {
                label = fileName(job.fields.at("archive").text);
                d.req.name = std::format("{} oci.push {}", name, label);
            }
            // A lint.run job by its first file, and the number of the files
            // of its batch (LINT-001 rule 2).
            if (job.kind == "lint.run") {
                label = lint::Label(job);
                d.req.name = std::format("{} lint.run {}", name, label);
            }
            // An http.put job, which writes nothing, by the file it uploads
            // (PUBLISH-001 rule 4).
            if (job.kind == "http.put" && job.fields.contains("file")) {
                label = fileName(job.fields.at("file").text);
                d.req.name = std::format("{} http.put {}", name, label);
            }
            // A github.release job by its repository and tag (PUBLISH-001
            // rule 6).
            if (job.kind == "github.release" && job.fields.contains("repo") && job.fields.contains("tag")) {
                label = std::format("{} {}", job.fields.at("repo").Plain(), job.fields.at("tag").Plain());
                d.req.name = std::format("{} github.release {}", name, label);
            }
            d.req.task = def.name;
            d.req.instance = name;
            // Its fingerprints hold its name in its own workspace (DSL-030).
            d.req.fingerprint_task = def.local;
            d.req.task_dir = parentPath(def.file);
            d.req.workspace = wsOf(def.file);  // DSL-022
            if (!logDir_.empty()) {
                // <config>/<task>/<kind>-<output>.log (ENGINE-006).
                d.req.log_file = filepath::Join(logDir_, encode(cfg.name), outName(def, params, cfg), encode(job.kind + "-" + label) + ".log").str();
            }
            d.req.params = params;
            d.req.config_reads = configReads;
            d.req.config = &cfg;
            d.req.env = jobsEnv;
            // The client's values of its env list (DSL-003): those of the
            // client's environment, when the session is given one.
            if (opts_.environment) {
                std::map<std::string, std::string> values;
                for (const auto& [k, v] : *opts_.environment) {
                    if (std::find(jobsEnv.begin(), jobsEnv.end(), k) != jobsEnv.end()) values[k] = v;
                }
                d.req.env_values = std::move(values);
            }
            d.req.staged = staged;
            // The environment of the python toolchain, at its fixed path
            // (PYTHON-001 rule 7).
            if (auto env = job.fields.find(python::EnvField); env != job.fields.end() && !env->second.producer.empty()) {
                UnlessHeld lock(mu_, held);
                if (auto at = venvAt_.find(env->second.producer); at != venvAt_.end()) {
                    d.req.staged[StagedKey(env->second.producer, "venv/")] = at->second;
                    d.req.staged[StagedKey(env->second.producer, env->second.text)] = at->second + "/bin/python";
                }
            }
            // The library of the perl toolchain, at its fixed path (PERL-001
            // rule 8).
            if (auto lib = job.fields.find(perl::LibField); lib != job.fields.end() && !lib->second.producer.empty()) {
                UnlessHeld lock(mu_, held);
                if (auto at = perlLibAt_.find(lib->second.producer); at != perlLibAt_.end()) {
                    d.req.staged[StagedKey(lib->second.producer, "lib/")] = at->second;
                    d.req.staged[StagedKey(lib->second.producer, lib->second.text)] = at->second;
                }
            }
            // The jars of the java toolchain's lock, at their fixed path
            // (JAVA-001 rule 7).
            if (auto jars = job.fields.find(java::ArtifactsField); jars != job.fields.end() && !jars->second.producer.empty()) {
                UnlessHeld lock(mu_, held);
                if (auto at = javaJarsAt_.find(jars->second.producer); at != javaJarsAt_.end()) {
                    d.req.staged[StagedKey(jars->second.producer, std::string(java::ArtifactsDir) + "/")] = at->second;
                    d.req.staged[StagedKey(jars->second.producer, jars->second.text)] = at->second;
                }
            }
            // The by-name places of its tools' bin and lib artifacts (DSL-037).
            for (const auto& [t, tf] : d.req.tools) {
                for (const auto& [k, v] : tf.staged) d.req.staged[k] = v;
            }
            stageDirectories(job, d.req.staged);  // DSL-002
            if (job.kind == "cxx.link" || golang::UsesCgo(job) || rust::UsesCc(job)) d.req.syslibs = syslibs;  // DSL-018, GO-001, RUST-001
            // The system libraries described by a pkg-config module: their
            // cflags for compiles (and scans), their libs for links, and
            // both for the jobs of rule.cmake and rule.meson, whose import
            // jobs pass them to the jobs they create (PKGCONFIG-002), and
            // to the job that resolves a task's libraries from its
            // installed modules (CMAKE-001, MESON-001).
            if (UsesSyslibModules(job.kind) || ResolvesLibraries(job)) d.req.syslib_modules = job.kind == "cxx.link" ? syslibModules : syslibModuleHeaders;
            // The toolchain's files and the exported environment's outputs,
            // and the jobs that produce them (DSL-016).
            // A job Jolt runs itself runs no command, so neither reaches it.
            if (!cxx::RunsNoCommand(job.kind)) withToolchainAndEnv(d, cxx::IsPrimitive(job.kind) ? taskToolchain : std::nullopt, env);
            // An executable its command starts with that a toolchain from a
            // task built: that toolchain's, of this instance or of the
            // instance that built it (DSL-034).
            if (!cxx::RunsNoCommand(job.kind)) {
                withRunToolchains(d, job, [&](const std::string& p) -> std::optional<TaskToolchain> {
                    UnlessHeld lock(mu_, held);
                    auto it = declared_.find(p);
                    if (it == declared_.end() || it->second.instance == name) return taskToolchain;
                    auto in = instances_.find(it->second.instance);
                    return in == instances_.end() ? std::nullopt : in->second.task_toolchain;
                });
            }
            // A cxx.tidy job also runs the clang-tidy its export toolchain
            // names, which it reads (CXX-010 rules 9 and 11).
            if (job.kind == "cxx.tidy" && taskToolchain && taskToolchain->clang_tidy) d.producers.insert(taskToolchain->clang_tidy->producer);
            // In a configuration with a root, a job that runs a command runs
            // in its image, and reads the image's artifact (SANDBOX-008).
            if (!cxx::RunsNoCommand(job.kind)) withRoot(d, imageRoot);
            // A job that is declared as it was evaluated is the
            // evaluation's, in the storage of its jobs, which the task
            // instance's record holds too: 20,000 compiles aren't 20,000
            // copies of their fields. One that the session changes for its
            // declaration, below, is its own copy.
            const bool inStorage = storage && !storage->empty() && &jobs[k] >= storage->data() && &jobs[k] < storage->data() + storage->size();
            const bool coverageTools = taskToolchain && cxx::googletest::RunsProgram(job.kind) && job.fields.contains("coverage");
            if (inStorage && !plain && !coverageTools && !dsl::RunsPython(job) && job.kind != "go.modules" && job.kind != "npm.packages" && !toolDotnetSdk) {
                d.job = std::shared_ptr<const dsl::DeclaredJob>(storage, &jobs[k]);
                withSplitTools(d, *d.job, taskToolchain);  // CXX-015
            } else {
                auto declared = std::make_shared<dsl::DeclaredJob>(job);
                withCoverageTools(d, *declared, taskToolchain);  // COVERAGE-001
                withSplitTools(d, *declared, taskToolchain);     // CXX-015
                // A Python job's global config: the attributes its task
                // instance reads (DSL-025, DSL-006).
                if (dsl::RunsPython(*declared)) dsl::AddPythonConfig(*declared, configReads);
                // A go.modules job's proxy is the client's GOPROXY, which the
                // machine that runs it uses (GO-003 rule 2).
                if (job.kind == "go.modules") {
                    std::string goproxy = opts_.goproxy.value_or(os::Getenv("GOPROXY").str());
                    declared->fields["goproxy"] = dsl::Value::String(goproxy);
                }
                // An npm.packages job's registry is the client's
                // npm_config_registry (NODE-001 rule 4).
                if (job.kind == "npm.packages") {
                    std::string registry = opts_.npm_registry.value_or(os::Getenv("npm_config_registry").str());
                    declared->fields[node::RegistryField] = dsl::Value::String(registry);
                }
                if (toolDotnetSdk && !dotnet::UsesToolchain(*declared)) {
                    if (const dsl::Toolchain* dn = d.req.dotnet_config->DotnetToolchain()) withDotnetSdk(*declared, *dn, *toolDotnetSdk, true);
                }
                d.job = std::move(declared);
            }
            d.instance = name;
            d.index = first + k;
            d.creates = createsJobs(job);
            // A bill of materials reads the jobs its task declares before
            // it (SBOM-001).
            if (job.kind == "sbom") {
                record();
                planSbom(d, name);
            }
            if ((job.kind == "cxx.compile" || job.kind == "cxx.pch") && !inspect_ && !list_) {
                // One compile for each list: every compile whose candidates
                // are the shared list alone has the same one; one with
                // candidates of its own before it may not.
                const auto& shared = d.job->inputs.Tail();
                if (!shared.empty() && (d.job->inputs.size() - shared.size() != 1 || preparing.insert(shared.Id()).second)) prepare.emplace_back(d.job, d.req.workspace);
            }
            if (opts_.declared) opts_.declared(d.req.name);
            make(std::move(d));
        }
        record();
        // On a fiber of their own, while the instances that depend on this
        // one are evaluated: the compiles' lookups, which come once those
        // are, find them made.
        if (!prepare.empty() && executor_) {
            prepared_.Add(1);
            gopp::go([this, prepare = std::move(prepare)] {
                for (const auto& [job, workspace] : prepare) executor_->PrepareCandidates(*job, workspace);
                prepared_.Done();
            });
        }
    }

    // The jobs of a task instance that uses its kept fingerprints, declared
    // without what executing one needs (IDENT-005 rule 3): each has its
    // name, its place among its task instance's jobs and its fingerprint,
    // which is what a job that is looked up and found in the local cache
    // is asked for, and what the jobs that read its outputs are. What it
    // reads, where that is staged and what its command runs with are found
    // if it is executed after all (declareDeferredLocked): when the local
    // cache lost its artifact since its record was matched.
    void deferJobs(const std::string& name, std::shared_ptr<DeferredJobs> later, const InstanceFingerprints& kept) {
        const dsl::TaskDef& def = later->def;
        const std::vector<dsl::DeclaredJob>& jobs = *later->jobs;
        {
            std::lock_guard lock(*fpsMu_);
            for (const auto& j : kept.jobs) (*fps_)[j.id] = j.fingerprint;
        }
        using DeclaredNode = std::map<std::string, Declared>::node_type;
        std::vector<DeclaredNode> made;
        made.reserve(jobs.size());
        std::map<std::string, Declared> nodes;
        const std::string taskDir = parentPath(def.file), workspace = wsOf(def.file);
        for (std::size_t k = 0; k < jobs.size(); ++k) {
            const dsl::DeclaredJob& job = jobs[k];
            Declared d;
            d.req.name = std::format("{} {} {}", name, job.kind, job.outputs.empty() ? std::string() : job.outputs.front());
            d.req.task = def.name;
            d.req.instance = name;
            d.req.fingerprint_task = def.local;
            d.req.task_dir = taskDir;
            d.req.workspace = workspace;
            d.req.config = later->cfg;
            d.job = std::shared_ptr<const dsl::DeclaredJob>(later->jobs, &jobs[k]);  // an alias: it holds the vector
            d.instance = name;
            d.index = k;
            made.push_back(nodes.extract(nodes.insert_or_assign(job.id, std::move(d)).first));
        }
        std::lock_guard lock(mu_);
        Instance& inst = instances_.at(name);
        auto& ids = declaredOf_[name];
        if (inst.info.fingerprints.size() < jobs.size()) inst.info.fingerprints.resize(jobs.size());
        for (std::size_t k = 0; k < made.size(); ++k) {
            ids.insert(made[k].key());
            inst.info.fingerprints[k] = ident::Hex(kept.jobs[k].fingerprint);
            declared_.insert(std::move(made[k]));
        }
        inst.deferred = std::move(later);
    }

    // Whether a job of a task instance that uses its kept fingerprints is
    // declared as deferJobs declares it. Not one with after_failure, which
    // waits for the jobs it reads the outputs of; nor one that reads the
    // output of a job that creates jobs, or of a job one created: its
    // declaration changes when those jobs are created.
    bool defers(const std::vector<dsl::DeclaredJob>& jobs, const InstanceFingerprints& kept) {
        if (std::any_of(jobs.begin(), jobs.end(), [](const dsl::DeclaredJob& j) { return j.after_failure; })) return false;
        std::lock_guard lock(mu_);
        for (const KeptRead& r : kept.reads) {
            if (r.kind != KeptRead::Kind::producer) continue;
            auto d = declared_.find(r.what.substr(r.what.find('\n') + 1));
            if (d == declared_.end() || d->second.creates || !d->second.created_by.empty()) return false;
        }
        return true;
    }

    // Declares in full the jobs of a task instance whose declarations were
    // left for later (deferJobs), before one of them is executed or its
    // version is computed: nothing if they are, or never were left. Called
    // with mu_ held.
    void declareDeferredLocked(const std::string instance) {
        auto it = instances_.find(instance);
        if (it == instances_.end() || !it->second.deferred) return;
        const std::shared_ptr<DeferredJobs> d = std::move(it->second.deferred);
        it->second.deferred.reset();
        static const std::map<std::string, ToolFiles> none;
        declareJobsOf(instance, d->def, d->params, *d->cfg, d->jobs, *d->jobs, d->env, d->reads, none, none, d->staged, d->syslibs, d->syslib_modules,
                      d->syslib_module_headers, d->task_toolchain, d->seen_env, 0, /*held=*/true);
    }

    // A job that runs a command gets its task's toolchain from a task, for
    // a primitive, and the environment its task's dependencies export, and
    // reads the outputs of the jobs that produce them (DSL-016).
    static void withToolchainAndEnv(Declared& d, const std::optional<TaskToolchain>& taskToolchain, const std::vector<ExportedEnv>& env) {
        if (taskToolchain) {
            d.req.task_toolchain = taskToolchain;
            for (const auto* v : {&taskToolchain->cc, &taskToolchain->cxx, &taskToolchain->ar}) d.producers.insert(v->producer);
            if (taskToolchain->sysroot) d.producers.insert(taskToolchain->sysroot->producer);
            if (taskToolchain->link) d.producers.insert(taskToolchain->link->producer);
            if (taskToolchain->rc) d.producers.insert(taskToolchain->rc->producer);  // CXX-017
            for (const auto* list : {&taskToolchain->incpaths, &taskToolchain->libpaths}) {
                for (const auto& v : *list) d.producers.insert(v.producer);
            }
        }
        d.req.exported_env = env;
        for (const auto& x : env) {
            for (const auto& f : x.root_files) d.producers.insert(f.producer);
        }
    }

    // The producers of the executables a job's commands may start with: its
    // tools' programs, and the output its command, or a step of it, names
    // first (DSL-034 rule 1).
    static std::set<std::string> startedExecutables(const RunRequest& req, const dsl::DeclaredJob& job) {
        std::set<std::string> out;
        for (const auto& [name, tf] : req.tools) {
            if (tf.program && !tf.program->producer.empty()) out.insert(tf.program->producer);
            for (const auto& [prog, v] : tf.programs) {
                if (!v.producer.empty()) out.insert(v.producer);
            }
        }
        const dsl::ValuesView args(job.run);  // not made for it, if it is in runs (DSL-008)
        auto first = [&](std::size_t k) {
            if (k >= args.size()) return;
            for (const auto& seg : args[k].segments) {
                if (seg.kind == dsl::Segment::Kind::path && !seg.producer.empty()) out.insert(seg.producer);
            }
        };
        first(0);
        std::size_t from = 0;
        for (const auto& [step, count] : job.steps) {
            first(from);
            from += count;
        }
        return out;
    }

    // A job whose command may start with an executable that a gcc or clang
    // toolchain from a task built gets that toolchain's loader and run-time
    // library directories, and reads the toolchain artifact (DSL-034
    // rules 1 and 3). toolchainOf gives the toolchain of the instance of
    // the job that produced an executable.
    static void withRunToolchains(Declared& d, const dsl::DeclaredJob& job,
                                  const std::function<std::optional<TaskToolchain>(const std::string&)>& toolchainOf) {
        for (const auto& p : startedExecutables(d.req, job)) {
            std::optional<TaskToolchain> tt = toolchainOf(p);
            if (!tt || (tt->kind != "gcc" && tt->kind != "clang")) continue;
            RunToolchain rt;
            rt.task = tt->task;
            rt.cxx = tt->cxx;
            rt.sysroot = tt->sysroot;
            rt.runtime_libpaths = tt->runtime_libpaths;
            d.producers.insert(rt.cxx.producer);
            if (rt.sysroot) d.producers.insert(rt.sysroot->producer);
            for (const auto& v : rt.runtime_libpaths) d.producers.insert(v.producer);
            d.req.run_toolchains.insert_or_assign(p, std::move(rt));
        }
    }

    // A test job of a coverage configuration whose C/C++ toolchain is a
    // task's runs the coverage tools its export toolchain names, gcov, or
    // llvm_profdata and llvm_cov (COVERAGE-001 rule 4, DSL-016): the
    // placeholders of its command become those paths of the task's
    // outputs, which the job reads, so that a worker that runs it stages
    // them as it stages any other (DIST-001). A tool the export doesn't name
    // stays a placeholder, and the job fails naming it.
    static void withCoverageTools(Declared& d, dsl::DeclaredJob& job, const std::optional<TaskToolchain>& tt) {
        auto cov = job.fields.find("coverage");
        if (!tt || !cxx::googletest::RunsProgram(job.kind) || cov == job.fields.end() || !cov->second.b) return;
        const std::map<std::string, const std::optional<dsl::Value>*> tools = {
            {coverage::GcovPlaceholder, &tt->gcov}, {coverage::ProfdataPlaceholder, &tt->llvm_profdata}, {coverage::LlvmCovPlaceholder, &tt->llvm_cov}};
        for (auto& a : job.run.Mut()) {
            bool has = false;
            for (const auto& seg : a.segments) {
                auto it = tools.find(seg.text);
                has |= seg.kind == dsl::Segment::Kind::placeholder && it != tools.end() && it->second->has_value();
            }
            if (!has) continue;
            for (auto& seg : a.segments.Mut()) {
                auto it = tools.find(seg.text);
                if (seg.kind != dsl::Segment::Kind::placeholder || it == tools.end() || !it->second->has_value()) continue;
                const dsl::Value& tool = **it->second;
                seg = dsl::Segment{dsl::Segment::Kind::path, tool.text, tool.producer};
                d.producers.insert(tool.producer);
            }
        }
    }

    // A link that splits its program's debug information with a toolchain
    // from a task runs the objcopy, or dsymutil and strip, its export
    // toolchain names (CXX-015 rule 9, DSL-016): its command keeps their
    // placeholders, which the machine that runs it resolves in the staged
    // toolchain artifact, as it resolves cc, cxx and ar (DSL-016 rule
    // 12), and it reads the outputs of the jobs that produce them.
    static void withSplitTools(Declared& d, const dsl::DeclaredJob& job, const std::optional<TaskToolchain>& tt) {
        if (!tt || job.kind != "cxx.link") return;
        const std::map<std::string, const std::optional<dsl::Value>*> tools = {
            {cxx::ObjcopyPlaceholder, &tt->objcopy}, {cxx::DsymutilPlaceholder, &tt->dsymutil}, {cxx::StripPlaceholder, &tt->strip}};
        for (const auto& a : job.run) {
            for (const auto& seg : a.segments) {
                auto it = tools.find(seg.text);
                if (seg.kind == dsl::Segment::Kind::placeholder && it != tools.end() && it->second->has_value()) {
                    d.producers.insert((*it->second)->producer);
                }
            }
        }
    }

    // A job of a configuration with a root runs in its image, and reads the
    // image's artifact, whose job must have run before its fingerprint is
    // known (SANDBOX-008).
    static void withRoot(Declared& d, const std::optional<RootImage>& root) {
        d.req.root = root;
        if (!root) return;
        d.producers.insert(root->archive.producer);
        d.producers.insert(root->digest.producer);
    }

    // The jobs whose outputs a created job reads: the generated paths of its
    // inputs, its command and its fields, as a cmake.edge job's srcdir and
    // configure job's build directory (CMAKE-002).
    static void readsOutputsOf(Declared& d, const dsl::DeclaredJob& job) {
        for (const auto& in : job.inputs) {
            if (!in.producer.empty()) d.producers.insert(in.producer);
        }
        for (const auto& c : job.candidates) {  // IDENT-002
            if (!c.producer.empty()) d.producers.insert(c.producer);
        }
        for (const auto& a : dsl::ValuesView(job.run)) {
            for (const auto& seg : a.segments) {
                if (!seg.producer.empty()) d.producers.insert(seg.producer);
            }
        }
        for (const auto& [file, lines] : job.files) {
            for (const auto& l : lines) {
                for (const auto& seg : l.segments) {
                    if (!seg.producer.empty()) d.producers.insert(seg.producer);
                }
            }
        }
        std::function<void(const dsl::Value&)> field = [&](const dsl::Value& v) {
            if (v.kind == dsl::Value::Kind::path && !v.producer.empty()) d.producers.insert(v.producer);
            for (const auto& item : v.items) field(item);
        };
        for (const auto& [name, v] : job.fields) field(v);
    }

    // The jobs a job created when it ran or hit (ADR-0004), declared like
    // the jobs its task instance's rules declare, with fingerprints that
    // depend on those of the jobs whose outputs they read. A job that reads
    // the creating job's outputs as inputs reads, instead, every output of
    // the jobs it created, so that its fingerprint depends on theirs: as the
    // cmake.install job of rule.cmake's native mode reads the outputs of the
    // cmake.edge jobs its cmake.import job creates (CMAKE-002).
    JobError createJobs(const std::string& id) {
        RunRequest req;
        std::shared_ptr<const dsl::DeclaredJob> job;
        {
            std::lock_guard lock(mu_);
            const Declared& d = declared_.at(id);
            if (!d.creates || d.created) return std::nullopt;
            // A scan's compile is created with the others of its task, once
            // they are all known (CXX-006, createModuleCompiles).
            if (d.job->kind == "cxx.scan") return std::nullopt;
            req = d.req;
            job = d.job;
        }
        if (job->creates_for_each) return createForEach(id);  // DSL-031
        // jolt inspect reads the artifact without changing the local cache
        // (ENGINE-009).
        req.inspect = inspect_;
        ident::Digest fp;
        std::set<std::string> producers;
        {
            std::lock_guard lock(mu_);
            producers = declared_.at(id).producers;
        }
        {
            std::lock_guard lock(*fpsMu_);
            fp = fps_->at(id);
            // The artifacts of the jobs it read, which a list job of
            // rule.cmake.test or rule.meson.test reads (CMAKE-003 rule 3).
            for (const auto& p : producers) {
                if (auto it = fps_->find(p); it != fps_->end()) req.producers[p] = it->second;
            }
        }
        req.job = job.get();
        auto created = executor_->Created(req, fp);
        if (auto* e = std::get_if<std::string>(&created)) return *e;
        std::lock_guard lock(mu_);
        Declared& d = declared_.at(id);
        if (d.created) return std::nullopt;
        Instance& inst = instances_.at(d.instance);
        std::set<std::string> ids;
        std::vector<dsl::Value> outputs;
        const bool ninjaImport = d.job->kind == "ninja.import";  // NINJA-001
        NinjaCreated nc;
        std::vector<std::pair<std::size_t, dsl::Value>> ninjaFiles;
        for (auto& cj : std::get<std::vector<cmake::native::CreatedJob>>(created)) {
            for (const auto& [k, o] : cj.files) ninjaFiles.emplace_back(k, dsl::Value::Generated(cj.job.id, o));
            for (const auto& o : cj.job.outputs) nc.outputs.emplace(o, dsl::Value::Generated(cj.job.id, o));
            Declared x;
            x.req = d.req;
            x.req.name = std::format("{} {} {}", d.instance, cj.job.kind, cj.label);
            if (d.req.log_file) x.req.log_file = filepath::Join(parentPath(*d.req.log_file), encode(cj.job.kind + "-" + cj.label) + ".log").str();
            withToolchainAndEnv(x, inst.task_toolchain, inst.seen_env);
            withRoot(x, cxx::RunsNoCommand(cj.job.kind) ? std::nullopt : inst.image_root);  // SANDBOX-008
            // The toolchains that built the executables it starts, as the
            // creating job's (DSL-034).
            for (const auto& [exe, rt] : x.req.run_toolchains) {
                x.producers.insert(rt.cxx.producer);
                if (rt.sysroot) x.producers.insert(rt.sysroot->producer);
                for (const auto& v : rt.runtime_libpaths) x.producers.insert(v.producer);
            }
            // A test job of rule.cmake.test or rule.meson.test also reads,
            // for each imported job whose output it reads, that job's other
            // outputs and, recursively, the build files its edge reads
            // (CMAKE-003 rule 7, MESON-003 rule 7): a test program comes
            // with the shared libraries it links.
            if (cmake::testrun::IsTest(cj.job.kind)) withImportedInputsLocked(cj.job);
            readsOutputsOf(x, cj.job);
            // The files of the tools it runs, as the creating job's, such as
            // a googletest program's bin artifact (CXX-008).
            for (const auto& [tool, tf] : x.req.tools) {
                for (const auto& f : tf.files) {
                    if (!f.producer.empty()) x.producers.insert(f.producer);
                }
            }
            // The resources the task gives jobs of its kind (DSL-014).
            if (auto r = inst.created_resources.find(cj.job.kind); r != inst.created_resources.end()) cj.job.resources = r->second;
            else if (auto all = inst.created_resources.find(""); all != inst.created_resources.end()) cj.job.resources = all->second;
            // A test's own TIMEOUT or timeout, and PROCESSORS, over its
            // kind's (CMAKE-003 rule 5, MESON-003 rule 5).
            if (cmake::testrun::IsTest(cj.job.kind)) {
                if (auto t = cj.job.fields.find(cmake::testrun::TimeoutField); t != cj.job.fields.end() && t->second.i > 0) cj.job.resources.timeout = t->second.i;
                if (auto c = cj.job.fields.find(cmake::testrun::CpusField); c != cj.job.fields.end() && c->second.i > 0) cj.job.resources.cpus = c->second.i;
            }
            x.instance = d.instance;
            x.index = inst.info.jobs.size();
            x.creates = cxx::CreatesJobs(cj.job.kind);
            x.created_by = id;
            // A created job keeps going as the job that created it, as a
            // list job's test jobs (ENGINE-018 rule 9).
            cj.job.keep_going = d.job->keep_going;
            for (const auto& o : cj.job.outputs) outputs.push_back(dsl::Value::Generated(cj.job.id, o));
            ids.insert(cj.job.id);
            withCoverageTools(x, cj.job, inst.task_toolchain);  // COVERAGE-001
            inst.info.jobs.push_back(cj.job);
            x.job = std::make_shared<dsl::DeclaredJob>(std::move(cj.job));
            declaredOf_[x.instance].insert(x.job->id);
            declared_.insert_or_assign(x.job->id, std::move(x));
        }
        d.created = true;
        if (ninjaImport) {
            std::sort(ninjaFiles.begin(), ninjaFiles.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (auto& [k, v] : ninjaFiles) nc.files.push_back(std::move(v));
            nc.all = outputs;
            ninjaCreated_[id] = std::move(nc);
            ninjaRemapLocked(id, ids);
            return std::nullopt;
        }
        // A session artifact that holds an output of the creating job holds
        // the created jobs' outputs instead, but their coverage data
        // (COVERAGE-001): a list job's junit holds its test jobs' reports,
        // which an after_failure job gets after a failure (ENGINE-016 rule
        // 7, ENGINE-018 rule 5).
        for (auto& [art, fields] : inst.session) {
            for (auto& [f, v] : fields) {
                if (v.kind != dsl::Value::Kind::list) continue;
                if (std::none_of(v.items.begin(), v.items.end(), [&](const dsl::Value& item) { return item.producer == id; })) continue;
                std::vector<dsl::Value> items;
                for (const auto& item : v.items) {
                    if (item.producer != id) {
                        items.push_back(item);
                        continue;
                    }
                    for (const auto& o : outputs) {
                        if (!o.text.ends_with(".cov")) items.push_back(o);
                    }
                }
                v.items = std::move(items);
            }
        }
        for (auto& [other, o] : declared_) {
            if (!o.producers.contains(id) || ids.contains(other)) continue;
            auto reader = std::make_shared<dsl::DeclaredJob>(*o.job);
            std::vector<dsl::Value> inputs;
            // The listing of rule.cmake.test's or rule.meson.test's list job
            // that its report job keeps, which names the tests that got no
            // job (CMAKE-003 rule 9), stays.
            bool keeps = false;
            for (const auto& in : reader->inputs) {
                if (in.producer == id && cmake::testrun::IsList(d.job->kind) && in.text.ends_with(cmake::testrun::KeptListingExt)) {
                    inputs.push_back(in);
                    keeps = true;
                    continue;
                }
                if (in.producer == id) inputs.insert(inputs.end(), outputs.begin(), outputs.end());
                else inputs.push_back(in);
            }
            reader->inputs = std::move(inputs);
            // So do its fields, such as cmake.install's imported, which name
            // no job that isn't one of its producers then: a worker stages
            // what a description's values name (DIST-001).
            for (auto& [name, v] : reader->fields) {
                if (v.kind != dsl::Value::Kind::list) continue;
                std::vector<dsl::Value> items;
                for (const auto& item : v.items) {
                    if (item.producer == id) items.insert(items.end(), outputs.begin(), outputs.end());
                    else items.push_back(item);
                }
                v.items = std::move(items);
            }
            o.job = std::move(reader);
            if (!keeps) o.producers.erase(id);
            o.producers.insert(ids.begin(), ids.end());
        }
        return std::nullopt;
    }

    // ---- for each over outputs("<dir>/<pattern>") (DSL-031)

    // Whether a declared job creates jobs when it runs (ADR-0004): of a
    // builtin creating kind, or the creating job of a for each over
    // outputs("<dir>/<pattern>") (DSL-031 rule 11).
    static bool createsJobs(const dsl::DeclaredJob& j) { return j.creates_for_each || cxx::CreatesJobs(j.kind); }

    // Whether a job's outputs stand for those of the jobs it creates, which
    // a builtin creating job's do: a for each's creating job keeps its own
    // (DSL-031 rule 3).
    static bool standsForCreated(const Declared& d) { return d.creates && !(d.job && d.job->creates_for_each); }

    // The outputs of the jobs each for each's creating job created, by its
    // id (DSL-031 rule 10). Under mu_.
    std::map<std::string, std::vector<dsl::Value>> forEachCreated_;

    // What a path that outputs(<ext>) gave for the outputs of a for each's
    // jobs stands for, once they are created: those of their outputs with
    // that extension. Called with mu_ held.
    std::optional<std::vector<dsl::Value>> createdExpandLocked(const dsl::Value& v) const {
        std::string ext;
        if (!dsl::IsCreatedOutputs(v, &ext)) return std::nullopt;
        auto it = forEachCreated_.find(v.producer);
        if (it == forEachCreated_.end()) return std::nullopt;
        std::vector<dsl::Value> out;
        for (const auto& o : it->second) {
            if (o.text.ends_with(ext)) out.push_back(o);
        }
        return out;
    }

    static bool holdsCreated(const dsl::Value& v) {
        if (dsl::IsCreatedOutputs(v)) return true;
        for (const auto& item : v.items) {
            if (holdsCreated(item)) return true;
        }
        for (const auto& [k, item] : v.entries) {
            if (holdsCreated(item)) return true;
        }
        return false;
    }

    // A job without the paths that stand for the outputs of jobs a for each
    // didn't create, in its inputs, fields, arguments and ${tmp} files.
    static std::shared_ptr<const dsl::DeclaredJob> withoutCreatedOutputs(const std::shared_ptr<const dsl::DeclaredJob>& job) {
        auto isArg = [](const dsl::Value& a) {
            return a.segments.size() == 1 && a.segments[0].kind == dsl::Segment::Kind::path &&
                   dsl::IsCreatedOutputs(dsl::Value::Generated(a.segments[0].producer, a.segments[0].text));
        };
        const dsl::ValuesView args(job->run);  // not made for it, if it is in runs (DSL-008)
        bool any = std::any_of(job->inputs.begin(), job->inputs.end(), [](const dsl::Value& v) { return dsl::IsCreatedOutputs(v); }) ||
                   std::any_of(args.begin(), args.end(), isArg) ||
                   std::any_of(job->fields.begin(), job->fields.end(), [](const auto& f) { return holdsCreated(f.second); });
        for (const auto& [n, lines] : job->files) any = any || std::any_of(lines.begin(), lines.end(), isArg);
        if (!any) return job;
        auto out = std::make_shared<dsl::DeclaredJob>(*job);
        std::vector<dsl::Value> inputs;
        for (const auto& v : out->inputs) {
            if (!dsl::IsCreatedOutputs(v)) inputs.push_back(v);
        }
        out->inputs = dsl::ValueList(std::move(inputs));
        std::vector<dsl::Value> run;
        for (const auto& a : out->run) {
            if (!isArg(a)) run.push_back(a);
        }
        out->run = dsl::CowVector<dsl::Value>(std::move(run));
        for (auto& [n, lines] : out->files) std::erase_if(lines, isArg);
        std::function<void(dsl::Value&)> strip = [&](dsl::Value& v) {
            if (!holdsCreated(v)) return;
            std::vector<dsl::Value> items;
            for (const auto& item : v.items) {
                if (dsl::IsCreatedOutputs(item)) continue;
                dsl::Value copy = item;
                strip(copy);
                items.push_back(std::move(copy));
            }
            v.items = std::move(items);
            for (auto& [k, item] : v.entries.Mut()) strip(item);
        };
        for (auto& [f, v] : out->fields) strip(v);
        return out;
    }

    // An argument, or a line of a ${tmp} file, that is such a path.
    std::optional<std::vector<dsl::Value>> createdExpandArgLocked(const dsl::Value& a) const {
        if (a.segments.size() != 1 || a.segments[0].kind != dsl::Segment::Kind::path) return std::nullopt;
        auto x = createdExpandLocked(dsl::Value::Generated(a.segments[0].producer, a.segments[0].text));
        if (!x) return std::nullopt;
        std::vector<dsl::Value> out;
        for (const auto& v : *x) {
            dsl::Value arg = a;
            arg.segments.Mut()[0] = dsl::Segment{dsl::Segment::Kind::path, v.text, v.producer};
            out.push_back(std::move(arg));
        }
        return out;
    }

    // A value with those paths replaced by what they stand for, in lists,
    // maps and arguments. Whether it changed. Called with mu_ held.
    bool createdRemapValueLocked(dsl::Value& v) const {
        if (!holdsCreated(v)) return false;
        bool changed = false;
        if (!v.items.empty()) {
            std::vector<dsl::Value> items;
            for (const auto& item : v.items) {
                if (auto x = createdExpandLocked(item)) {
                    items.insert(items.end(), x->begin(), x->end());
                    changed = true;
                    continue;
                }
                dsl::Value copy = item;
                if (createdRemapValueLocked(copy)) changed = true;
                items.push_back(std::move(copy));
            }
            if (changed) v.items = std::move(items);
        }
        if (!v.entries.empty()) {
            for (auto& [k, item] : v.entries.Mut()) changed = createdRemapValueLocked(item) || changed;
        }
        return changed;
    }

    // A list of arguments, or of lines, with such arguments replaced.
    bool createdRemapArgsLocked(std::vector<dsl::Value>& args) const {
        bool changed = false;
        std::vector<dsl::Value> out;
        for (const auto& a : args) {
            if (auto x = createdExpandArgLocked(a)) {
                out.insert(out.end(), x->begin(), x->end());
                changed = true;
            } else {
                out.push_back(a);
            }
        }
        if (changed) args = std::move(out);
        return changed;
    }

    // The paths of the files the creating job's artifact holds, relative to
    // its ${out}: from the local cache, or, when it ran on a worker and
    // isn't there, the names the shared cache has for it, without their
    // content (DSL-031 rule 6).
    std::variant<std::vector<std::string>, std::string> artifactPaths(const ident::Digest& fp, const std::string& name) {
        std::vector<std::string> out;
        const std::string hex = ident::Hex(fp);
        if (!inspect_ || cache_->Contains(hex)) {
            auto a = cache_->Read(hex, false);
            if (auto* art = std::get_if<cache::Artifact>(&a)) {
                for (const auto& f : art->files) {
                    if (!f.IsDirectory()) out.push_back(f.path);
                }
                return out;
            }
        }
        if (inspect_) return std::format("{}: its artifact isn't in the local cache", name);
        if (shared_ && shared_->client()) {
            auto got = shared_->client()->GetArtifact(fp);
            if (auto* a = std::get_if<cache::SharedArtifact>(&got)) {
                for (const auto& f : a->files) {
                    if (!f.IsDirectory()) out.push_back(f.path);
                }
                return out;
            }
            if (auto* e = std::get_if<cache::CallError>(&got)) return std::format("{}: its artifact {} can't be read: {}", name, hex, e->String());
        }
        return std::format("{}: its artifact {} isn't in the local cache", name, hex);
    }

    // Once the creating job id of for each blocks over
    // outputs("<dir>/<pattern>") has run or hit, the jobs their bodies
    // declare for the files it wrote, declared as its task instance's
    // other jobs (DSL-031 rules 3 to 6): the jobs that read the outputs
    // they stand for read theirs then, and the task's artifacts hold them
    // (rule 10). An error fails the creating job.
    JobError createForEach(const std::string& id) {
        std::string instance, name;
        std::shared_ptr<ForEachCreation> fe;
        {
            std::lock_guard lock(mu_);
            const Declared& d = declared_.at(id);
            if (d.created) return std::nullopt;
            instance = d.instance;
            name = d.req.name;
            fe = instances_.at(instance).for_each;
        }
        if (!fe) return std::format("{}: its task instance has no for each over outputs()", name);
        ident::Digest fp;
        {
            std::lock_guard lock(*fpsMu_);
            fp = fps_->at(id);
        }
        auto paths = artifactPaths(fp, name);
        if (auto* e = std::get_if<std::string>(&paths)) return *e;
        dsl::TaskEvaluation te;
        for (std::size_t k = 0; k < fe->creating.size(); ++k) {
            const dsl::CreatingForEach& f = fe->creating[k];
            if (f.creating != id) continue;
            auto files = dsl::CreatedFiles(f, std::get<std::vector<std::string>>(paths));  // rule 8
            if (auto* e = std::get_if<std::string>(&files)) return std::format("{}: {}", name, *e);
            auto made = fe->create(k, std::get<std::vector<std::string>>(files));
            if (auto* e = std::get_if<dsl::Error>(&made)) return std::format("{}: {}", name, e->String());  // rule 7
            for (auto& j : std::get<std::vector<dsl::DeclaredJob>>(made)) te.jobs.push_back(std::move(j));
        }
        // What the task's declared jobs got: its configuration's
        // toolchains, its tools' programs and the programs its googletest
        // jobs run (DSL-031 rule 5).
        if (auto e = useToolchains(instance, fe->def, *fe->cfg, te, fe->from_tasks)) return std::format("{}: {}", name, *e);
        if (auto e = checkToolUses(te, fe->tools, fe->tool_refs)) return std::format("{}: {}", name, *e);
        std::map<std::string, ToolFiles> programs = fe->programs;
        if (auto e = googletestPrograms(instance, fe->def, fe->params, *fe->cfg, te.jobs, fe->exports, fe->deps, programs)) {
            return std::format("{}: {}", name, *e);
        }
        std::size_t first = 0;
        {
            std::lock_guard lock(mu_);
            if (declared_.at(id).created) return std::nullopt;
            Instance& inst = instances_.at(instance);
            // Two jobs of the task instance that declare the same output
            // (rule 9).
            if (auto e = dsl::SameOutput(inst.info.jobs, te.jobs)) return std::format("{}: {}", name, *e);
            first = inst.info.jobs.size();
            for (const auto& j : te.jobs) inst.info.jobs.push_back(j);
        }
        te.env = fe->env;
        declareToolchainJobs(instance, *fe->cfg, te);
        declareJobs(instance, fe->def, fe->params, *fe->cfg, te, fe->reads, fe->tools, programs, fe->staged, fe->syslibs, fe->syslib_modules,
                    fe->syslib_module_headers, fe->task_toolchain, fe->seen_env, first);
        std::lock_guard lock(mu_);
        Declared& d = declared_.at(id);
        if (d.created) return std::nullopt;
        std::set<std::string> ids;
        std::vector<dsl::Value> outputs;
        for (const auto& j : te.jobs) {
            declared_.at(j.id).created_by = id;
            ids.insert(j.id);
            for (const auto& o : j.outputs) outputs.push_back(dsl::Value::Generated(j.id, o));
        }
        d.created = true;
        forEachCreated_[id] = outputs;
        // The artifacts, of its task instance and of those that see them,
        // hold the created jobs' outputs (rule 10).
        for (auto& [n, inst] : instances_) {
            for (auto* arts : {&inst.exports, &inst.visible, &inst.session}) {
                for (auto& [art, fields] : *arts) {
                    for (auto& [f, v] : fields) createdRemapValueLocked(v);
                }
            }
        }
        // Where its artifacts' files are staged for the tasks that require
        // it: below the artifact's directory, at their paths.
        Instance& own = instances_.at(instance);
        std::vector<std::pair<std::string, std::string>> rekeyed;
        for (const auto& [key, origin] : own.own_origins) {
            auto nl = key.find('\n');
            if (nl == std::string::npos || key.substr(0, nl) != id) continue;
            const std::string text = key.substr(nl + 1);
            auto x = createdExpandLocked(dsl::Value::Generated(id, text));
            if (!x || !origin.ends_with(text)) continue;
            const std::string prefix = origin.substr(0, origin.size() - text.size());
            for (const auto& v : *x) rekeyed.emplace_back(StagedKey(v.producer, v.text), prefix + v.text);
        }
        for (const auto& [k, o] : rekeyed) own.own_origins.emplace(k, o);
        if (!rekeyed.empty()) renameOriginsLocked(own);
        // The jobs that read what those paths stand for read the created
        // jobs' outputs, and wait for those jobs; those that read none of
        // the creating job's own outputs no longer read it.
        for (auto& [other, o] : declared_) {
            if (!o.producers.contains(id) || ids.contains(other) || other == id) continue;
            auto reader = std::make_shared<dsl::DeclaredJob>(*o.job);
            bool changed = false;
            {
                dsl::Value list = dsl::Value::List(std::vector<dsl::Value>(reader->inputs.begin(), reader->inputs.end()));
                if (createdRemapValueLocked(list)) {
                    reader->inputs = std::vector<dsl::Value>(list.items.begin(), list.items.end());
                    changed = true;
                }
            }
            for (auto& [f, v] : reader->fields) changed = createdRemapValueLocked(v) || changed;
            {
                std::vector<dsl::Value> run(reader->run.begin(), reader->run.end());
                if (createdRemapArgsLocked(run)) {
                    reader->run = dsl::CowVector<dsl::Value>(std::move(run));
                    changed = true;
                }
            }
            for (auto& [f, lines] : reader->files) changed = createdRemapArgsLocked(lines) || changed;
            if (!changed) continue;
            for (const auto& [k, origin] : rekeyed) {
                if (!o.req.staged.contains(k)) o.req.staged[k] = origin;
            }
            o.job = std::move(reader);
            Declared reads;
            readsOutputsOf(reads, *o.job);
            if (!reads.producers.contains(id)) o.producers.erase(id);
            readsOutputsOf(o, *o.job);
        }
        return std::nullopt;
    }

    // Adds to a created test job's inputs what the imported jobs whose
    // outputs it reads read in turn (CMAKE-003 rule 7). Called with mu_ held.
    void withImportedInputsLocked(dsl::DeclaredJob& job) {
        std::vector<dsl::Value> inputs(job.inputs.begin(), job.inputs.end());
        std::unordered_set<dsl::Value, dsl::ValueHash> have(inputs.begin(), inputs.end());
        std::set<std::string> visited;
        std::vector<std::string> todo;
        for (const auto& in : inputs) {
            if (!in.producer.empty()) todo.push_back(in.producer);
        }
        while (!todo.empty()) {
            std::string p = std::move(todo.back());
            todo.pop_back();
            if (!visited.insert(p).second) continue;
            auto it = declared_.find(p);
            if (it == declared_.end() || !it->second.job || !cmake::native::IsEdge(it->second.job->kind)) continue;
            const dsl::DeclaredJob& e = *it->second.job;
            auto add = [&](const dsl::Value& v) {
                if (have.insert(v).second) inputs.push_back(v);
            };
            for (const auto& o : e.outputs) add(dsl::Value::Generated(e.id, o));
            const dsl::Value* configured = nullptr;
            if (auto c = e.fields.find("configured"); c != e.fields.end()) configured = &c->second;
            for (const auto& in : e.inputs) {
                if (in.producer.empty()) continue;
                // Build files: the configure job's, and other imported jobs'.
                if (configured && in.producer == configured->producer) {
                    add(in);
                    continue;
                }
                auto pj = declared_.find(in.producer);
                if (pj != declared_.end() && pj->second.job && cmake::native::IsEdge(pj->second.job->kind)) {
                    add(in);
                    todo.push_back(in.producer);
                }
            }
        }
        job.inputs = dsl::ValueList(std::move(inputs));
    }

    // What the outputs of rule.ninja's import job stand for once it has
    // created its jobs (NINJA-001 rule 12): ninja.files the targets' files,
    // in order; a path below build/ the output of the job that writes it, or
    // for a directory, the outputs below it; ninja.edges every output.
    struct NinjaCreated {
        std::vector<dsl::Value> files;
        std::map<std::string, dsl::Value> outputs;
        std::vector<dsl::Value> all;
    };
    std::map<std::string, NinjaCreated> ninjaCreated_;

    // The values a path stands for, if it is an output of an import job of
    // rule.ninja that has created its jobs. Called with mu_ held.
    std::optional<std::vector<dsl::Value>> ninjaExpandLocked(const dsl::Value& v) const {
        if (v.kind != dsl::Value::Kind::path || v.producer.empty()) return std::nullopt;
        auto it = ninjaCreated_.find(v.producer);
        if (it == ninjaCreated_.end()) return std::nullopt;
        const NinjaCreated& nc = it->second;
        if (v.text == ninja::FilesOutput) return nc.files;
        if (v.text == ninja::EdgesFile) return nc.all;
        if (auto o = nc.outputs.find(v.text); o != nc.outputs.end()) return std::vector<dsl::Value>{o->second};
        const std::string dir = v.text.empty() || v.text.ends_with("/") ? v.text : v.text + "/";
        std::vector<dsl::Value> out;
        for (const auto& o : nc.all) {
            if (o.text.starts_with(dir)) out.push_back(o);
        }
        return out;
    }

    // A value with the paths of the import jobs' outputs replaced by what
    // they stand for: in a list, each by all of them; elsewhere, a file by
    // the output of the job that writes it. Called with mu_ held.
    void ninjaRemapValueLocked(dsl::Value& v) const {
        if (v.kind == dsl::Value::Kind::path) {
            if (auto x = ninjaExpandLocked(v); x && x->size() == 1) v = x->front();
        }
        if (!v.items.empty()) {
            std::vector<dsl::Value> items;
            bool changed = false;
            for (const auto& item : v.items) {
                if (auto x = ninjaExpandLocked(item)) {
                    items.insert(items.end(), x->begin(), x->end());
                    changed = true;
                    continue;
                }
                dsl::Value copy = item;
                ninjaRemapValueLocked(copy);
                items.push_back(std::move(copy));
            }
            if (changed) v.items = std::move(items);
            else {
                for (auto& item : v.items.Mut()) ninjaRemapValueLocked(item);
            }
        }
        if (!v.entries.empty()) {
            for (auto& [k, item] : v.entries.Mut()) ninjaRemapValueLocked(item);
        }
        if (!v.segments.empty()) {
            for (auto& seg : v.segments.Mut()) {
                if (seg.kind != dsl::Segment::Kind::path) continue;
                if (auto x = ninjaExpandLocked(dsl::Value::Generated(seg.producer, seg.text)); x && x->size() == 1) {
                    seg.producer = x->front().producer;
                    seg.text = x->front().text;
                }
            }
        }
    }

    // Once rule.ninja's import job id has created the jobs ids: the task
    // instance's artifacts and the jobs that read its outputs read theirs
    // instead, where they are staged too (NINJA-001 rule 12). Called with
    // mu_ held.
    void ninjaRemapLocked(const std::string& id, const std::set<std::string>& ids) {
        const Declared& d = declared_.at(id);
        Instance& inst = instances_.at(d.instance);
        for (auto* arts : {&inst.exports, &inst.visible, &inst.session}) {
            for (auto& [art, fields] : *arts) {
                for (auto& [f, v] : fields) ninjaRemapValueLocked(v);
            }
        }
        // Where its artifacts' files are staged: a generated path at its
        // text, below the artifact's directory.
        std::vector<std::pair<std::string, std::pair<std::string, std::string>>> rekeyed;  // old key, new key, origin
        for (const auto& [key, origin] : inst.own_origins) {
            auto nl = key.find('\n');
            if (nl == std::string::npos || key.substr(0, nl) != id) continue;
            const std::string text = key.substr(nl + 1);
            auto x = ninjaExpandLocked(dsl::Value::Generated(id, text));
            if (!x || !origin.ends_with(text)) continue;
            const std::string prefix = origin.substr(0, origin.size() - text.size());
            for (const auto& v : *x) rekeyed.push_back({key, {StagedKey(v.producer, v.text), prefix + v.text}});
        }
        for (const auto& [old, nk] : rekeyed) inst.own_origins.emplace(nk.first, nk.second);
        if (!rekeyed.empty()) renameOriginsLocked(inst);
        for (auto& [other, o] : declared_) {
            if (!o.producers.contains(id) || ids.contains(other)) continue;
            auto reader = std::make_shared<dsl::DeclaredJob>(*o.job);
            {
                dsl::Value list = dsl::Value::List(std::vector<dsl::Value>(reader->inputs.begin(), reader->inputs.end()));
                ninjaRemapValueLocked(list);
                reader->inputs = std::vector<dsl::Value>(list.items.begin(), list.items.end());
            }
            for (auto& [f, v] : reader->fields) ninjaRemapValueLocked(v);
            for (auto& a : reader->run.Mut()) ninjaRemapValueLocked(a);
            for (auto& [f, lines] : reader->files) {
                for (auto& l : lines) ninjaRemapValueLocked(l);
            }
            for (const auto& [old, nk] : rekeyed) {
                if (auto st = o.req.staged.find(old); st != o.req.staged.end() && !o.req.staged.contains(nk.first)) o.req.staged[nk.first] = nk.second;
            }
            o.job = std::move(reader);
            o.producers.erase(id);
            readsOutputsOf(o, *o.job);
        }
    }

    // Adds the declared job to the build if it isn't there yet, after the
    // jobs whose outputs it reads, which become needed too (ENGINE-004).
    // Called with mu_ held.
    JobId need(const std::string& id) {
        Declared& d = declared_.at(id);
        // A job that publishes nothing is never looked up: it runs in every
        // build that needs it (DOCKER-003).
        if (!d.engine) d.engine = oci::NeverCached(d.job->kind) ? addExecute(id) : addLookup(id, {});
        return *d.engine;
    }

    // What a job that reads the outputs of a job that creates jobs waits
    // for, before its fingerprint is known (ADR-0004): the creating job,
    // which creates its jobs when it has run or hit; for a cxx.scan job, the
    // job that creates the compiles of its task instance (CXX-006). Called
    // with mu_ held.
    JobId needCreated(const std::string& id) {
        Declared& d = declared_.at(id);
        if (d.creates && !d.created && d.job->kind == "cxx.scan") return modulesJob(d.instance);
        return need(id);
    }

    // The job that creates the compiles of a task instance with
    // cxx.modules = true (CXX-006), after its scan jobs and the jobs that
    // create the compiles of the dependencies whose modules artifacts it
    // sees, so that a compile can wait for the compiles that provide the
    // modules it imports and for nothing else. Called with mu_ held.
    JobId modulesJob(const std::string& name) {
        Instance& inst = instances_.at(name);
        if (inst.modules_job) return *inst.modules_job;
        std::vector<JobId> deps;
        for (const auto& id : scansOf(name)) deps.push_back(need(id));
        std::set<std::string> providers;
        for (const auto& v : inst.seen_modules) {
            auto it = declared_.find(v.producer);
            if (it != declared_.end() && it->second.instance != name) providers.insert(it->second.instance);
        }
        for (const auto& p : providers) deps.push_back(modulesJob(p));
        JobId j = build_.Add(JobSpec{"modules", name, std::move(deps), [this, name](JobContext&) -> JobError { return createModuleCompiles(name); }});
        instances_.at(name).modules_job = j;
        return j;
    }

    // What the jobs of a configuration with a root wait for before their
    // lookups (SANDBOX-008): the job of the root task's image, and its
    // artifact in the local cache, from the shared cache if only that has
    // it (with --remote), so that the image's digest, which their
    // fingerprints cover, can be read and the image unpacked. Called with
    // mu_ held.
    JobId rootJob(const std::string& producer) {
        if (auto it = rootJobs_.find(producer); it != rootJobs_.end()) return it->second;
        const std::string name = declared_.at(producer).req.name;
        JobId j = build_.Add(JobSpec{"root", name, {need(producer)}, [this, producer, name](JobContext& ctx) -> JobError {
            auto fp = fingerprintOf(producer);
            if (fp.cancelled) {
                ctx.Cancel();
                return std::nullopt;
            }
            if (fp.error) return fp.error;
            if (!fp.fingerprint) return std::nullopt;  // known once it has run: the jobs in the image wait for it then
            if (cache_->Contains(ident::Hex(*fp.fingerprint)) || (shared_ && shared_->Fetch(*fp.fingerprint, name, stopCtx_.first))) return std::nullopt;
            if (stopping_) {
                ctx.Cancel();
                return std::nullopt;
            }
            std::lock_guard lock(mu_);
            return std::format("{}: its image isn't in the local cache or the shared cache", declared_.at(producer).req.name);
        }});
        rootJobs_.emplace(producer, j);
        return j;
    }

    // The ids of the jobs declared for a task instance, in the order of
    // declared_. Called with mu_ held.
    const std::set<std::string>& declaredOf(const std::string& name) const {
        static const std::set<std::string> none;
        auto it = declaredOf_.find(name);
        return it == declaredOf_.end() ? none : it->second;
    }

    // The cxx.scan jobs a task instance's rules declared, in their order.
    // Called with mu_ held.
    std::vector<std::string> scansOf(const std::string& name) {
        std::vector<std::pair<std::size_t, std::string>> found;
        for (const auto& id : declaredOf(name)) {
            const Declared& d = declared_.at(id);
            if (d.job->kind == "cxx.scan") found.emplace_back(d.index, id);
        }
        std::sort(found.begin(), found.end());
        std::vector<std::string> out;
        for (auto& [k, id] : found) out.push_back(std::move(id));
        return out;
    }

    // A file of a job's artifact in the local cache, under fingerprint fp;
    // nothing, with why in error, if it can't be read.
    std::optional<std::string> readOutput(const ident::Digest& fp, const std::string& path, std::string& error) {
        if (inspect_) {
            // Read where the cache keeps it, neither counted as a use nor
            // checked: jolt inspect changes nothing in the local cache
            // (ENGINE-009 rules 15 and 16).
            if (!cache_->Contains(ident::Hex(fp))) {
                error = "its artifact isn't in the local cache";
                return std::nullopt;
            }
            auto text = readFile(filepath::Join(cache_->FilesDir(ident::Hex(fp)), path).str());
            if (!text) error = std::format("can't read {} of its artifact", path);
            return text;
        }
        static std::atomic<std::uint64_t> seq{0};
        std::string file =
            filepath::Join(cache_->Dir(), "jobs", std::format("{}-{:x}-{}.read", ident::Hex(fp).substr(0, 16), std::random_device{}(), seq++)).str();
        os::MkdirAll(filepath::Dir(file), 0777);
        if (auto e = cache_->ExtractFile(ident::Hex(fp), path, file)) {
            error = *e;
            return std::nullopt;
        }
        auto text = readFile(file);
        os::Remove(file);
        if (!text) error = std::format("can't read {}", file);
        return text;
    }

    // Creates the compile of each source a task instance's cxx.scan jobs
    // scanned (CXX-006), from their scan results and those of the modules
    // artifacts it sees: each waits for the compiles that provide the
    // modules it imports, directly or through the modules those import, and
    // gets their BMIs. Two providers of a module and an import cycle fail
    // it; an unknown module, or one built with another cxx.std, fails the
    // importing source's compile. An archive or link that reads a scan
    // result reads its source's object instead.
    JobError createModuleCompiles(const std::string& name) {
        namespace mod = cxx::modules;
        struct Own {
            std::string id;
            RunRequest req;
            std::shared_ptr<const dsl::DeclaredJob> job;
            ident::Digest fp{};
        };
        std::vector<Own> own;
        std::vector<mod::Unit> units;
        std::vector<std::pair<std::string, std::string>> theirs;  // compile and BMI of each unit of a dependency
        std::vector<dsl::Value> theirSources;                     // the source of each unit of a dependency
        {
            std::lock_guard lock(mu_);
            for (const auto& id : scansOf(name)) {
                const Declared& d = declared_.at(id);
                own.push_back(Own{id, d.req, d.job, {}});
            }
            std::set<std::string> seen;
            for (const auto& v : instances_.at(name).seen_modules) {
                auto it = declared_.find(v.producer);
                if (it == declared_.end() || !seen.insert(v.producer).second) continue;
                const auto& mu = instances_.at(it->second.instance).module_units;
                auto u = mu.find(v.producer);
                if (u == mu.end()) continue;
                mod::Unit x = u->second.unit;
                x.own = false;
                units.push_back(std::move(x));
                theirs.emplace_back(u->second.compile, u->second.bmi);
                theirSources.push_back(it->second.job->inputs.empty() ? dsl::Value() : it->second.job->inputs.front());
            }
        }
        {
            std::lock_guard lock(*fpsMu_);
            for (auto& o : own) o.fp = fps_->at(o.id);
        }
        std::vector<mod::Unit> ownUnits;
        for (const auto& o : own) {
            std::string why;
            auto text = readOutput(o.fp, o.job->outputs.front(), why);
            if (!text) return std::format("{}: its scan result can't be read: {}", o.req.name, why);
            auto parsed = mod::ParseP1689(*text);
            if (auto* e = std::get_if<std::string>(&parsed)) return std::format("{}: its scan result {} can't be read: {}", o.req.name, o.job->outputs.front(), *e);
            mod::Unit u;
            u.source = o.job->fields.at("source").text;
            u.task = o.req.task;
            u.std = o.job->fields.contains("std") ? o.job->fields.at("std").Plain() : std::string();
            u.own = true;
            u.scan = std::get<mod::ScanResult>(parsed);
            ownUnits.push_back(std::move(u));
        }
        units.insert(units.begin(), ownUnits.begin(), ownUnits.end());
        auto resolved = mod::Resolve(units);
        if (auto* e = std::get_if<std::string>(&resolved)) return std::format("{}: {}", name, *e);
        const auto& compiles = std::get<std::vector<mod::Compile>>(resolved);

        std::lock_guard lock(mu_);
        Instance& inst = instances_.at(name);
        // The compile and BMI of each unit, own ones first.
        std::vector<std::pair<std::string, std::string>> made;
        for (std::size_t k = 0; k < own.size(); ++k) {
            const auto& u = units[k];
            std::string toolchain = own[k].req.config->attrs.at("toolchain").Plain();
            made.emplace_back(own[k].id + ".compile", u.scan.provides ? mod::BmiName(*u.scan.provides, toolchain) : std::string());
        }
        made.insert(made.end(), theirs.begin(), theirs.end());
        std::map<std::string, std::pair<std::string, std::string>> replaced;  // scan result -> object, by StagedKey
        std::set<std::string> scans, created;
        for (std::size_t k = 0; k < own.size(); ++k) {
            const Own& o = own[k];
            Declared& d = declared_.at(o.id);
            if (d.created) return std::nullopt;
            const dsl::DeclaredJob& scan = *o.job;
            cxx::ModuleUse use;
            use.provides = units[k].scan.provides;
            for (std::size_t i : compiles[k].imports) {
                use.imports.push_back(cxx::ModuleUse::Import{*units[i].scan.provides, dsl::Value::Generated(made[i].first, made[i].second)});
            }
            cxx::Context ctx;
            ctx.toolchain = o.req.config->attrs.at("toolchain").Plain();
            ctx.target_os = o.req.config->attrs.at("os").Plain();
            ctx.task_name = o.req.task;
            ctx.task_dir = o.req.task_dir;
            ctx.config_name = o.req.config->name;
            // The scan's inputs are its source and the candidate headers,
            // which the task's compiles share: the list itself, not a copy.
            ctx.candidate_headers =
                scan.inputs.Head().size() == 1 && !scan.inputs.Tail().empty()
                    ? cxx::CandidateHeaders(scan.inputs.Tail())
                    : cxx::CandidateHeaders(std::vector<dsl::Value>(scan.inputs.begin() + (scan.inputs.empty() ? 0 : 1), scan.inputs.end()));
            for (const auto& a : scan.run) {
                for (const auto& seg : a.segments) {
                    if (seg.kind == dsl::Segment::Kind::placeholder && seg.text == "toolchain.sysroot") ctx.sysroot = true;
                }
            }
            auto cmd = cxx::ModuleCompile(scan.fields, ctx, use);
            if (auto* e = std::get_if<std::string>(&cmd)) return std::format("{}: {}", o.req.name, *e);
            auto& c = std::get<cxx::Command>(cmd);
            dsl::DeclaredJob cj;
            cj.id = made[k].first;
            cj.kind = "cxx.compile";
            cj.rule = scan.rule;
            cj.file = scan.file;
            cj.pos = scan.pos;
            cj.inputs = std::move(c.inputs);
            // The sources of the units it imports, at their paths in the
            // workspace: with debug information clang checks that each
            // exists, though its BMI embeds it. Their BMIs change with them,
            // so they never make it miss more often (CXX-006 rule 5). A
            // generated one is at a path of its producer's sandbox, which
            // isn't checked.
            for (std::size_t i : compiles[k].imports) {
                const dsl::Value& src = i < own.size() ? (own[i].job->inputs.empty() ? dsl::Value() : own[i].job->inputs.front())
                                                       : theirSources[i - own.size()];
                if (src.kind != dsl::Value::Kind::path || !src.producer.empty()) continue;
                bool there = false;
                for (const auto& in : cj.inputs) there = there || (in.kind == src.kind && in.text == src.text && in.producer.empty());
                if (!there) cj.inputs.push_back(src);
            }
            cj.outputs = std::move(c.outputs);
            cj.run = std::move(c.run);
            cj.files = std::move(c.files);
            cj.tools = scan.tools;
            cj.hosts = scan.hosts;
            cj.caps = scan.caps;  // its rule's capabilities (SANDBOX-004)
            cj.fields = scan.fields;
            cj.language = c.language;
            cj.resources = scan.resources;
            Declared x;
            x.req = d.req;
            x.req.name = std::format("{} {} {}", d.instance, cj.kind, cj.outputs.front());
            if (d.req.log_file) x.req.log_file = filepath::Join(parentPath(*d.req.log_file), encode(cj.kind + "-" + cj.outputs.front()) + ".log").str();
            withToolchainAndEnv(x, inst.task_toolchain, inst.seen_env);
            withRoot(x, inst.image_root);  // SANDBOX-008
            readsOutputsOf(x, cj);
            x.instance = d.instance;
            x.index = inst.info.jobs.size();
            x.error = compiles[k].error;
            x.created_by = o.id;
            replaced[StagedKey(o.id, scan.outputs.front())] = {cj.id, cj.outputs.front()};
            scans.insert(o.id);
            created.insert(cj.id);
            inst.info.jobs.push_back(cj);
            x.job = std::make_shared<dsl::DeclaredJob>(std::move(cj));
            inst.module_units[o.id] = Instance::ModuleUnit{units[k], made[k].first, made[k].second};
            declaredOf_[x.instance].insert(made[k].first);
            declared_.insert_or_assign(made[k].first, std::move(x));
        }
        for (const auto& id : scans) declared_.at(id).created = true;
        // An archive or link that reads a scan result reads the object of
        // its source's compile instead, where the scan result is: among its
        // inputs, its fields and its command's arguments.
        auto swap = [&](std::string& producer, std::string& text) -> bool {
            auto it = replaced.find(StagedKey(producer, text));
            if (it == replaced.end()) return false;
            producer = it->second.first;
            text = it->second.second;
            return true;
        };
        std::function<void(dsl::Value&)> value = [&](dsl::Value& v) {
            if (v.kind == dsl::Value::Kind::path) swap(v.producer, v.text);
            if (!v.items.empty()) {
                for (auto& item : v.items.Mut()) value(item);
            }
            if (!v.entries.empty()) {
                for (auto& [k, item] : v.entries.Mut()) value(item);
            }
            if (!v.segments.empty()) {
                for (auto& seg : v.segments.Mut()) {
                    if (seg.kind == dsl::Segment::Kind::path) swap(seg.producer, seg.text);
                }
            }
        };
        for (auto& [other, o] : declared_) {
            if (created.contains(other) || std::none_of(scans.begin(), scans.end(), [&](const std::string& id) { return o.producers.contains(id); })) continue;
            auto reader = std::make_shared<dsl::DeclaredJob>(*o.job);
            for (auto& in : reader->inputs.Own()) value(in);
            for (auto& [f, v] : reader->fields) value(v);
            for (auto& a : reader->run.Mut()) value(a);
            for (auto& [f, lines] : reader->files) {
                for (auto& l : lines) value(l);
            }
            o.job = std::move(reader);
            for (const auto& id : scans) o.producers.erase(id);
            readsOutputsOf(o, *o.job);
        }
        return std::nullopt;
    }

    // A declared job's lookup (ENGINE-004): a hit needs nothing else; a miss
    // adds the job that executes it, after the lookups of the jobs it reads,
    // and hands its dependents to it. A job whose fingerprint waits for
    // compiles that must run first (IDENT-002) hands them to a new lookup
    // after those. Called with mu_ held.
    JobId addLookup(const std::string& id, std::vector<JobId> deps) {
        const std::string name = declared_.at(id).req.name;
        // A job in an image waits for the image (SANDBOX-008).
        if (const auto& root = declared_.at(id).req.root) {
            deps.push_back(rootJob(root->archive.producer));
            if (root->digest.producer != root->archive.producer) deps.push_back(rootJob(root->digest.producer));
        }
        // A job with after_failure is looked up once the jobs whose outputs
        // it reads have ended, and only if each succeeded (ENGINE-018 rules
        // 3 and 4).
        const bool afterFailure = declared_.at(id).job->after_failure;
        if (afterFailure) {
            for (const auto& p : declared_.at(id).producers) deps.push_back(need(p));
        }
        return build_.Add(ofDeclared(JobSpec{"lookup", name, std::move(deps), [this, id, name, afterFailure](JobContext& ctx) -> JobError {
            {
                std::lock_guard lock(mu_);
                if (const auto& e = declared_.at(id).error) return *e;  // CXX-006
                if (afterFailure) {
                    // Its producers may have changed since it was added, as
                    // a list job's readers read the jobs it created
                    // (ADR-0004): it waits for those too.
                    auto [failure, waiting] = afterFailureLocked(id);
                    if (!waiting.empty()) {
                        ctx.HandOver(addLookup(id, {}));
                        return std::nullopt;
                    }
                    // After a failure, it runs without a lookup (rule 5).
                    if (failure) {
                        declared_.at(id).after_failure_run = true;
                        ctx.HandOver(addExecute(id));
                        return std::nullopt;
                    }
                }
            }
            prefetchFingerprints(id);
            auto fp = fingerprintOf(id);
            // Cancelled when the build stopped (ENGINE-003 rule 14).
            if (fp.cancelled) {
                ctx.Cancel();
                return std::nullopt;
            }
            if (fp.error) return unlessCheck(id, fp.error);
            auto result = [&](const char* r) {
                std::lock_guard lock(logMu_);
                lookupResults_[ctx.self()] = r;
            };
            // The local cache first, then the shared cache, whose hit is
            // downloaded into the local cache (ENGINE-004, CACHE-002).
            // With --remote, only the shared cache (DIST-001): an artifact
            // only the local cache holds is a miss, and a hit is held.
            // The local cache's artifact of a job whose files are placed
            // in .jolt/out is checked as reading it would check it: a
            // corrupt one, removed, is a miss, with a warning (CACHE-001
            // rules 11 to 13), so that the job runs again (ENGINE-004).
            bool local = fp.fingerprint && !remote_ && cache_->Contains(ident::Hex(*fp.fingerprint));
            if (local) {
                bool placing;
                {
                    std::lock_guard lock(mu_);
                    placing = placing_.contains(id);
                }
                if (placing) {
                    if (auto e = cache_->Check(ident::Hex(*fp.fingerprint))) {
                        emit(0, "warning: " + *e + "\n");
                        local = false;
                    }
                }
            }
            // The shared cache's lookup and download stop at once when the
            // build stops (ENGINE-003 rule 14).
            bool hit = fp.fingerprint &&
                       (remote_ ? sharedTree(*fp.fingerprint, name).has_value()
                                : (local || (shared_ && shared_->Fetch(*fp.fingerprint, name, stopCtxFor(id)))));
            if (stoppingFor(id)) {
                ctx.Cancel();
                return std::nullopt;
            }
            result(hit ? "hit" : "miss");
            if (!fp.unknown.empty() && !fp.unknown.contains(id)) {
                std::lock_guard lock(mu_);
                std::vector<JobId> first;
                for (const auto& x : fp.unknown) first.push_back(needCreated(x));
                ctx.HandOver(addLookup(id, std::move(first)));
                return std::nullopt;
            }
            if (hit && cache_->Has(ident::Hex(*fp.fingerprint))) {
                // A single job that hits says so (ENGINE-010).
                bool announce;
                std::string name;
                {
                    std::lock_guard lock(mu_);
                    announce = announced_.contains(id);
                    name = declared_.at(id).req.name;
                }
                if (announce) print(std::format("found in the cache: {}\n", name));
                return createJobs(id);  // ADR-0004
            }
            std::lock_guard lock(mu_);
            ctx.HandOver(addExecute(id));
            return std::nullopt;
        }}, id));
    }

    // The job that executes a declared job, after the jobs whose outputs it
    // reads, which become needed. Called with mu_ held.
    JobId addExecute(const std::string& id) {
        declareDeferredLocked(std::string(declared_.at(id).instance));
        std::vector<JobId> producers;
        for (const auto& p : declared_.at(id).producers) producers.push_back(need(p));
        return build_.Add(ofDeclared(JobSpec{"job", declared_.at(id).req.name, producers, [this, id](JobContext& jctx) -> JobError {
                if (recipeChecks_) {
                    // jolt lsp runs its check jobs, when a document is
                    // opened or saved, and nothing else (DSL-044 rule 11).
                    bool check;
                    {
                        std::lock_guard lock(mu_);
                        check = declared_.at(id).job->kind == cxx::CheckKind;
                    }
                    if (!check || !recipeChecksRun_) return unlessCheck(id, std::string(NotRun));
                }
                RunRequest req;
                std::shared_ptr<const dsl::DeclaredJob> job;
                std::set<std::string> producers;
                bool local;
                std::vector<SessionPart> sessionParts;
                bool afterFailureRun;
                std::vector<std::string> keep;  // its outputs an after_failure job gets if it fails (ENGINE-018)
                std::map<std::string, State> producerStates;
                {
                    std::lock_guard lock(mu_);
                    const Declared& x = declared_.at(id);
                    req = x.req;
                    job = x.job;
                    producers = x.producers;
                    local = instances_.at(x.instance).local;
                    markLocked(req, x.instance);
                    sessionParts = sessionPartsLocked(id);  // ENGINE-016
                    afterFailureRun = x.after_failure_run;
                    if (instanceHasAfterFailureLocked(id)) keep = sessionOutputsLocked(id);
                    if (afterFailureRun) {
                        for (const auto& p : producers) {
                            const Declared& pd = declared_.at(p);
                            producerStates[p] = pd.after_failure_run ? State::cancelled : pd.engine ? build_.StateOf(*pd.engine) : State::cancelled;
                        }
                    }
                }
                // After a failure of a for each's creating job, the paths
                // that stand for the jobs it would have created stand for
                // none (DSL-031 rule 7).
                if (afterFailureRun) job = withoutCreatedOutputs(job);
                req.job = job.get();
                {
                    std::lock_guard lock(*fpsMu_);
                    for (const auto& p : producers) {
                        // After a failure, a producer that never got a
                        // fingerprint stands for one of its own: nothing is
                        // looked up or published (ENGINE-018 rule 5).
                        if (auto it = fps_->find(p); it != fps_->end()) req.producers[p] = it->second;
                        else if (afterFailureRun) req.producers[p] = ident::HashBytes("after_failure\n" + p);
                        else req.producers[p] = fps_->at(p);
                    }
                }
                if (afterFailureRun) {
                    // What it gets of each producer that didn't succeed: a
                    // failed one's outputs in a session artifact, kept on the
                    // client; a cancelled one's, nothing (ENGINE-018 rule 5).
                    std::map<std::string, std::optional<std::string>> from;
                    std::lock_guard lock(keptMu_);
                    for (const auto& [p, st] : producerStates) {
                        if (st == State::succeeded) continue;
                        auto k = kept_.find(p);
                        from[p] = st == State::failed && k != kept_.end() ? std::optional<std::string>(k->second) : std::nullopt;
                    }
                    req.after_failure = std::move(from);
                }
                req.started = [this, name = req.name] {
                    std::lock_guard lock(logMu_);
                    started_[name] = std::chrono::steady_clock::now();
                };
                // Silent only while its commands run, and no more once they
                // have ended, before its line (ENGINE-006 rule 30).
                req.command_started = [this, name = req.name] { silent_.Started(name, std::chrono::steady_clock::now()); };
                req.command_ended = [this, name = req.name] { silent_.Ended(name); };
                // What its command writes, in the output window while it
                // runs (ENGINE-006 rule 29).
                const std::string jobRoot = req.workspace.empty() ? root_ : root_ + "/" + req.workspace;
                req.output = [this, name = req.name, jobRoot](std::string_view data, bool) { jobWrote(name, data, {}, jobRoot); };
                // Once its command starts, or the work Jolt performs itself
                // for it, it may finish when the build stops; until then
                // the stop cancels it at once (ENGINE-003 rule 14).
                auto commit = [&jctx, started = req.started](const std::shared_ptr<sandbox::Cancel>& cancel) {
                    return [&jctx, started, cancel] {
                        if (!jctx.Commit()) {
                            if (cancel) cancel->Stop();
                            return;
                        }
                        started();
                    };
                };
                // With --remote, on the cluster, except jobs that create
                // jobs from an artifact without a command (DIST-001), the
                // jobs of a task with local = true (DIST-006), and jobs that
                // publish nothing, as oci.push (DOCKER-003), which the
                // client runs; http.put and github.release jobs, which
                // publish nothing either, run on a worker that offers their
                // secret (PUBLISH-001 rules 2 and 8).
                // An after_failure job that runs after a failure runs wherever
                // the scheduler assigns it, with what the client kept of its
                // failed producers (ENGINE-018 rules 5 and 11).
                if (remote_ && !local && !cmake::native::IsImport(job->kind) && (!oci::NeverCached(job->kind) || publish::IsPrimitive(job->kind)) &&
                    job->kind != "sbom") {
                    return unlessCheck(id, runRemote(jctx, id, req));
                }
                // Cancelled if the build stops before its command starts,
                // and stopped by a second interrupt while it runs
                // (ENGINE-003 rules 10 and 14).
                std::shared_ptr<sandbox::Cancel> cancel = cancellable();
                req.cancel = cancel;
                req.abandon = [this, id] { return halted(id); };  // ENGINE-018
                req.started = commit(cancel);
                jctx.OnStop([cancel] { cancel->Stop(); });
                // The parts of session artifacts it produces, from its
                // ${out} once its commands have ended, whether they
                // succeeded or failed (ENGINE-016 rule 2).
                auto sessionPlaced = std::make_shared<bool>(false);
                if (!sessionParts.empty() || !keep.empty()) {
                    req.session_out = [this, id, keep, sessionParts, sessionPlaced, name = req.name](const std::string& out) {
                        *sessionPlaced = true;
                        if (!sessionParts.empty()) placeSession(sessionParts, name, &out, nullptr);
                        // For the after_failure jobs of its task instance,
                        // should it fail (ENGINE-018 rule 5).
                        if (!keep.empty()) keepForAfterFailure(id, keep, out);
                    };
                }
                LineHold heldLine(*this, req.name);  // ENGINE-006 rule 14
                HeldCpus cpus(*this, req.name);
                req.hold_cpus = cpus.Hold();
                // What its fingerprint reads now, with what its lookup
                // read (IDENT-005 rule 2): a file that changed between
                // them leaves its task instance without a record.
                ReadTrace trace;
                const bool traced = instanceTraced(req.instance);
                if (traced) req.trace = &trace;
                RunResult r = executor_->Run(req);
                if (traced && !r.error && !r.cancelled) instanceRead(req, id, std::move(trace));
                // Its command has ended, and its line was printed, if any,
                // but for a succeeded line, held (ENGINE-006 rules 14 and 29).
                jobEnded(req.name);
                cancellableDone(cancel);
                if (r.cancelled || (r.error && cancel->Stopped())) {
                    jctx.Cancel();
                    return std::nullopt;
                }
                // A check job that fails fails the evaluations that read
                // its result, and nothing by itself (DSL-044 rules 6 and 7).
                if (r.error && job->kind == cxx::CheckKind) return unlessCheck(id, r.error);
                if (r.error) {
                    // The failure stops the build before its CPUs are given
                    // back (ENGINE-003 rule 8): no job that it cancels
                    // starts on them.
                    jctx.Fail(*r.error);
                    return r.error;
                }
                // Succeeded from now on, as it gives its CPUs back
                // (ENGINE-006 rule 14).
                givingBack(req.name, true);
                cpus.GiveBack();
                // After a failure: nothing is published, and no job reads
                // its outputs (ENGINE-018 rule 5, CACHE-INV-002).
                if (afterFailureRun) {
                    jctx.CancelDependents();
                    return std::nullopt;
                }
                // A job that ran without commands of its own, as a merged
                // report, places its parts from its artifact (ENGINE-016).
                if (!sessionParts.empty() && !*sessionPlaced && !r.hit) placeSession(sessionParts, req.name, nullptr, &r.fingerprint);
                if (auto e = instanceFingerprintDiffers(id, req.name, r.fingerprint)) return e;  // IDENT-005 rule 13
                recordFingerprint(id, r.fingerprint);  // a compile's is known only now
                // Its artifact goes to the shared cache in the background,
                // unless forced (CACHE-002, ENGINE-007).
                // With --remote, a local job's artifact also when the local
                // cache had it: the shared cache's lookup missed, and cluster
                // jobs may read it (DIST-006). A job that publishes nothing
                // uploads nothing (DOCKER-003).
                if (shared_ && (!r.hit || (remote_ && local)) && req.taint.empty() && !oci::NeverCached(job->kind)) shared_->Upload(req.name, r.fingerprint);
                JobError created = createJobs(id);  // ADR-0004
                heldLine.Print(!created);         // ENGINE-006 rule 14
                return created;
        }}, id));
    }

    void recordFingerprint(const std::string& id, const ident::Digest& fp) {
        {
            std::lock_guard lock(*fpsMu_);
            (*fps_)[id] = fp;
        }
        std::lock_guard lock(mu_);
        const Declared& d = declared_.at(id);
        auto& info = instances_.at(d.instance).info;
        if (info.fingerprints.size() <= d.index) info.fingerprints.resize(d.index + 1);
        info.fingerprints[d.index] = ident::Hex(fp);
    }

    // Fibers computing fingerprints for prefetchFingerprints, across every
    // lookup of the build: at most fingerprinters_ at once.
    gopp::sync::Mutex fingerprintersMu_;
    gopp::sync::Cond fingerprintersFree_{&fingerprintersMu_};
    int fingerprinting_ = 0;
    const int fingerprinters_ = std::max(2, gopp::runtime::GOMAXPROCS());
    // The jobs whose fingerprints a lookup's prefetch is computing (mu_).
    std::set<std::string> prefetching_;

    // The fingerprints of the jobs whose outputs id reads, transitively,
    // that aren't known yet, computed by a few fibers in parallel, each
    // once those of the jobs it reads are: fingerprintOf(id) then finds them
    // known, instead of computing them one after another on one fiber while
    // the lookups of other jobs that read the same ones wait for it. The same
    // fingerprints are computed, each once, as fingerprintOf would compute
    // them (IDENT-001, IDENT-002, ENGINE-004); which jobs are looked up
    // doesn't change. After an error, or a second interrupt, the rest is
    // left to fingerprintOf.
    //
    // The jobs that another lookup's prefetch is computing aren't walked
    // again, nor those they read: the lookups of a build start together
    // and read mostly the same jobs, and each walking all of them, with
    // the session's mutex held, took longer than the fingerprints.
    // fingerprintOf finds those known, waits for one being computed, or
    // computes one that isn't yet.
    void prefetchFingerprints(const std::string& id) {
        // The jobs it reads, transitively, by the producers they read.
        std::vector<std::string> ids;
        std::map<std::string, std::size_t> at;
        std::vector<std::vector<std::size_t>> readers;  // by position in ids
        std::vector<std::size_t> waiting;               // producers in ids not yet fingerprinted
        {
            // Not below a job whose fingerprint is known: another lookup's
            // prefetch computed it, and those it reads, already.
            std::lock_guard lock(mu_);
            std::lock_guard known(*fpsMu_);
            std::vector<std::string> stack{id};
            std::set<std::string> seen{id};
            std::vector<std::pair<std::string, std::string>> edges;  // reader, producer
            while (!stack.empty()) {
                std::string x = std::move(stack.back());
                stack.pop_back();
                auto it = declared_.find(x);
                if (it == declared_.end() || it->second.error) continue;
                for (const auto& p : it->second.producers) {
                    if (fps_->contains(p) || prefetching_.contains(p)) continue;
                    if (x != id) edges.emplace_back(x, p);
                    if (seen.insert(p).second) {
                        at.emplace(p, ids.size());
                        ids.push_back(p);
                        stack.push_back(p);
                    }
                }
            }
            readers.resize(ids.size());
            waiting.assign(ids.size(), 0);
            for (const auto& [r, p] : edges) {
                auto rp = at.find(r);
                auto pp = at.find(p);
                if (rp == at.end() || pp == at.end()) continue;
                readers[pp->second].push_back(rp->second);
                ++waiting[rp->second];
            }
            if (ids.size() >= 2) prefetching_.insert(ids.begin(), ids.end());
        }
        if (ids.size() < 2) return;
        struct Prefetched {
            Session* s;
            const std::vector<std::string>& ids;
            ~Prefetched() {
                std::lock_guard lock(s->mu_);
                for (const auto& x : ids) s->prefetching_.erase(x);
            }
        } prefetched{this, ids};
        std::vector<std::size_t> ready;
        for (std::size_t k = ids.size(); k-- > 0;) {
            if (waiting[k] == 0) ready.push_back(k);
        }
        gopp::sync::Mutex mu;
        gopp::sync::Cond changed{&mu};
        std::size_t inflight = 0;
        bool failed = false;
        gopp::sync::WaitGroup done;
        const std::size_t workers = std::min<std::size_t>(ids.size(), static_cast<std::size_t>(fingerprinters_));
        for (std::size_t w = 0; w < workers; ++w) {
            done.Add(1);
            gopp::go([&] {
                for (;;) {
                    std::size_t k;
                    {
                        std::lock_guard lock(mu);
                        while (ready.empty() && inflight > 0 && !failed) changed.Wait();
                        if (ready.empty() || failed || stopping_) break;
                        k = ready.back();
                        ready.pop_back();
                        ++inflight;
                    }
                    {
                        std::lock_guard lock(fingerprintersMu_);
                        while (fingerprinting_ >= fingerprinters_) fingerprintersFree_.Wait();
                        ++fingerprinting_;
                    }
                    Fingerprinted fp = fingerprintOf(ids[k]);
                    {
                        std::lock_guard lock(fingerprintersMu_);
                        --fingerprinting_;
                        fingerprintersFree_.Signal();
                    }
                    std::lock_guard lock(mu);
                    --inflight;
                    if (fp.error) failed = true;
                    for (std::size_t r : readers[k]) {
                        if (--waiting[r] == 0) ready.push_back(r);
                    }
                    changed.Broadcast();
                }
                {
                    std::lock_guard lock(mu);
                    changed.Broadcast();
                }
                // After mu is unlocked: once the last Done returns,
                // prefetchFingerprints returns and mu is destroyed.
                done.Done();
            });
        }
        done.Wait();
    }

    // A fingerprint, or why there is none: an error, or the compiles that
    // must run before it is known (IDENT-002), or the creating jobs that
    // must create their jobs first (ADR-0004).
    struct Fingerprinted {
        std::optional<ident::Digest> fingerprint;
        std::optional<std::string> error;
        std::set<std::string> unknown;
        // A second interrupt stopped its computation (ENGINE-003 rule 10):
        // its lookup is cancelled. error says so for the other callers.
        bool cancelled = false;
    };

    // What the fingerprint of a job that fingerprintOf found unknown waits
    // for, its unknown set, by the job's id, so that the lookups of the jobs
    // that read it, and of the jobs that read those, don't walk every job
    // below it again: with jobs that several jobs read, that walk is
    // exponential in the depth of the graph. A set holds while every job in
    // it still holds the fingerprint up (blocks), and is computed again
    // once one doesn't: only those jobs' running or creating their jobs
    // changes what the jobs above them read. Under mu_.
    std::map<std::string, std::set<std::string>> waitsFor_;

    // Whether the fingerprints of the jobs that read the outputs of the
    // declared job b still wait for it, as fingerprintOf found: a job that
    // creates jobs until it has created them (ADR-0004), any other until its
    // fingerprint is known, which for a compile no include record matched is
    // once it has run (IDENT-002), and for one whose lookup fails it
    // (CXX-006), never. Called with mu_ held.
    bool blocksLocked(const std::string& b) {
        const Declared& d = declared_.at(b);
        if (d.creates) return !d.created;
        std::lock_guard lock(*fpsMu_);
        return !fps_->contains(b);
    }

    // A declared job's fingerprint, from the fingerprints of the jobs it
    // reads, which need neither looking up nor executing (IDENT-001), except
    // compiles that no include record matches (IDENT-002).
    Fingerprinted fingerprintOf(const std::string& id) {
        // Again when the jobs it reads have changed meanwhile: a job that
        // creates jobs created them.
        for (;;) {
            if (stoppingFor(id)) return Fingerprinted{std::nullopt, "interrupted", {}, true};
            {
                std::lock_guard lock(*fpsMu_);
                if (auto it = fps_->find(id); it != fps_->end()) return Fingerprinted{it->second, std::nullopt, {}};
                if (unknown_->contains(id)) return Fingerprinted{std::nullopt, std::nullopt, {id}};
            }
            std::vector<std::string> producers;
            std::vector<char> creating;  // whether each creates jobs
            {
                std::lock_guard lock(mu_);
                const Declared& d = declared_.at(id);
                // Its lookup fails it (CXX-006): those that read its outputs
                // wait for it.
                if (d.error) return Fingerprinted{std::nullopt, std::nullopt, {id}};
                if (auto w = waitsFor_.find(id); w != waitsFor_.end()) {
                    if (std::ranges::all_of(w->second, [&](const std::string& b) { return blocksLocked(b); })) {
                        return Fingerprinted{std::nullopt, std::nullopt, w->second};
                    }
                    waitsFor_.erase(w);
                }
                producers.assign(d.producers.begin(), d.producers.end());
                creating.reserve(producers.size());
                for (const auto& p : producers) creating.push_back(declared_.at(p).creates);
            }
            // The fingerprints that are known already, read at once: a job
            // reads many jobs, and so do the jobs looked up beside it.
            std::vector<std::optional<ident::Digest>> have(producers.size());
            {
                std::lock_guard lock(*fpsMu_);
                for (std::size_t k = 0; k < producers.size(); ++k) {
                    if (auto it = fps_->find(producers[k]); it != fps_->end()) have[k] = it->second;
                }
            }
            Fingerprinted out;
            std::map<std::string, ident::Digest> known;
            bool changed = false;
            for (std::size_t k = 0; k < producers.size(); ++k) {
                const std::string& p = producers[k];
                Fingerprinted fp;
                if (have[k]) {
                    if (stoppingFor(p)) return Fingerprinted{std::nullopt, "interrupted", {}, true};
                    fp.fingerprint = have[k];
                } else {
                    fp = fingerprintOf(p);
                }
                if (fp.error) return fp;
                if (!fp.unknown.empty()) {
                    out.unknown.insert(fp.unknown.begin(), fp.unknown.end());
                    continue;
                }
                // One that creates no jobs is read as it is.
                if (!creating[k]) {
                    known.emplace(p, *fp.fingerprint);
                    continue;
                }
                // A job that reads the outputs of a job that creates jobs
                // reads those of the jobs it creates, which are known once it
                // has run or hit (ADR-0004); then it no longer reads the
                // creating job's.
                bool creates, created, stale;
                {
                    std::lock_guard lock(mu_);
                    const Declared& x = declared_.at(p);
                    creates = x.creates;
                    created = x.created;
                    stale = !declared_.at(id).producers.contains(p);
                }
                if (creates && !created) {
                    out.unknown.insert(p);
                    continue;
                }
                if (creates && stale) {  // its jobs were created meanwhile
                    changed = true;
                    break;
                }
                known.emplace(p, *fp.fingerprint);
            }
            if (changed) continue;
            if (!out.unknown.empty()) {
                std::lock_guard lock(mu_);
                waitsFor_.insert_or_assign(id, out.unknown);
                return out;
            }
            // Its request only now that its fingerprint can be computed, as
            // it is with the jobs it reads.
            RunRequest req;
            std::shared_ptr<const dsl::DeclaredJob> job;
            {
                std::lock_guard lock(mu_);
                const Declared& d = declared_.at(id);
                if (!std::ranges::equal(d.producers, producers)) continue;
                // Nor has one of them been declared again as a job that
                // creates jobs, or as one that doesn't.
                bool same = true;
                for (std::size_t k = 0; same && k < producers.size(); ++k) same = declared_.at(producers[k]).creates == static_cast<bool>(creating[k]);
                if (!same) continue;
                req = d.req;
                job = d.job;
                markLocked(req, d.instance);
            }
            for (auto& [p, fp] : known) req.producers[p] = fp;
            std::shared_ptr<gopp::sync::Mutex> once;
            {
                std::lock_guard lock(*fpsMu_);
                auto& m = (*looking_)[id];
                if (!m) m = std::make_shared<gopp::sync::Mutex>();
                once = m;
            }
            std::lock_guard looking(*once);
            {
                // Another lookup of it finished meanwhile.
                std::lock_guard lock(*fpsMu_);
                if (auto it = fps_->find(id); it != fps_->end()) return Fingerprinted{it->second, std::nullopt, {}};
                if (unknown_->contains(id)) return Fingerprinted{std::nullopt, std::nullopt, {id}};
            }
            if (stoppingFor(id)) return Fingerprinted{std::nullopt, "interrupted", {}, true};
            if (opts_.before_lookup) opts_.before_lookup(req.name);
            req.job = job.get();
            // An sbom job's closure gets its versions and toolchains first
            // (SBOM-001 rules 4 and 7).
            if (job->kind == "sbom") {
                auto filled = fillSbomPlan(id);
                if (auto* e = std::get_if<std::string>(&filled)) {
                    out.error = *e;
                    return out;
                }
                req.sbom = std::get<std::shared_ptr<const sbom::Plan>>(filled);
            }
            req.lookup_only = true;
            // Its inputs are hashed until the build stops (ENGINE-003 rule
            // 14), unless the stop spares the job (ENGINE-018).
            req.abandon = [this, id] { return stoppingFor(id); };
            // What it reads of the machine, for its task instance's kept
            // fingerprints (IDENT-005 rule 2).
            ReadTrace trace;
            const bool traced = instanceTraced(req.instance);
            if (traced) req.trace = &trace;
            RunResult r = executor_->Run(req);
            if (r.cancelled || (stoppingFor(id) && r.error)) return Fingerprinted{std::nullopt, "interrupted", {}, true};
            if (r.error) {
                out.error = r.error;
                return out;
            }
            if (traced) instanceRead(req, id, std::move(trace));
            if (r.unknown) {
                {
                    std::lock_guard lock(*fpsMu_);
                    unknown_->insert(id);
                }
                out.unknown.insert(id);
                return out;
            }
            // JOLT_CHECK_KEPT=1: its task instance's kept one is it
            // (IDENT-005 rule 13).
            if (auto e = instanceFingerprintDiffers(id, req.name, r.fingerprint)) {
                out.error = e;
                return out;
            }
            recordFingerprint(id, r.fingerprint);
            out.fingerprint = r.fingerprint;
            return out;
        }
    }

    // A directory of a job's output that a job names, which no artifact of
    // its task's dependencies holds itself but which holds files one does,
    // such as the dir of a .proto file of a dependency's artifact (DSL-002),
    // is staged where those files are, <config>/<task>/<artifact>/<path>
    // (CXX-001): the job finds them below it, as protoc finds a .proto file
    // below its import path.
    static void stageDirectories(const dsl::DeclaredJob& job, SharedMap<std::string, std::string>& staged) {
        std::vector<std::pair<std::string, std::string>> paths;  // producer, path
        auto add = [&](const dsl::Value& v, auto& self) -> void {
            if (v.kind == dsl::Value::Kind::path && !v.producer.empty()) paths.emplace_back(v.producer, v.text);
            for (const auto& s : v.segments) {
                if (s.kind == dsl::Segment::Kind::path && !s.producer.empty()) paths.emplace_back(s.producer, s.text);
            }
            for (const auto& item : v.items) self(item, self);
            for (const auto& [k, e] : v.entries) self(e, self);
        };
        job.inputs.ForEachOther([&](const dsl::Value& v) { add(v, add); });  // a plain workspace path has none
        for (const auto& v : job.candidates) add(v, add);
        for (const auto& v : dsl::ValuesView(job.run)) add(v, add);
        for (const auto& [name, lines] : job.files) {
            for (const auto& v : lines) add(v, add);
        }
        for (const auto& [name, v] : job.fields) add(v, add);
        std::vector<std::pair<std::string, std::string>> found;
        for (const auto& [producer, text] : paths) {
            // A job's own task's outputs aren't staged: a map that is kept
            // isn't made to find that none of the producer's files is.
            if (!staged.MayHaveGroup(producer)) continue;
            if (staged.contains(StagedKey(producer, text))) continue;
            std::string dir = text;
            while (dir.ends_with("/")) dir.pop_back();
            const std::string prefix = producer + "\n";
            for (auto it = staged.lower_bound(prefix); it != staged.end() && it->first.starts_with(prefix); ++it) {
                const std::string below = it->first.substr(prefix.size());
                std::string rest;
                if (dir.empty()) rest = below;
                else if (below.starts_with(dir + "/")) rest = below.substr(dir.size() + 1);
                if (rest.empty() || !it->second.ends_with("/" + rest)) continue;
                found.emplace_back(StagedKey(producer, text), it->second.substr(0, it->second.size() - rest.size() - 1));
                break;
            }
        }
        for (auto& [key, where] : found) staged.emplace(std::move(key), std::move(where));
    }

    // For jolt inspect, a job's fingerprint, once the jobs that the jobs it
    // depends on create, of any task instance, are created from their
    // results in the local cache, as the build creates them (ENGINE-009
    // rules 9 and 16): a job that reads the install tree of a dependency
    // built with rule.cmake's native mode has its fingerprint once that
    // dependency's cmake.import job is in the local cache. No job runs.
    Fingerprinted inspectFingerprintOf(const std::string& id) {
        std::set<std::string> tried;  // each creating job once
        for (;;) {
            Fingerprinted fp = fingerprintOf(id);
            if (fp.fingerprint || fp.error) return fp;
            bool progress = false;
            for (const auto& w : fp.unknown) {
                if (!tried.insert(w).second) continue;
                std::string kind, instance;
                {
                    std::lock_guard lock(mu_);
                    const Declared& d = declared_.at(w);
                    if (!d.creates || d.created || !d.job) continue;
                    kind = d.job->kind;
                    instance = d.instance;
                }
                // A scan's compile, with the others of its task instance (CXX-006).
                if (kind == "cxx.scan") {
                    if (inspectModuleCompiles(instance)) progress = true;
                    continue;
                }
                auto creator = fingerprintOf(w);
                if (creator.fingerprint && cache_->Contains(ident::Hex(*creator.fingerprint)) && !createJobs(w)) progress = true;
            }
            if (!progress) return fp;
        }
    }

    // Where a path of an artifact goes in its directory: a generated file at
    // its path in its producer's output directory, a workspace path at its
    // path in the task (ENGINE-004, CXX-001).
    static std::string placement(const dsl::Value& p, const std::string& taskDir) {
        if (!p.producer.empty()) return p.text;
        auto [rel, err] = filepath::Rel(taskDir, p.text);
        if (err || rel.empty() || rel == ".." || rel.starts_with("../")) return p.text;
        return rel.str();
    }

    // A field of an artifact whose files are read only by the coverage jobs
    // of a test task (COVERAGE-001): the notes files and sources of an
    // instrumented archive, shared library or program, and the sources of
    // a coverage artifact. They are neither placed in .jolt/out nor staged
    // with a program.
    static bool coverageOnly(const std::string& art, const std::string& field) {
        if (art == "coverage") return field == "sources";
        return (art == "bin" || art == "archive" || art == "shared") && (field == "notes" || field == "sources");
    }

    // The files of an artifact's fields: every path in them.
    static void artifactFiles(const dsl::Value& v, std::vector<dsl::Value>& out) {
        if (v.kind == dsl::Value::Kind::path) {
            if (std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v);
        } else if (v.kind == dsl::Value::Kind::list) {
            for (const auto& item : v.items) artifactFiles(item, out);
        } else if (v.kind == dsl::Value::Kind::map) {
            for (const auto& [k, item] : v.entries) artifactFiles(item, out);
        }
    }

    // The part of a session artifact that a job produces (ENGINE-016): the
    // paths of its outputs in it, relative to its ${out} (a directory ends
    // with "/"), and the artifact's directory in .jolt/out.
    struct SessionPart {
        std::string instance;
        std::string artifact;
        std::string dir;
        std::vector<std::string> paths;
    };

    // The parts of session artifacts of a requested task instance that the
    // declared job id produces (ENGINE-016 rules 2 and 4). Called with mu_
    // held.
    std::vector<SessionPart> sessionPartsLocked(const std::string& id) {
        std::vector<SessionPart> out;
        if (inspect_ || !opts_.run_jobs || opts_.compdb) return out;
        auto d = declared_.find(id);
        if (d == declared_.end()) return out;
        // A job that creates jobs: its outputs there stand for those of the
        // jobs it creates (createJobs).
        if (standsForCreated(d->second)) return out;
        const Instance& inst = instances_.at(d->second.instance);
        if (!inst.requested || !inst.session_cleared) return out;
        for (const auto& [art, fields] : inst.session) {
            std::vector<dsl::Value> files;
            for (const auto& [f, v] : fields) artifactFiles(v, files);
            SessionPart p{d->second.instance, art, filepath::Join(inst.out_dir, encode(art)).str(), {}};
            for (const auto& f : files) {
                if (f.producer == id) p.paths.push_back(f.text);
            }
            if (!p.paths.empty()) out.push_back(std::move(p));
        }
        return out;
    }

    // Places the parts of session artifacts a job produced in .jolt/out
    // (ENGINE-016 rules 2 and 4): from its ${out} once its commands ended,
    // out, or else from its artifact in the local cache, fp. A path the job
    // didn't write, as a test program that crashed writes no report, is
    // left out; a part that can't be placed is a warning naming the job and
    // the artifact, which changes no result.
    void placeSession(const std::vector<SessionPart>& parts, const std::string& job, const std::string* out, const ident::Digest* fp) {
        for (const auto& p : parts) {
            std::vector<std::string> placed;
            std::optional<std::string> failed;
            for (const auto& path : p.paths) {
                const std::string to = below(p.dir, path);
                if (out) {
                    std::string from = below(*out, path);
                    while (from.ends_with("/")) from.pop_back();
                    auto [fi, serr] = os::Lstat(from);
                    if (serr) continue;
                    if (fi->IsDir()) {
                        std::string dest = to;
                        while (dest.ends_with("/")) dest.pop_back();
                        os::MkdirAll(dest, 0777);
                        if (auto e = autotools::CopyTree(from, dest)) failed = *e;
                    } else {
                        os::MkdirAll(filepath::Dir(to), 0777);
                        if (auto e = copyFile(from, to)) failed = std::format("{}: {}", to, errText(e));
                    }
                } else if (fp) {
                    std::vector<cache::LocalCache::Linked> linked;
                    auto e = cache_->ExtractFile(ident::Hex(*fp), path, to, cache::LocalCache::Place::out, &linked);
                    addOutLinks(ident::Hex(*fp), linked);
                    if (e) failed = *e;
                }
                if (failed) break;
                placed.push_back(to);
            }
            if (failed) {
                emit(0, std::format("warning: {}: the session artifact {} can't be placed: {}\n", job, p.artifact, *failed));
                continue;
            }
            // The junit session artifact, for the email report (ENGINE-015
            // rule 9).
            if (emailPlan_ && p.artifact == "junit" && !placed.empty()) {
                std::lock_guard lock(logMu_);
                placedReports_.push_back(PlacedArtifact{p.instance, p.artifact, placed});
            }
        }
    }

    // The session artifacts' parts of a remote job's description
    // (JobDescription.session_artifacts, ENGINE-016 rule 5): those it
    // produces.
    static std::vector<dist::Description::SessionPart> remoteSessionParts(const std::vector<SessionPart>& parts) {
        std::map<std::string, std::vector<std::string>> by;
        auto add = [&](const std::string& art, const std::string& path) {
            auto& v = by[art];
            if (std::find(v.begin(), v.end(), path) == v.end()) v.push_back(path);
        };
        for (const auto& p : parts) {
            for (const auto& path : p.paths) add(p.artifact, path);
        }
        std::vector<dist::Description::SessionPart> out;
        for (auto& [art, paths] : by) out.push_back({art, std::move(paths)});
        return out;
    }

    // Downloads what a remote job uploaded of session artifacts with
    // GetSessionArtifact, once its result is known, whether it succeeded or
    // failed (ENGINE-016 rule 5): places its parts as rule 4 says. A part that
    // can't be downloaded, because the upload failed or the shared cache
    // dropped it (rule 6), is a warning naming the job and the artifact.
    void downloadSession(const std::string& id, const std::string& name, const std::string& instance, const std::vector<SessionPart>& parts) {
        const auto wanted = remoteSessionParts(parts);
        if (wanted.empty()) return;
        // Until the build stops, unless the stop spares the job (ENGINE-018).
        const auto ctx = stopCtxFor(id);
        if (opts_.before_session_download) opts_.before_session_download(name);
        cache::Client* client = shared_->client();
        const std::string at = filepath::Join(cache_->Dir(), "jobs", std::format("session-{:x}-{:x}", gopp::os::Getpid(), std::random_device{}())).str();
        auto made = cache_->NewStage(at, {});
        if (auto* e = std::get_if<std::string>(&made)) {
            emit(0, std::format("warning: {}: its session artifacts can't be placed: {}\n", name, *e));
            return;
        }
        const std::unique_ptr<cache::Stage> held = std::move(std::get<0>(made));
        for (const auto& w : wanted) {
            const std::string dir = filepath::Join(at, encode(w.artifact)).str();
            auto got = client ? client->GetSessionArtifact(cache::SessionKey{shared_->Build(), instance, w.artifact}, ctx)
                              : cache::Client::Result<std::vector<cache::FileEntry>>(cache::CallError{gopp::grpc::codes::Unavailable, "no shared cache"});
            std::optional<std::string> problem;
            if (auto* e = std::get_if<cache::CallError>(&got)) {
                problem = e->String();
            } else {
                // Only this job's part: other jobs add theirs to the same
                // artifact.
                std::vector<cache::FileEntry> mine;
                for (const auto& f : std::get<std::vector<cache::FileEntry>>(got)) {
                    for (const auto& p : w.paths) {
                        if (f.path == p || (p.ends_with("/") && f.path.starts_with(p))) {
                            mine.push_back(f);
                            break;
                        }
                    }
                }
                if (auto e = client->DownloadFiles(mine, dir, ctx)) problem = e.String();
            }
            if (problem) {
                emit(0, std::format("warning: {}: its part of the session artifact {} can't be downloaded from the shared cache {}: {}\n", name, w.artifact,
                                    shared_->Url(), *problem));
                continue;
            }
            std::vector<SessionPart> placing;
            for (const auto& p : parts) {
                if (p.artifact == w.artifact) placing.push_back(p);
            }
            if (!placing.empty()) placeSession(placing, name, &dir, nullptr);
        }
    }

    // The parts of session artifacts that the declared job id produces,
    // whether its task instance is requested or not, when that instance has
    // an after_failure job, which gets them should the job fail (ENGINE-018
    // rules 5 and 11). Called with mu_ held.
    std::vector<SessionPart> keepPartsLocked(const std::string& id) {
        std::vector<SessionPart> out;
        if (inspect_ || !opts_.run_jobs || opts_.compdb || !instanceHasAfterFailureLocked(id)) return out;
        auto d = declared_.find(id);
        if (d == declared_.end() || standsForCreated(d->second)) return out;
        const Instance& inst = instances_.at(d->second.instance);
        for (const auto& [art, fields] : inst.session) {
            std::vector<dsl::Value> files;
            for (const auto& [f, v] : fields) artifactFiles(v, files);
            SessionPart p{d->second.instance, art, filepath::Join(inst.out_dir, encode(art)).str(), {}};
            for (const auto& f : files) {
                if (f.producer == id && std::find(p.paths.begin(), p.paths.end(), f.text) == p.paths.end()) p.paths.push_back(f.text);
            }
            if (!p.paths.empty()) out.push_back(std::move(p));
        }
        return out;
    }

    // Downloads what a job that failed on a worker uploaded of its outputs
    // in session artifacts (GetSessionArtifact, ENGINE-016 rule 5), and
    // keeps it on the client for the after_failure jobs of its task
    // instance, as keepForAfterFailure keeps a job's that failed here
    // (ENGINE-018 rules 5 and 11). A part it can't download is absent for
    // them; downloadSession warns of it when the instance is requested.
    void keepFromShared(const std::string& id, const std::string& name, const std::string& instance, const std::vector<SessionPart>& parts) {
        cache::Client* client = shared_ ? shared_->client() : nullptr;
        if (!client || parts.empty()) return;
        const std::string dir = keptDirFor(id);
        if (dir.empty()) return;
        (void)os::RemoveAll(dir);
        os::MkdirAll(dir, 0777);
        for (const auto& w : remoteSessionParts(parts)) {
            auto got = client->GetSessionArtifact(cache::SessionKey{shared_->Build(), instance, w.artifact}, spareCtx_.first);
            if (auto* e = std::get_if<cache::CallError>(&got)) {
                emit(2, std::format("keep {}: the session artifact {}: {}\n", name, w.artifact, e->String()));
                continue;
            }
            std::vector<cache::FileEntry> mine;
            for (const auto& f : std::get<std::vector<cache::FileEntry>>(got)) {
                for (const auto& p : w.paths) {
                    if (f.path == p || (p.ends_with("/") && f.path.starts_with(p))) {
                        mine.push_back(f);
                        break;
                    }
                }
            }
            if (auto e = client->DownloadFiles(mine, dir, spareCtx_.first)) emit(2, std::format("keep {}: the session artifact {}: {}\n", name, w.artifact, e.String()));
        }
        std::lock_guard lock(keptMu_);
        kept_[id] = dir;
    }

    // Once a requested instance is evaluated, the jobs that produce its
    // named artifacts are needed, and each artifact is placed at
    // .jolt/out/<config>/<task>/<artifact>/ when they are done (ENGINE-004).
    // Called with mu_ held.
    void placeArtifacts(const std::string& name) {
        Instance& inst = instances_.at(name);
        // jolt compdb places no artifact in .jolt/out: it needs what its
        // compiles read instead (IDE-002 rule 4).
        if (opts_.compdb) {
            if (inst.requested) compdbReach(name, true);
            else if (compdbReached_.contains(name)) compdbReach(name, true);
            return;
        }
        if (inspect_ || !opts_.run_jobs || !inst.requested || inst.state != Instance::State::evaluated || inst.placed) return;
        inst.placed = true;
        // Its session artifacts (ENGINE-016 rules 2 and 4): their
        // directories hold only what this build's jobs place in them, and
        // requesting it runs the jobs that produce them, as for its other
        // artifacts, but nothing is fetched for them: a job that is a cache
        // hit places none.
        for (const auto& [art, fields] : inst.session) {
            (void)os::RemoveAll(filepath::Join(inst.out_dir, encode(art)).str());
            std::vector<dsl::Value> files;
            for (const auto& [f, v] : fields) artifactFiles(v, files);
            for (const auto& f : files) {
                if (!f.producer.empty()) need(f.producer);
            }
        }
        inst.session_cleared = true;
        // Its jobs that publish nothing run whenever it is requested
        // (DOCKER-003).
        for (const auto& id : declaredOf(name)) {
            if (oci::NeverCached(declared_.at(id).job->kind)) need(id);
        }
        for (const auto& [art, fields] : inst.exports) {
            std::vector<dsl::Value> files;
            for (const auto& [f, v] : fields) {
                if (!coverageOnly(art, f)) artifactFiles(v, files);
            }
            if (files.empty()) {
                // An empty lib artifact of a program is an empty directory
                // (DSL-037 rule 13).
                if (art == "lib") {
                    const std::string dir = filepath::Join(inst.out_dir, encode(art)).str();
                    (void)os::RemoveAll(dir);
                    os::MkdirAll(dir, 0777);
                }
                continue;
            }
            std::vector<JobId> deps;
            for (const auto& f : files) {
                if (f.producer.empty()) continue;
                placing_.insert(f.producer);
                deps.push_back(need(f.producer));
            }
            std::string dir = filepath::Join(inst.out_dir, encode(art)).str();
            addPlace(name, art, std::move(files), dir, inst.task_dir, std::move(deps));
        }
    }

    // The job that places an artifact's files in .jolt/out (ENGINE-004).
    // Called with mu_ held.
    JobId addPlace(const std::string& name, const std::string& art, std::vector<dsl::Value> files, const std::string& dir, const std::string& taskDir,
                   std::vector<JobId> deps) {
        auto fps = fps_;
        auto fpsMu = fpsMu_;
        // A laid-out artifact is placed whole, as its artifact.layout job's
        // output (DSL-037 rules 5 and 6), with its workspace files.
        {
            std::vector<dsl::Value> placed;
            std::set<std::string> layouts;
            for (const auto& f : files) {
                auto it = f.producer.empty() ? declared_.end() : declared_.find(f.producer);
                if (it != declared_.end() && it->second.job && it->second.job->kind == dsl::LayoutKind) {
                    if (layouts.insert(f.producer).second) placed.push_back(dsl::Value::Generated(f.producer, ""));
                    continue;
                }
                placed.push_back(f);
            }
            if (!layouts.empty()) files = std::move(placed);
        }
        return build_.Add(JobSpec{"fetch", name + " " + art, std::move(deps), [this, files, dir, taskDir, fps, fpsMu, name, art](JobContext& ctx) -> JobError {
            auto placedAt = [&](const dsl::Value&, const std::string& rel) { return below(dir, rel); };
            // The outputs of rule.ninja's import job stand for those of the
            // jobs it created, which it waits for then (NINJA-001 rule 12).
            {
                std::lock_guard lock(mu_);
                // So do the paths that stand for the outputs of the jobs a
                // for each created (DSL-031 rule 10).
                auto expand = [&](const dsl::Value& f) {
                    if (auto x = ninjaExpandLocked(f)) return x;
                    return createdExpandLocked(f);
                };
                if (std::any_of(files.begin(), files.end(), [&](const dsl::Value& f) { return expand(f).has_value(); })) {
                    std::vector<dsl::Value> placed;
                    for (const auto& f : files) {
                        if (auto x = expand(f)) placed.insert(placed.end(), x->begin(), x->end());
                        else placed.push_back(f);
                    }
                    std::vector<JobId> waits;
                    for (const auto& f : placed) {
                        if (f.producer.empty()) continue;
                        placing_.insert(f.producer);
                        waits.push_back(need(f.producer));
                    }
                    ctx.HandOver(addPlace(name, art, std::move(placed), dir, taskDir, std::move(waits)));
                    return std::nullopt;
                }
            }
                // Cancelled when the build stops, it places nothing in the
            // workspace (ENGINE-003 rule 14): what it placed goes.
            auto stopped = [&] {
                os::RemoveAll(dir);
                return std::nullopt;
            };
            for (const auto& f : files) {
                if (stopping_) return stopped();
                // A generated file at its path in its producer's output
                // directory; a workspace file at its path in the task.
                if (!f.producer.empty()) {
                    ident::Digest fp;
                    {
                        std::lock_guard lock(*fpsMu);
                        fp = fps->at(f.producer);
                    }
                    // A clone, a hard link or a copy of the local
                    // cache's file (ENGINE-004 rule 15).
                    std::vector<cache::LocalCache::Linked> linked;
                    auto e = cache_->ExtractFile(ident::Hex(fp), f.text, placedAt(f, f.text), cache::LocalCache::Place::out, &linked);
                    addOutLinks(ident::Hex(fp), linked);
                    if (e) return e;
                    // With it, the files its job added to the artifact
                    // when it finished, such as the file a shared
                    // library's soname names (AUTOTOOLS-001 rule 9).
                    for (const auto& a : AddedWith(*cache_, ident::Hex(fp), f.text)) {
                        linked.clear();
                        e = cache_->ExtractFile(ident::Hex(fp), a, placedAt(f, a), cache::LocalCache::Place::out, &linked);
                        addOutLinks(ident::Hex(fp), linked);
                        if (e) return e;
                    }
                    continue;
                }
                // Directories, such as incpaths, describe the artifact; only files are placed.
                const std::string from = below(root_, f.text);
                if (auto [fi, err] = os::Stat(from); !err && fi->IsDir()) continue;
                const std::string to = below(dir, placement(f, taskDir));
                os::MkdirAll(filepath::Dir(to), 0777);
                if (auto err = copyFile(from, to)) return std::format("{}: {}", to, errText(err));
            }
            // Placed: from now on it finishes, unless the build stopped first.
            if (!ctx.Commit()) return stopped();
            // A report or coverage artifact, for the email report
            // (ENGINE-015 rules 9 and 10).
            if (emailPlan_ && (art == "report" || art == "coverage")) {
                PlacedArtifact pa{name, art, {}};
                for (const auto& f : files) {
                    pa.paths.push_back(f.producer.empty() ? below(dir, placement(f, taskDir)) : placedAt(f, f.text));
                }
                std::lock_guard lock(logMu_);
                placedReports_.push_back(std::move(pa));
            }
            return std::nullopt;
        }});
    }

    // Percent-encoding of a .jolt/out path part (ENGINE-004).
    static std::string encode(const std::string& s) {
        std::string out;
        for (unsigned char c : s) {
            if (c == '%' || c == '+' || c == '=' || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' || c < 0x20) {
                out += std::format("%{:02X}", c);
            } else {
                out += static_cast<char>(c);
            }
        }
        return out;
    }

    // <task>, followed by +<param>=<value> for each parameter bound to a
    // value other than its default (ENGINE-004).
    std::string outName(const dsl::TaskDef& def, const dsl::BoundParams& params, const dsl::Config& cfg) {
        std::string s = encode(def.name);
        for (const auto& [k, v] : dsl::PrintedParams(def, params, cfg, dsl::EvalContext(def.file, root_))) {
            std::string text = v.IsPlainString() ? v.Plain() : v.kind == dsl::Value::Kind::boolean ? (v.b ? "true" : "false")
                               : v.kind == dsl::Value::Kind::integer ? std::to_string(v.i) : v.String();
            s += "+" + encode(k) + "=" + encode(text);
        }
        return s;
    }

    // The number of a task instance that an edge names. Called with mu_
    // held.
    std::size_t nodeLocked(const std::string& name) {
        auto [it, added] = nodeOf_.try_emplace(name, nodeNames_.size());
        if (added) {
            nodeNames_.push_back(&it->first);
            nodeEdges_.emplace_back();
            nodeMarks_.push_back(0);
        }
        return it->second;
    }

    // Adds the edge from -> to: from requires to; hard: not with a
    // requires entry. Called with mu_ held.
    void addEdgeLocked(const std::string& from, const std::string& to, bool hard) {
        const std::size_t f = nodeLocked(from), t = nodeLocked(to);
        if (edges_[from].insert(to).second) {
            auto& out = nodeEdges_[f];
            out.insert(std::lower_bound(out.begin(), out.end(), t, [&](std::size_t a, std::size_t b) { return *nodeNames_[a] < *nodeNames_[b]; }), t);
        }
        if (hard) {
            hardEdges_.emplace(from, to);
            hardNodeEdges_.emplace(f, t);
        }
    }

    // A cycle through the new edge from -> to: a path from to back to
    // from, the first that a search of each one's edges in the order of
    // their names finds. Called with mu_ held.
    std::optional<std::vector<std::string>> findCycle(const std::string& to, const std::string& from) {
        if (to == from) return std::vector<std::string>{to, to};
        auto first = nodeOf_.find(to), last = nodeOf_.find(from);
        if (first == nodeOf_.end() || last == nodeOf_.end()) return std::nullopt;  // no edge names it
        const std::size_t t = first->second, f = last->second;
        const std::uint32_t mark = ++nodeMark_;
        std::vector<std::size_t> path{t};
        std::vector<std::pair<std::size_t, std::size_t>> stack{{t, 0}};  // a task instance, and its next edge
        nodeMarks_[t] = mark;
        bool found = false;
        while (!found && !stack.empty()) {
            const std::size_t n = stack.back().first;
            if (stack.back().second == nodeEdges_[n].size()) {
                stack.pop_back();
                path.pop_back();
                continue;
            }
            const std::size_t m = nodeEdges_[n][stack.back().second++];
            if (m == f) {
                path.push_back(m);
                found = true;
            } else if (nodeMarks_[m] != mark) {
                nodeMarks_[m] = mark;
                path.push_back(m);
                stack.emplace_back(m, 0);
            }
        }
        if (!found) return std::nullopt;
        std::vector<std::string> names;
        names.reserve(path.size() + 1);
        for (std::size_t n : path) names.push_back(*nodeNames_[n]);
        names.push_back(to);
        return names;
    }

    // The task instances on a path of requires entries from to back to
    // from, by number, in the order of their names: with the new entry
    // from -> to, every task instance that requires each other with them
    // through it (ENGINE-019), not those of one path only, so that no task
    // instance of the cycle waits for the evaluation of another one
    // outside its group. Called with mu_ held.
    std::vector<std::size_t> onCyclesLocked(const std::string& to, const std::string& from) {
        const std::size_t t = nodeLocked(to), f = nodeLocked(from);
        // Those to reaches.
        const std::uint32_t reached = ++nodeMark_;
        std::vector<std::size_t> all{t}, stack{t};
        nodeMarks_[t] = reached;
        while (!stack.empty()) {
            const std::size_t n = stack.back();
            stack.pop_back();
            for (std::size_t m : nodeEdges_[n]) {
                if (nodeMarks_[m] == reached) continue;
                nodeMarks_[m] = reached;
                all.push_back(m);
                stack.push_back(m);
            }
        }
        // Of them, those that reach from.
        std::vector<std::vector<std::size_t>> back(nodeNames_.size());
        for (std::size_t n : all) {
            for (std::size_t m : nodeEdges_[n]) {
                if (nodeMarks_[m] == reached) back[m].push_back(n);
            }
        }
        const std::uint32_t on = ++nodeMark_;
        std::vector<std::size_t> found{f};
        stack = {f};
        nodeMarks_[f] = on;
        while (!stack.empty()) {
            const std::size_t n = stack.back();
            stack.pop_back();
            for (std::size_t p : back[n]) {
                if (nodeMarks_[p] == on) continue;
                nodeMarks_[p] = on;
                found.push_back(p);
                stack.push_back(p);
            }
        }
        std::sort(found.begin(), found.end(), [&](std::size_t a, std::size_t b) { return *nodeNames_[a] < *nodeNames_[b]; });
        return found;
    }

    // Makes the task instances of a cycle of requires entries one group, with
    // the groups any of them is in, and wakes the jobs waiting for one of
    // them to be evaluated (ENGINE-019). Called with mu_ held.
    void joinLocked(const std::vector<std::string>& cycle) {
        std::shared_ptr<Group> g;
        for (const auto& n : cycle) {
            if (auto it = groupOf_.find(n); it != groupOf_.end()) {
                g = it->second;
                break;
            }
        }
        if (!g) g = std::make_shared<Group>();
        std::vector<std::string> joined;  // those whose group this changes
        for (const auto& n : cycle) {
            std::shared_ptr<Group> other;
            if (auto it = groupOf_.find(n); it != groupOf_.end()) other = it->second;
            if (other == g) continue;
            if (!other) {
                groupOf_[n] = g;
                g->members.insert(n);
                joined.push_back(n);
                continue;
            }
            for (const auto& m : other->members) {
                groupOf_[m] = g;
                g->members.insert(m);
                joined.push_back(m);
            }
            g->ready.insert(other->ready.begin(), other->ready.end());
            if (other->failed && !g->failed) g->failed = other->failed;
        }
        // The jobs that may now wait for a task instance of their own
        // group (waitSettledOrGroupedLocked): those waiting for one that
        // joined, and one that joined itself, with the others waiting for
        // what it waits for. Not every job waiting for a member, which the
        // groups of a large build would wake once for each task instance
        // that joins them.
        for (const auto& m : joined) {
            auto it = instances_.find(m);
            if (it == instances_.end()) continue;
            settledLocked(it->second);
            if (it->second.waits_for.empty()) continue;
            if (auto w = instances_.find(it->second.waits_for); w != instances_.end()) settledLocked(w->second);
        }
        grouped_.Broadcast();
    }

    // Waits, with mu_ held, as waitSettledLocked does, but no longer than
    // until name and self are task instances that require each other
    // (ENGINE-019): then true, with the state pending.
    std::pair<Instance::State, bool> waitSettledOrGroupedLocked(const std::string& name, const std::string& self) {
        for (;;) {
            Instance& inst = instances_.at(name);
            if (inst.state != Instance::State::pending || stopped_) return {inst.state, false};
            auto a = groupOf_.find(name);
            auto b = groupOf_.find(self);
            if (a != groupOf_.end() && b != groupOf_.end() && a->second == b->second) return {inst.state, true};
            if (!inst.settled) inst.settled = std::make_shared<gopp::sync::Cond>(&mu_);
            auto c = inst.settled;
            // Woken also when self joins a group (joinLocked).
            Instance& waiting = instances_.at(self);
            waiting.waits_for = name;
            c->Wait();
            waiting.waits_for.clear();
        }
    }

    JobError instantiate(JobContext& ctx, const dsl::TaskDef& def, const dsl::BoundParams& params, const dsl::Config& cfg,
                         const std::string& name) {
        JobError err = instantiateOrFail(ctx, def, params, cfg, name);
        // The build has this job's error before the jobs waiting for the
        // instance see that it failed: their failure, and the stop it
        // causes, would otherwise cancel this job and lose the error that
        // failed the build (ENGINE-003 rules 12 and 14). Not under mu_: the
        // stop calls buildStopped.
        if (err) ctx.Fail(*err);
        {
            std::lock_guard lock(mu_);
            auto& inst = instances_.at(name);
            if (err) {
                inst.state = Instance::State::failed;
                settledLocked(inst);
                // Those that require it back never get its artifacts
                // (ENGINE-019).
                if (auto g = groupOf_.find(name); g != groupOf_.end()) {
                    if (!g->second->failed) g->second->failed = name;
                    grouped_.Broadcast();
                }
            }
            --unsettled_;  // resolve counted it
            changed_.Broadcast();
        }
        if (err && opts_.after_instance_failed) opts_.after_instance_failed(name);
        return err;
    }

    // Waits, with mu_ held, until the task instance name is evaluated or has
    // failed, or the build stopped: its state, pending if the build stopped
    // first.
    Instance::State waitSettledLocked(const std::string& name) {
        for (;;) {
            Instance& inst = instances_.at(name);
            if (inst.state != Instance::State::pending || stopped_) return inst.state;
            if (!inst.settled) inst.settled = std::make_shared<gopp::sync::Cond>(&mu_);
            auto c = inst.settled;
            c->Wait();
        }
    }
    // Wakes the jobs waiting for the instance, now evaluated or failed.
    // Called with mu_ held.
    static void settledLocked(Instance& inst) {
        if (inst.settled) inst.settled->Broadcast();
    }

    // A build request is resolved.
    void settle() {
        std::lock_guard lock(mu_);
        --unsettled_;
        changed_.Broadcast();
    }

    // Requests a task instance's artifacts, and passes the request on to
    // the task instances it requires directly if it passes requests on
    // (ENGINE-004). Called with mu_ held.
    void requestLocked(const std::string& name) {
        Instance& inst = instances_.at(name);
        if (inst.requested) return;
        inst.requested = true;
        placeArtifacts(name);
        if (!inst.passes_request) return;
        for (const auto& d : inst.passes_to) requestLocked(d);
    }

    // Adds entries to a map in increasing order of their keys, keeping the
    // entry of a key the map has: try_emplace of each, but looking for its
    // place from the previous one's, a few entries on, before searching
    // the map.
    // The ids of task instances' origins (Instance::origins_id), and a new
    // one for a task instance whose own_origins got a key: those that
    // hold its earlier keys don't hold that one. Called with mu_ held.
    std::atomic<std::uint64_t> originsIds_{0};
    // JOLT_CHECK_KEPT=1: kept evaluations are checked against evaluating
    // (ENGINE-020 rule 10).
    const bool checkKept_ = os::Getenv("JOLT_CHECK_KEPT").str() == "1";
    // Whether evaluations are kept, and whether kept ones are used: not
    // with --evaluate (rule 7). Jolt's commands keep them; with
    // JOLT_CHECK_KEPT=1, so does any session with a cache directory of its
    // own, as those of Jolt's tests.
    bool keptWrite_ = opts_.kept || (checkKept_ && !opts_.cache_dir.empty());
    bool keptRead_ = keptWrite_ && !opts_.evaluate;
    // The digests of storage that values share, hashed once.
    struct StorageDigests : keep::Memo {
        gopp::sync::Mutex mu;
        std::map<std::pair<const void*, const char*>, std::pair<ident::Digest, std::shared_ptr<const void>>> known;
        std::optional<ident::Digest> Find(const void* storage, const char* type) override {
            std::lock_guard lock(mu);
            auto it = known.find({storage, type});
            if (it == known.end()) return std::nullopt;
            return it->second.first;
        }
        void Add(std::shared_ptr<const void> storage, const char* type, const ident::Digest& d) override {
            std::lock_guard lock(mu);
            const void* p = storage.get();
            known.try_emplace({p, type}, d, std::move(storage));
        }
    };
    StorageDigests keptMemo_;
    // The answers of globNow from the index's snapshot, by pattern.
    gopp::sync::Mutex globsNowMu_;
    std::unordered_map<std::string, std::string> globsNow_;
    gopp::sync::Mutex keptEvalMu_;  // guards the members below
    std::map<std::string, ident::Digest> recipeDigests_;  // each recipe file parsed: the hash of its text
    std::optional<ident::Digest> keptWorkspace_;
    std::map<const dsl::Config*, ident::Digest> keptConfigs_;
    std::optional<keep::Store> keptStore_;
    std::optional<keep::BlobStore> keptBlobs_;  // with keptStore_
    bool keptStoreMade_ = false;
    std::atomic<std::size_t> keptUsed_{0}, keptEvaluated_{0};
    void renameOriginsLocked(Instance& inst) {
        if (inst.origins_id == 0) return;
        auto cover = std::make_shared<std::vector<std::uint64_t>>();
        if (inst.origins_cover) {
            for (std::uint64_t id : *inst.origins_cover) {
                if (id != inst.origins_id) cover->push_back(id);
            }
        }
        inst.origins_id = ++originsIds_;
        cover->push_back(inst.origins_id);  // the newest id: the greatest
        inst.origins_cover = std::move(cover);
    }

    // Artifacts that pass through a dependency to the tasks above it (DSL-009).
    // modules too, like headers (CXX-006), rule.meson's meson (MESON-001),
    // rule.autotools's autotools (AUTOTOOLS-001 rule 10),
    // rule.cmake's cmake (CMAKE-001 rule 11), the protobuf rules' proto
    // (PROTO-001 rule 3) and the FlatBuffers rules' flatbuffers
    // (FLATBUF-001 rule 3), the Java rules' java (JAVA-003 rule 3) and the
    // .NET rules' dotnet (DOTNET-003 rule 3).
    static bool transitive(const std::string& artifact) {
        return artifact == "headers" || artifact == "archive" || artifact == "modules" || artifact == "meson" || artifact == "cmake" || artifact == "autotools" ||
               artifact == "proto" || artifact == "flatbuffers" || artifact == "java" || artifact == "dotnet";
    }

    // Adds b's fields to a, list fields appended; duplicates are removed,
    // keeping the last, which is the order static libraries link in. They
    // are removed as the lists are appended (dsl::AppendKeepLast), with the
    // result of removing them once all are, so that a list merged from many
    // dependencies never holds each of their transitive lists whole.
    // transitiveButArchive: the transitive ones but archive, which a
    // shared library doesn't pass up (DSL-018).
    enum class Which { all, transitive, transitiveButArchive, other };
    static bool merged(const std::string& art, Which which) {
        if ((which == Which::transitive || which == Which::transitiveButArchive) && !transitive(art)) return false;
        if (which == Which::transitiveButArchive && art == "archive") return false;
        return which != Which::other || !transitive(art);
    }
    static void mergeField(dsl::ArtifactFields& to, const std::string& f, const dsl::Value& v) {
        auto it = to.find(f);
        if (it == to.end() || v.kind != dsl::Value::Kind::list || it->second.kind != dsl::Value::Kind::list) {
            dsl::Value& set = to[f];
            set = v;
            if (set.kind == dsl::Value::Kind::list) dsl::KeepLast(set.items);
        } else {
            dsl::AppendKeepLast(it->second.items, v.items);
        }
    }
    static void merge(std::map<std::string, dsl::ArtifactFields>& a, const std::map<std::string, dsl::ArtifactFields>& b, Which which) {
        for (const auto& [art, fields] : b) {
            if (!merged(art, which)) continue;
            auto& to = a[art];
            for (const auto& [f, v] : fields) mergeField(to, f, v);
        }
    }

    // merge of each of bs in turn, but each list field gets the values of
    // all of them at once, rather than going through the list it grows to
    // again for each (dsl::KeepLastOf): for the walk of many task instances
    // that require each other (walkGroup). The maps must outlive the call.
    using Merges = std::vector<std::pair<const std::map<std::string, dsl::ArtifactFields>*, Which>>;
    static void mergeAll(std::map<std::string, dsl::ArtifactFields>& a, const Merges& bs) {
        std::map<std::pair<std::string, std::string>, std::vector<const dsl::Value*>> byField;  // artifact, field -> values in order
        for (const auto& [b, which] : bs) {
            for (const auto& [art, fields] : *b) {
                if (!merged(art, which)) continue;
                for (const auto& [f, v] : fields) byField[{art, f}].push_back(&v);
            }
        }
        for (const auto& [key, values] : byField) {
            auto& to = a[key.first];
            auto it = to.find(key.second);
            const bool lists = (it == to.end() || it->second.kind == dsl::Value::Kind::list) &&
                               std::all_of(values.begin(), values.end(), [](const dsl::Value* v) { return v->kind == dsl::Value::Kind::list; });
            if (!lists) {
                for (const dsl::Value* v : values) mergeField(to, key.second, *v);
                continue;
            }
            std::vector<const dsl::CowVector<dsl::Value>*> items;
            items.reserve(values.size());
            for (const dsl::Value* v : values) items.push_back(&v->items);
            dsl::CowVector<dsl::Value> all = dsl::KeepLastOf(items);
            if (it == to.end()) {
                dsl::Value& set = to[key.second];
                set = *values.front();
                set.items = std::move(all);
            } else {
                dsl::AppendKeepLast(it->second.items, all);
            }
        }
    }

    static dsl::Value toValue(const std::map<std::string, dsl::ArtifactFields>& arts) {
        std::vector<std::pair<std::string, dsl::Value>> entries;
        for (const auto& [art, fields] : arts) {
            std::vector<std::pair<std::string, dsl::Value>> fs;
            for (const auto& [f, v] : fields) fs.emplace_back(f, v);
            entries.emplace_back(art, dsl::Value::Map(std::move(fs)));
        }
        return dsl::Value::Map(std::move(entries));
    }

    // The files of a tool task's bin artifact, and which of them its
    // program and named programs are (DSL-008).
    static std::variant<ToolFiles, std::string> toolFiles(const dsl::ToolRef& t, const std::string& inst,
                                                          const std::map<std::string, dsl::ArtifactFields>& exports) {
        std::string where = toolWhere(t);
        auto bin = exports.find("bin");
        if (bin == exports.end()) return std::format("{}, which has no bin artifact (in {})", where, inst);
        // Each names exactly one file: a path, or a list of one path.
        auto one = [&](const dsl::Value& v, const std::string& field) -> std::variant<dsl::Value, std::string> {
            if (v.kind == dsl::Value::Kind::path) return v;
            if (v.kind == dsl::Value::Kind::list && v.items.size() == 1 && v.items[0].kind == dsl::Value::Kind::path) return v.items[0];
            if (v.kind == dsl::Value::Kind::list) {
                return std::format("{}, whose bin artifact's {} names {} files instead of one (in {})", where, field, v.items.size(), inst);
            }
            return std::format("{}, whose bin artifact's {} is {}, not a path (in {})", where, field, v.TypeName(), inst);
        };
        ToolFiles tf;
        if (auto prog = bin->second.find("program"); prog != bin->second.end()) {
            auto p = one(prog->second, "program");
            if (auto* e = std::get_if<std::string>(&p)) return *e;
            tf.program = std::get<dsl::Value>(p);
        }
        if (auto progs = bin->second.find("programs"); progs != bin->second.end()) {
            if (progs->second.kind != dsl::Value::Kind::map) {
                return std::format("{}, whose bin artifact's programs is {}, not a map of programs (in {})", where, progs->second.TypeName(), inst);
            }
            for (const auto& [k, v] : progs->second.entries) {
                auto p = one(v, "program \"" + k + "\"");
                if (auto* e = std::get_if<std::string>(&p)) return *e;
                tf.programs[k] = std::get<dsl::Value>(p);
            }
        }
        std::function<void(const dsl::Value&)> collect = [&](const dsl::Value& v) {
            if (v.kind == dsl::Value::Kind::path) {
                if (std::find(tf.files.begin(), tf.files.end(), v) == tf.files.end()) tf.files.push_back(v);
            } else if (v.kind == dsl::Value::Kind::list) {
                for (const auto& item : v.items) collect(item);
            } else if (v.kind == dsl::Value::Kind::map) {
                for (const auto& [k, item] : v.entries) collect(item);
            }
        };
        if (tf.program) collect(*tf.program);
        for (const auto& [k, v] : tf.programs) collect(v);
        for (const auto& [field, v] : bin->second) {
            if (!coverageOnly("bin", field)) collect(v);
        }
        return tf;
    }

    // With the files of the tool task's lib artifact, if it has any, the
    // tool's bin and lib artifacts are staged by name side by side, where
    // origins (the task instance's own_origins) place them, so that its
    // launcher or its rpath finds the lib artifact (DSL-037 rules 10 to 12).
    static void withLib(ToolFiles& tf, const std::map<std::string, dsl::ArtifactFields>& exports, const std::map<std::string, std::string>& origins) {
        auto lib = exports.find("lib");
        if (lib == exports.end()) return;
        std::vector<dsl::Value> libFiles;
        for (const auto& [field, v] : lib->second) artifactFiles(v, libFiles);
        if (libFiles.empty()) return;
        std::vector<dsl::Value> all = tf.files;
        for (const auto& f : libFiles) {
            if (std::find(all.begin(), all.end(), f) == all.end()) all.push_back(f);
        }
        std::map<std::string, std::string> staged;
        for (const auto& f : all) {
            auto it = origins.find(StagedKey(f.producer, f.text));
            if (it == origins.end()) return;
            staged.emplace(it->first, it->second);
        }
        tf.files = std::move(all);
        tf.staged = std::move(staged);
    }

    // Where the files of a task instance's own artifacts are staged in the
    // jobs of tasks that require it: <config>/<task>/<artifact>/<path>
    // (CXX-001), as own_origins holds them.
    static std::map<std::string, std::string> originsOf(const std::map<std::string, dsl::ArtifactFields>& exports, const std::string& base,
                                                        const std::string& taskDir) {
        std::map<std::string, std::string> out;
        for (const auto& [art, fields] : exports) {
            std::vector<dsl::Value> paths;
            for (const auto& [f, v] : fields) {
                if (!coverageOnly(art, f)) artifactFiles(v, paths);
            }
            for (const auto& p : paths) out.emplace(StagedKey(p.producer, p.text), base + "/" + encode(art) + "/" + placement(p, taskDir));
        }
        return out;
    }

    // The bin artifact of a task as the tool that runs its program, if
    // program is its program (CXX-007): every file of it, the program among
    // them, as toolFiles collects them.
    static std::optional<ToolFiles> programFiles(const std::map<std::string, dsl::ArtifactFields>& exports, const dsl::Value& program) {
        auto bin = exports.find("bin");
        if (bin == exports.end()) return std::nullopt;
        auto prog = bin->second.find("program");
        if (prog == bin->second.end()) return std::nullopt;
        const dsl::Value& v = prog->second;
        if (!(v == program) && std::find(v.items.begin(), v.items.end(), program) == v.items.end()) return std::nullopt;
        ToolFiles tf;
        tf.program = program;
        std::function<void(const dsl::Value&)> collect = [&](const dsl::Value& x) {
            if (x.kind == dsl::Value::Kind::path) {
                if (std::find(tf.files.begin(), tf.files.end(), x) == tf.files.end()) tf.files.push_back(x);
            } else if (x.kind == dsl::Value::Kind::list) {
                for (const auto& item : x.items) collect(item);
            } else if (x.kind == dsl::Value::Kind::map) {
                for (const auto& [k, item] : x.entries) collect(item);
            }
        };
        collect(program);
        for (const auto& [field, x] : bin->second) {
            if (!coverageOnly("bin", field)) collect(x);
        }
        return tf;
    }

    static std::string toolWhere(const dsl::ToolRef& t) {
        // A tool param's value names the task (DSL-008).
        if (!t.param.empty()) {
            return std::format("{}:{}:{}: the param \"{}\" names the task \"{}\" as its program", t.dep.file, t.dep.pos.line, t.dep.pos.col, t.param,
                               t.dep.task);
        }
        return std::format("{}:{}:{}: the tool \"{}\" runs the task \"{}\"", t.dep.file, t.dep.pos.line, t.dep.pos.col, t.name, t.dep.task);
    }

    // The programs a task instance's googletest jobs run, by job id, each
    // with the rest of the bin artifact of the task it requires that has it,
    // or of its own (CXX-007); or the error naming a job whose program none
    // has.
    std::optional<std::string> googletestPrograms(const std::string& name, const dsl::TaskDef& def, const dsl::BoundParams& params,
                                                  const dsl::Config& cfg, const std::vector<dsl::DeclaredJob>& jobs,
                                                  const std::map<std::string, dsl::ArtifactFields>& exports, const std::vector<std::string>& deps,
                                                  std::map<std::string, ToolFiles>& programs) {
        for (const auto& job : jobs) {
            if (!cxx::googletest::RunsProgram(job.kind)) continue;
            auto p = job.fields.find("program");
            if (p == job.fields.end()) continue;
            std::lock_guard lock(mu_);
            for (const auto& d : deps) {
                auto tf = programFiles(instances_.at(d).exports, p->second);
                if (!tf) continue;
                withLib(*tf, instances_.at(d).exports, instances_.at(d).own_origins.Map());  // DSL-037 rule 11
                programs.emplace(job.id, std::move(*tf));
                break;
            }
            // A program the task links itself, with the rest of its own
            // bin artifact (CXX-007), and its lib artifact (DSL-037).
            if (!programs.contains(job.id)) {
                if (auto tf = programFiles(exports, p->second)) {
                    withLib(*tf, exports, originsOf(exports, encode(cfg.name) + "/" + outName(def, params, cfg), parentPath(def.file)));
                    programs.emplace(job.id, std::move(*tf));
                }
            }
            if (!programs.contains(job.id)) {
                return std::format("{}:{}:{}: {} isn't the program of the bin artifact of a task that \"{}\" requires", job.file, job.pos.line,
                                   job.pos.col, p->second.String(), name);
            }
        }
        return std::nullopt;
    }

    // Every ${<tool>} and ${<tool>.<program>} the jobs use names a program
    // the tool's bin artifact has (DSL-008).
    static std::optional<std::string> checkToolUses(const dsl::TaskEvaluation& te, const std::map<std::string, ToolFiles>& tools,
                                                    const std::map<std::string, std::pair<dsl::ToolRef, std::string>>& refs) {
        // Without a tool no use can be wrong: the commands, which may be
        // kept lists, aren't made to find that out.
        if (tools.empty()) return std::nullopt;
        for (const auto& job : te.jobs) {
            for (const auto& a : dsl::ValuesView(job.run)) {
                for (const auto& seg : a.segments) {
                    if (seg.kind != dsl::Segment::Kind::placeholder || !seg.text.starts_with("tool:")) continue;
                    std::string use = seg.text.substr(5);
                    auto dot = use.find('.');
                    std::string tool = use.substr(0, dot);
                    auto it = tools.find(tool);
                    if (it == tools.end()) continue;
                    const auto& [ref, inst] = refs.at(tool);
                    const ToolFiles& tf = it->second;
                    if (dot == std::string::npos) {
                        if (!tf.program) return std::format("{}, whose bin artifact has no program (in {})", toolWhere(ref), inst);
                        continue;
                    }
                    std::string prog = use.substr(dot + 1);
                    if (tf.programs.contains(prog)) continue;
                    std::string have;
                    for (const auto& [k, v] : tf.programs) have += (have.empty() ? "" : ", ") + std::format("\"{}\"", k);
                    return std::format("{}, whose bin artifact has no program \"{}\"; its programs are {} (in {})", toolWhere(ref), prog,
                                       have.empty() ? std::string("none") : have, inst);
                }
            }
        }
        return std::nullopt;
    }

    // What a task instance gets of the task instances it requires, merged
    // in the order of its requires entries: the artifacts its rules read,
    // where their files are staged, system libraries and environment, each
    // as it sees them and as it passes them up (DSL-009, DSL-016, DSL-018).
    struct Merged {
        std::map<std::string, dsl::ArtifactFields> depArtifacts, passedUp;
        std::map<std::string, std::string> sessionDeps;  // ENGINE-016: artifact -> its task
        // By StagedKey (CXX-001): the maps of the task instances it
        // requires, one over another (UnionOf), each instance's own before
        // the one it passes up.
        std::vector<SharedMap<std::string, std::string>> staged, passedOrigins;
        // The origins (Instance::origins_id) whose keys staged and
        // passedOrigins hold all of, sorted.
        std::vector<std::uint64_t> stagedCover, passedCover;
        std::map<std::string, std::vector<std::string>> seenSyslibs, passedSyslibs;  // DSL-018
        SyslibModules seenModules, passedModules, seenModuleHeaders, passedModuleHeaders;  // PKGCONFIG-002, in dependency order
        std::vector<ExportedEnv> seenEnv, passedEnv;  // DSL-016, in dependency order
    };

    // Which parts of what an item of a walk of task instances that require
    // each other (walkGroup) gives are merged. Not direct: an item below
    // the entry, which gives only what passes up, with no archives or system
    // libraries if noArchives. Its artifacts, whose lists keep the last of
    // each value and whose other fields the last value, only where the walk
    // gives it last; the rest, which keeps the first of each, only where
    // the walk gives it first: the same as merging it each time.
    struct MergeParts {
        bool direct = true;
        bool noArchives = false;
        bool artifacts = true;
        bool rest = true;
    };

    // Adds what a requires entry gives: dep, evaluated, or one item of the
    // walk of task instances that require each other, as parts says.
    // anyPrivate: one of the entries is private.
    static void mergeDep(Merged& m, const Instance& dep, bool private_, bool anyPrivate) { mergeDep(m, dep, private_, anyPrivate, MergeParts{}); }
    static void mergeDep(Merged& m, const Instance& dep, bool private_, bool anyPrivate, const MergeParts& parts) {
        // Its session artifacts, which no expression reads (ENGINE-016
        // rule 3).
        if (parts.direct) {
            for (const auto& [art, _] : dep.session) m.sessionDeps.emplace(art, dep.info.task);
        }
        // Its transitive artifacts with those it passes up, its own first
        // (visible holds both); then its others.
        const Which passing = parts.noArchives ? Which::transitiveButArchive : Which::transitive;
        if (parts.artifacts) {
            merge(m.depArtifacts, dep.visible, passing);
            if (parts.direct) merge(m.depArtifacts, dep.exports, Which::other);
            if (anyPrivate && !private_) merge(m.passedUp, dep.visible, passing);
        }
        if (!parts.rest) return;
        // Without a private dependency, what it passes up is what it
        // stages: the same map, shared below, not a copy. A key m.staged
        // has already, as most are through diamonds, keeps its file, and
        // its own files come before those it passes up: its two maps
        // after those there are, its own first (UnionOf).
        // Not the keys of origins a map holds all of already: adding them
        // again, each of which keeps its file, changes nothing.
        auto covered = [&](const std::vector<std::uint64_t>& cover) {
            return dep.origins_id != 0 && std::binary_search(cover.begin(), cover.end(), dep.origins_id);
        };
        auto covers = [&](std::vector<std::uint64_t>& cover) {
            if (dep.origins_id == 0 || !dep.origins_cover) return;
            std::vector<std::uint64_t> all;
            all.reserve(cover.size() + dep.origins_cover->size());
            std::set_union(cover.begin(), cover.end(), dep.origins_cover->begin(), dep.origins_cover->end(), std::back_inserter(all));
            cover.swap(all);
        };
        const bool passes = anyPrivate && !private_;
        const bool stageIt = !covered(m.stagedCover);
        const bool passIt = passes && !covered(m.passedCover);
        // Its two maps as they are, its own first: neither is read here.
        auto stage = [&](std::vector<SharedMap<std::string, std::string>>& to) {
            if (!dep.own_origins.empty()) to.push_back(dep.own_origins);
            if (dep.passed_origins.HasStorage()) to.push_back(dep.passed_origins);
        };
        if (stageIt) {
            stage(m.staged);
            covers(m.stagedCover);
        }
        if (passIt) {
            stage(m.passedOrigins);
            covers(m.passedCover);
        }
        for (const auto& [k, v] : dep.syslibs) {
            if (parts.noArchives) break;
            m.seenSyslibs.emplace(k, v);
            if (!private_) m.passedSyslibs.emplace(k, v);
        }
        for (const auto& [k, v] : dep.syslib_modules) {
            if (parts.noArchives) break;
            AddSyslibModule(m.seenModules, k, v);
            if (!private_) AddSyslibModule(m.passedModules, k, v);
        }
        for (const auto& [k, v] : dep.syslib_module_headers) {
            AddSyslibModule(m.seenModuleHeaders, k, v);
            if (!private_) AddSyslibModule(m.passedModuleHeaders, k, v);
        }
        for (const auto& x : dep.env) {
            auto same = [&](const ExportedEnv& y) { return y.instance == x.instance && y.name == x.name && y.op == x.op; };
            if (std::none_of(m.seenEnv.begin(), m.seenEnv.end(), same)) m.seenEnv.push_back(x);
            if (!private_ && std::none_of(m.passedEnv.begin(), m.passedEnv.end(), same)) m.passedEnv.push_back(x);
        }
    }

    // What one round of the evaluation of task instances that require each
    // other reads (ENGINE-019), the same for each of them: what the round
    // before found of each, the requires entries of each, and the evaluated
    // task instances they require. The members are numbered, in the order
    // of their names, so that a walk of them (walkGroup) looks nothing up
    // by name.
    struct GroupInputs {
        static constexpr std::size_t none = static_cast<std::size_t>(-1);
        struct Entry {
            std::size_t member = none;            // the member it names, or
            const Instance* evaluated = nullptr;  // the evaluated task instance
            bool private_ = false;
        };
        std::map<std::string, std::size_t> index;       // a member's number
        std::vector<std::shared_ptr<const Own>> prev;   // by member; none in the first round
        std::vector<std::vector<Entry>> entries;        // by member
        std::vector<const Instance*> own;               // by member: what it gives itself (Own::view)
        std::deque<Instance> unevaluated;               // those of the first round: names only

        // What the round before found of the member, if its evaluation
        // didn't fail.
        const Own* Prev(std::size_t m) const { return prev[m] && prev[m]->ok ? prev[m].get() : nullptr; }
    };

    // What the round r of a group reads: made by the first member that
    // starts the round, when each member has ended the round before, and
    // read by all. Called with mu_ held.
    std::shared_ptr<const GroupInputs> groupInputsLocked(Group& g, std::size_t r) {
        if (g.inputs.size() <= r) g.inputs.resize(r + 1);
        if (g.inputs[r]) return g.inputs[r];
        auto in = std::make_shared<GroupInputs>();
        for (const auto& m : g.members) in->index.emplace_hint(in->index.end(), m, in->index.size());
        const std::size_t n = g.members.size();
        in->prev.resize(n);
        in->entries.resize(n);
        in->own.resize(n);
        std::size_t k = 0;
        for (const auto& m : g.members) {
            const Instance& inst = instances_.at(m);
            if (r > 0) in->prev[k] = g.rounds[r - 1].at(m);
            if (in->prev[k]) {
                in->own[k] = &in->prev[k]->view;
            } else {
                Instance& v = in->unevaluated.emplace_back();
                v.info.name = m;
                v.info.task = inst.info.task;
                in->own[k] = &v;
            }
            in->entries[k].reserve(inst.dep_entries.size());
            for (const auto& [d, priv] : inst.dep_entries) {
                GroupInputs::Entry e;
                e.private_ = priv;
                if (auto member = in->index.find(d); member != in->index.end()) e.member = member->second;
                else e.evaluated = &instances_.at(d);
                in->entries[k].push_back(e);
            }
            ++k;
        }
        g.inputs[r] = in;
        return in;
    }

    // The members of a group that one task instance's walk of its
    // requires entries has collected (ENGINE-019 rule 5): each is collected
    // once, where the dependency order first reaches it, and an entry that
    // leads to one already collected is left out, as one that leads back
    // to the task instance itself is (rule 4). So the walk takes time in
    // the number of members and entries, not in the number of paths of
    // entries, which task instances that require each other densely have
    // more of than any build could go through. A member is collected again
    // where more of it passes up than where it was: one collected below a
    // private entry of the task instance, which passes up nothing of it
    // (DSL-007 rule 4), or below a shared library, which passes up no
    // archives or system libraries, is collected again where it passes up.
    struct GroupWalk {
        enum : unsigned { seenOnly = 1, noArchives = 2 };
        // By member (GroupInputs::index): the restrictions it was collected
        // with, a bit for each of the four sets of them.
        std::vector<std::uint8_t> collected;

        explicit GroupWalk(std::size_t members) : collected(members, 0) {}

        // Whether m was collected where at least as much of it passes up
        // as with restrictions.
        bool Covered(std::size_t m, unsigned restrictions) const {
            for (unsigned r = 0; r < 4; ++r) {
                if ((collected[m] >> r & 1u) != 0 && (r & ~restrictions) == 0) return true;
            }
            return false;
        }
        void Add(std::size_t m, unsigned restrictions) { collected[m] = static_cast<std::uint8_t>(collected[m] | 1u << restrictions); }
    };

    // One item of a walk: what a member gives itself, or an evaluated task
    // instance that a member requires; noArchives: below a shared library,
    // which passes up no archives or system libraries.
    struct WalkItem {
        const Instance* inst;
        bool noArchives;
    };

    // Walks the member m and, through its requires entries, the members
    // below it that the walk hasn't collected (ENGINE-019 rules 4 and 5),
    // adding to out what each gives in dependency order: the member, as
    // the round before found it, then each of its entries that isn't
    // private, since nothing of a private one passes up (DSL-007 rule 4).
    // restrictions: what doesn't pass up to the task instance that walks,
    // of m and the members below it. The task instance merges each item
    // once, rather than each member merging the members below it and
    // passing the result up, which would merge the members at the end of a
    // long path of entries once for each one on it.
    static void walkGroup(const GroupInputs& in, std::size_t m, GroupWalk& walk, unsigned restrictions, std::vector<WalkItem>& out) {
        const Instance& own = *in.own[m];
        out.push_back({&own, (restrictions & GroupWalk::noArchives) != 0});
        const unsigned below = restrictions | (own.exports.contains("shared") ? GroupWalk::noArchives : 0u);
        for (const GroupInputs::Entry& e : in.entries[m]) {
            if (e.private_) continue;
            if (e.evaluated) {
                out.push_back({e.evaluated, (below & GroupWalk::noArchives) != 0});
                continue;
            }
            if (walk.Covered(e.member, below)) continue;
            walk.Add(e.member, below);
            walkGroup(in, e.member, walk, below, out);
        }
    }

    // A requires entry of the task instance that walks which leads to a
    // member its walk collected already: what it gives as a direct
    // dependency only, its other artifacts and its session artifacts
    // (DSL-009, ENGINE-016): the rest came with the walk.
    static std::shared_ptr<const Instance> groupEntryCollected(const GroupInputs& in, std::size_t m) {
        auto v = std::make_shared<Instance>();
        v->info.name = in.own[m]->info.name;
        v->info.task = in.own[m]->info.task;
        if (const Own* o = in.Prev(m)) {
            for (const auto& [art, fields] : o->view.exports) {
                if (!transitive(art)) v->exports.emplace(art, fields);
            }
            v->session = o->view.session;
        }
        return v;
    }

    // How one evaluation of a task ended, if it did: with err, or nothing
    // when the build stopped.
    struct RoundEnd {
        bool done = false;
        JobError err;
    };

    // The error of a task instance whose evaluation needs failed, which
    // requires it back (ENGINE-019).
    static std::string groupFailed(const std::string& failed, const std::string& name) {
        return std::format("\"{}\", which requires \"{}\" back, failed", failed, name);
    }

    // What the evaluation of name ends with when another member of its
    // group fails it: that member's failure, once the build has its error,
    // so that the error that names the cause is the first (ENGINE-003).
    // Called with mu_ held.
    JobError afterGroupFailureLocked(Group& g, const std::string& name) {
        while (!g.failed && !stopped_) grouped_.Wait();
        if (!g.failed) return std::nullopt;
        return groupFailed(*g.failed, name);
    }

    // Reaches a step of the evaluation of task instances that require each
    // other, and waits until each has: nothing then, else what the
    // evaluation of name ends with. Called with mu_ held.
    std::optional<JobError> groupStepLocked(Group& g, const std::string& name, const std::string& step) {
        auto& reached = g.reached[step];
        reached.insert(name);
        // The last one to reach it wakes the others.
        if (reached.size() >= g.members.size()) grouped_.Broadcast();
        while (reached.size() < g.members.size() && !g.failed && !stopped_) grouped_.Wait();
        if (stopped_) return JobError(std::nullopt);
        if (g.failed && *g.failed != name) return JobError(groupFailed(*g.failed, name));
        return std::nullopt;
    }

    // A cycle of artifacts whose export blocks read each other, among task
    // instances that require each other (ENGINE-019 rule 11): the error,
    // naming them in order. Called with mu_ held.
    static std::optional<std::string> artifactCycle(const Group& g) {
        using Node = std::pair<std::string, std::string>;  // task instance, artifact
        std::map<Node, std::vector<const Group::Read*>> edges;
        for (const auto& [m, reads] : g.reads) {
            for (const auto& r : reads) {
                if (g.members.contains(r.to)) edges[{m, r.from}].push_back(&r);
            }
        }
        std::set<Node> done;
        std::vector<Node> path;
        std::vector<const Group::Read*> via;
        std::optional<std::string> found;
        std::function<void(const Node&)> visit = [&](const Node& n) {
            if (found || done.contains(n)) return;
            if (auto at = std::find(path.begin(), path.end(), n); at != path.end()) {
                const std::size_t first = static_cast<std::size_t>(at - path.begin());
                std::string s = std::format("a cycle of artifacts that read each other: the artifact \"{}\" of \"{}\"", n.second, n.first);
                for (std::size_t k = first; k < via.size(); ++k) {
                    s += std::format("{} reads the artifact \"{}\" of \"{}\" ({})", k == first ? "" : ", which", via[k]->artifact, via[k]->to,
                                     via[k]->where);
                }
                found = s;
                return;
            }
            auto it = edges.find(n);
            if (it == edges.end()) return;
            path.push_back(n);
            for (const Group::Read* r : it->second) {
                via.push_back(r);
                visit({r->to, r->artifact});
                via.pop_back();
            }
            path.pop_back();
            done.insert(n);
        };
        for (const auto& [n, rs] : edges) visit(n);
        return found;
    }

    // Evaluates a task instance together with those that require it back
    // (ENGINE-019): in rounds, each task instance in its own job, each
    // round with what the round before found of the others' own artifacts,
    // until a round finds what the one before did. A task instance whose
    // evaluation fails in a round is tried again in the next, as long as
    // another's artifacts changed; when nothing changes any more, an error
    // fails it. Nothing when it is evaluated, with the last round's
    // evaluation kept as round left it; else what its evaluation ends with.
    std::optional<JobError> evaluateGrouped(Group& g, const std::string& name, const std::string& task,
                                            const std::function<RoundEnd(const GroupInputs*)>& round, std::shared_ptr<Own>& own,
                                            const dsl::DirectReads& directReads, const std::map<std::string, std::string>& directInstance) {
        for (std::size_t r = 0;; ++r) {
            std::shared_ptr<const GroupInputs> in;
            {
                std::lock_guard lock(mu_);
                in = groupInputsLocked(g, r);
            }
            own.reset();
            RoundEnd end = round(in.get());
            std::shared_ptr<Own> mine = std::move(own);
            if (end.done) {
                if (!end.err) return JobError(std::nullopt);  // the build stopped
                mine = std::make_shared<Own>();
                mine->error = *end.err;
            }
            mine->view.info.name = name;
            mine->view.info.task = task;
            std::vector<Group::Read> reads;
            for (const auto& x : directReads.reads) {
                auto to = directInstance.find(x.task);
                if (to == directInstance.end()) continue;
                reads.push_back(Group::Read{x.from, to->second, x.artifact, std::format("{}:{}:{}", x.file, x.pos.line, x.pos.col)});
            }
            std::lock_guard lock(mu_);
            if (g.rounds.size() <= r) g.rounds.resize(r + 1);
            g.rounds[r][name] = std::move(mine);
            g.reads[name].swap(reads);
            // The last one to end the round wakes the others.
            if (g.rounds[r].size() >= g.members.size()) grouped_.Broadcast();
            while (g.rounds[r].size() < g.members.size() && !g.failed && !stopped_) grouped_.Wait();
            if (stopped_) return JobError(std::nullopt);
            if (g.failed) return JobError(groupFailed(*g.failed, name));
            if (r == 0) continue;
            // Every member decides the same from the same rounds.
            const Group::Verdict& v = verdictLocked(g, r);
            const std::string& first = *g.members.begin();
            if (!v.same) {
                // Each round settles at least the artifacts that read
                // nothing unsettled, so more rounds than there are
                // artifacts means values that depend on themselves.
                if (r <= v.artifacts + g.members.size() + 2) continue;
                if (name != first) return afterGroupFailureLocked(g, name);
                std::string names;
                for (const auto& m : g.members) names += (names.empty() ? "" : ", ") + std::format("\"{}\"", m);
                return JobError(std::format("the artifacts of the task instances {}, which require each other, read each other: their values "
                                            "keep changing as they are evaluated",
                                            names));
            }
            if (const Own& o = *g.rounds[r].at(name); !o.ok) return JobError(o.error);
            if (v.failed) return afterGroupFailureLocked(g, name);
            if (v.cycle) {
                if (name != first) return afterGroupFailureLocked(g, name);
                return JobError(*v.cycle);
            }
            // Each one's record holds its last round before another reads it.
            return groupStepLocked(g, name, "evaluated");
        }
    }

    // What the round r of a group found, once each member has ended it:
    // found by the first member that asks, as each would find the same
    // from the same rounds. Called with mu_ held.
    const Group::Verdict& verdictLocked(Group& g, std::size_t r) {
        if (g.verdicts.size() <= r) g.verdicts.resize(r + 1);
        if (g.verdicts[r]) return *g.verdicts[r];
        Group::Verdict v;
        v.same = true;
        const auto& now = g.rounds[r];
        const auto& before = g.rounds[r - 1];
        // Both hold every member, in the order of their names.
        for (auto a = now.begin(), b = before.begin(); a != now.end(); ++a, ++b) {
            v.same = v.same && a->second->Same(*b->second);
            v.artifacts += a->second->view.exports.size() + a->second->view.session.size();
            v.failed = v.failed || !a->second->ok;
        }
        if (v.same && !v.failed) v.cycle = artifactCycle(g);
        g.verdicts[r] = std::move(v);
        return *g.verdicts[r];
    }

    // The named artifact of a task instance that holds an output of the
    // job id, if one does. Called with mu_ held.
    std::string artifactOf(const std::string& instance, const std::string& id) {
        std::function<bool(const dsl::Value&)> holds = [&](const dsl::Value& v) {
            if (v.producer == id) return true;
            for (const auto& item : v.items) {
                if (holds(item)) return true;
            }
            for (const auto& [k, item] : v.entries) {
                if (holds(item)) return true;
            }
            return false;
        };
        auto it = instances_.find(instance);
        if (it == instances_.end()) return {};
        for (const auto& [art, fields] : it->second.exports) {
            for (const auto& [f, v] : fields) {
                if (holds(v)) return art;
            }
        }
        return {};
    }

    // A cycle of the declared jobs of task instances that require each
    // other, each reading an output of the next (ENGINE-019 rule 10,
    // ENGINE-INV-001): the error, naming the jobs in order and the artifact
    // of each that the one before reads. Two members that both provide
    // C++20 modules are one too: the job that creates the compiles of each
    // waits for the other's (CXX-006). Called with mu_ held.
    std::optional<std::string> jobCycleLocked(const Group& g) {
        // The members' jobs by number, given as the search reaches them,
        // so that it compares no job's id twice: none for a job that isn't
        // a member's.
        constexpr std::size_t none = static_cast<std::size_t>(-1);
        std::unordered_map<std::string_view, std::size_t> numbers;
        struct Node {
            const std::string* id;
            const Declared* d;
            int state = 0;  // 1 on the path, 2 done
        };
        std::vector<Node> nodes;
        auto number = [&](const std::string& id) {
            if (auto it = numbers.find(id); it != numbers.end()) return it->second;
            auto d = declared_.find(id);
            const bool member = d != declared_.end() && g.members.contains(d->second.instance);
            const std::size_t n = member ? nodes.size() : none;
            if (member) nodes.push_back(Node{&d->first, &d->second});
            numbers.emplace(member ? std::string_view(d->first) : std::string_view(id), n);
            return n;
        };
        std::vector<std::size_t> path;
        std::optional<std::string> found;
        // The search from one job, each job's producers in the order of
        // their ids.
        auto visit = [&](std::size_t from) {
            if (nodes[from].state != 0) return;
            std::vector<std::pair<std::size_t, std::set<std::string>::const_iterator>> stack;
            auto enter = [&](std::size_t n) {
                nodes[n].state = 1;
                path.push_back(n);
                stack.emplace_back(n, nodes[n].d->producers.begin());
            };
            enter(from);
            while (!stack.empty()) {
                const std::size_t n = stack.back().first;
                if (stack.back().second == nodes[n].d->producers.end()) {
                    nodes[n].state = 2;
                    path.pop_back();
                    stack.pop_back();
                    continue;
                }
                const std::string& p = *stack.back().second++;
                // Its own output, as an artifact of another member names it
                // (a shared library's runtime): the cycle through that
                // member's job is the one to name.
                if (p == *nodes[n].id) continue;
                const std::size_t to = number(p);
                if (to == none || nodes[to].state == 2) continue;
                if (nodes[to].state == 0) {
                    enter(to);
                    continue;
                }
                std::vector<std::size_t> cycle(std::find(path.begin(), path.end(), to), path.end());
                cycle.push_back(to);
                std::string s = "a dependency cycle: ";
                for (std::size_t k = 0; k < cycle.size(); ++k) {
                    const Declared& d = *nodes[cycle[k]].d;
                    if (k > 0) {
                        std::string art = artifactOf(d.instance, *nodes[cycle[k]].id);
                        if (!art.empty()) s += std::format(" -> the artifact \"{}\" of \"{}\"", art, d.instance);
                        s += " -> ";
                    }
                    s += std::format("the job \"{}\"", d.req.name);
                }
                found = s;
                return;
            }
        };
        for (const auto& m : g.members) {
            for (const auto& id : declaredOf(m)) {
                if (found) break;
                if (const std::size_t n = number(id); n != none) visit(n);
            }
        }
        if (found) return found;
        std::vector<std::string> modules;
        for (const auto& m : g.members) {
            if (instances_.at(m).exports.contains("modules")) modules.push_back(m);
        }
        if (modules.size() > 1) {
            return std::format("a dependency cycle: the task instances \"{}\" and \"{}\" require each other and both provide C++ modules, so the "
                               "compiles of each wait for the other's modules",
                               modules[0], modules[1]);
        }
        return std::nullopt;
    }

    // ---- kept evaluations (ENGINE-020, ADR-0025)

    // Parses a recipe file, and notes the hash of its text: what a kept
    // evaluation of a task it defines is valid for (rule 2 a and b).
    std::variant<dsl::File, std::string> parsedRecipe(const std::string& rel) {
        ident::Digest d{};
        auto r = parseRecipe(root_, rel, opts_.sources, &d);
        if (std::holds_alternative<dsl::File>(r)) {
            std::lock_guard lock(keptEvalMu_);
            recipeDigests_[rel] = d;
        }
        return r;
    }

    // Where kept evaluations are, or null: in the local cache directory,
    // for this build of Jolt, which the hash of its program tells from any
    // other (rule 6).
    const keep::Store* keptStore() {
        std::lock_guard lock(keptEvalMu_);
        if (!keptStoreMade_) {
            keptStoreMade_ = true;
            auto [exe, err] = os::Executable();
            std::optional<ident::Digest> build;
            if (!err) build = executor_ ? executor_->Index().Hash(exe.str()) : ident::HashFile(exe.str());
            if (build) {
                keptStore_.emplace(opts_.cache_dir.empty() ? cache::DefaultDirectory() : opts_.cache_dir, root_, *build);
                keptBlobs_.emplace(&*keptStore_, &keptMemo_);
            }
        }
        return keptStore_ ? &*keptStore_ : nullptr;
    }

    // What every evaluation of the workspace may have read of its recipes
    // besides its own task's (rule 2 a and b): each rules, classes and
    // workspace file, each recipe that defines a preset, and the names of
    // the tasks, which an evaluation asks for (DSL-030). Waits until every
    // recipe is parsed and every component expanded.
    ident::Digest keptWorkspaceDigest() {
        std::lock_guard lock(mu_);
        while (!(parsing_ == 0 && expanding_ == 0) && !stopped_) changed_.Wait();
        std::lock_guard kept(keptEvalMu_);
        if (keptWorkspace_) return *keptWorkspace_;
        std::set<std::string> presetFiles;
        for (const auto& [ws, scope] : presets_) {
            if (ws == builtinScope) continue;
            for (const auto& [n, p] : scope) presetFiles.insert(p.file);
        }
        keep::Writer w;
        for (const auto& [rel, d] : recipeDigests_) {
            if (dsl::KindOf(rel) == dsl::FileKind::build && !presetFiles.contains(rel)) continue;
            keep::Put(w, rel);
            keep::Put(w, d);
        }
        keep::Put(w, std::string("tasks"));
        for (const auto& [n, t] : tasks_) {
            keep::Put(w, n);
            keep::Put(w, t.file);
        }
        for (const auto& [ws, scope] : hidden_) {
            keep::Put(w, ws);
            for (const auto& [n, t] : scope) {
                keep::Put(w, n);
                keep::Put(w, t.file);
            }
        }
        ident::Digest d = ident::HashBytes(w.out);
        if (!stopped_) keptWorkspace_ = d;
        return d;
    }

    ident::Digest keptConfigDigest(const dsl::Config& cfg) {
        {
            std::lock_guard lock(keptEvalMu_);
            if (auto it = keptConfigs_.find(&cfg); it != keptConfigs_.end()) return it->second;
        }
        ident::Digest d = keep::DigestOf(cfg, &keptMemo_);
        std::lock_guard lock(keptEvalMu_);
        keptConfigs_.emplace(&cfg, d);
        return d;
    }

    // What a task instance gives one that requires it, as a hash (rule 2
    // i), or nothing if that can't be told. Of task instances that require
    // each other, each gives what they all do.
    std::optional<ident::Digest> givesOf(const Instance& inst) {
        std::lock_guard lock(mu_);
        auto g = groupOf_.find(inst.info.name);
        if (g == groupOf_.end()) return inst.own_gives;
        keep::Writer w;
        for (const auto& m : g->second->members) {
            const Instance& mi = instances_.at(m);
            if (!mi.own_gives) return std::nullopt;
            keep::Put(w, m);
            keep::Put(w, *mi.own_gives);
        }
        keep::Put(w, inst.info.name);
        return ident::HashBytes(w.out);
    }

    // The items that a kept evaluation of a task instance is kept under
    // (rule 2 a to c, h and i), each with a hash and named as -vv names
    // it (rule 9); what the evaluation reads of the disk is checked once
    // it is found (keptInvalid). Nothing if an item can't be told: then
    // the task instance isn't kept.
    using KeptItems = std::vector<std::pair<std::string, ident::Digest>>;
    static constexpr const char* requiresItem = "its requires changed";

    // What an evaluation looked up in the workspace by name (rule 2 a and
    // b), with what it found, as a hash: the file that defines a rule, a
    // preset or a host program, or that none does; whether a task or a
    // task-scope address exists. Checked once a kept evaluation is found
    // (keptInvalid), by looking each up again, which waits for no more of
    // the workspace than evaluating does.
    struct KeptLookup {
        enum Kind : std::uint8_t { rule, host, preset, declared, task };
        std::uint8_t kind = rule;
        std::string ws, name;
        ident::Digest answer{};
    };
    struct LookupRecord {
        gopp::sync::Mutex mu;
        bool on = true;  // off once the evaluation is over: the jobs a for each creates later are evaluated without it
        std::map<std::tuple<std::uint8_t, std::string, std::string>, ident::Digest> seen;
        void Add(std::uint8_t kind, const std::string& ws, const std::string& name, const ident::Digest& answer) {
            std::lock_guard lock(mu);
            if (on) seen.try_emplace({kind, ws, name}, answer);
        }
    };
    // The answer for a definition of a file, or for none.
    ident::Digest definedIn(const std::string* file) {
        if (!file) return ident::HashBytes("none");
        std::lock_guard lock(keptEvalMu_);
        auto it = recipeDigests_.find(*file);
        // One that no recipe file defines is this build of Jolt's own.
        return it == recipeDigests_.end() ? ident::HashBytes("builtin " + *file) : it->second;
    }
    static ident::Digest whether(bool b) { return ident::HashBytes(b ? "yes" : "no"); }
    std::optional<dsl::HostDef> hostFor(const std::string& ws, const std::string& n) {
        // doxygen and dot, and the lint presets' programs, if the
        // workspace doesn't define them (DOCS-002 rule 9, LINT-001
        // rule 13).
        auto h = waitFor(hosts_, ws, n);
        if (!h) h = docs::FallbackHost(n);
        return h ? h : lint::FallbackHost(n);
    }
    // The answer of a lookup now.
    ident::Digest lookupNow(const KeptLookup& l) {
        switch (l.kind) {
        case KeptLookup::rule: {
            auto d = waitFor(rules_, l.ws, l.name);
            return definedIn(d ? &d->file : nullptr);
        }
        case KeptLookup::host: {
            auto d = hostFor(l.ws, l.name);
            return definedIn(d ? &d->file : nullptr);
        }
        case KeptLookup::preset: {
            auto d = waitFor(presets_, l.ws, l.name);
            return definedIn(d ? &d->file : nullptr);
        }
        case KeptLookup::declared: return whether(declaredAnywhere(l.name));
        default: return whether(resolveTask(l.ws, l.name).has_value());
        }
    }
    std::optional<KeptItems> keptItems(const std::string& name, const dsl::TaskDef& def, const dsl::BoundParams& params, const dsl::Config& cfg,
                                       const std::vector<std::pair<std::string, bool>>& deps, const std::vector<const Instance*>& evaluated) {
        KeptItems items;
        std::set<std::string> files{def.file};
        if (def.ast) files.insert(def.ast->path);
        for (const auto& k : def.keep) {
            if (k) files.insert(k->path);
        }
        for (const auto& p : def.parts) {
            if (!p.file.empty()) files.insert(p.file);
            if (!p.component_file.empty()) files.insert(p.component_file);
        }
        // An override's presets are looked up apart from the evaluation's
        // own (DSL-028): for a task with one, every rules, classes and
        // workspace file counts, as amending it waited for them all.
        const bool overridden = std::any_of(def.parts.begin(), def.parts.end(), [](const dsl::TaskPart& p) { return p.override_; });
        std::optional<ident::Digest> ws;
        if (overridden) ws = keptWorkspaceDigest();
        {
            std::lock_guard lock(keptEvalMu_);
            for (const auto& f : files) {
                auto it = recipeDigests_.find(f);
                if (it == recipeDigests_.end()) return std::nullopt;
                items.emplace_back(std::format("its recipe file {} changed", f), it->second);
            }
        }
        if (ws) items.emplace_back("a rules, classes or workspace file, a preset, or the tasks of the workspace changed", *ws);
        items.emplace_back("its parameters changed", keep::DigestOf(params, &keptMemo_));
        items.emplace_back("its configuration changed", keptConfigDigest(cfg));
        items.emplace_back("the command is another (inspect)", ident::HashBytes(inspect_ ? "inspect" : "build"));
        {
            keep::Writer w;
            keep::Put(w, name);
            for (const auto& [d, private_] : deps) {
                keep::Put(w, d);
                keep::Put(w, private_);
            }
            items.emplace_back(requiresItem, ident::HashBytes(w.out));
        }
        for (std::size_t k = 0; k < deps.size(); ++k) {
            if (!evaluated[k]) continue;  // one that requires it back: by the key of them all
            auto g = givesOf(*evaluated[k]);
            if (!g) return std::nullopt;
            items.emplace_back(std::format("\"{}\" gives it something else", deps[k].first), *g);
        }
        return items;
    }

    // The key of task instances that require each other (rule 4): one for
    // them all, made of each one's, once each has told its own; none if
    // one of them has none. Then whether each of them can use its kept
    // evaluation, once each has told whether it can.
    std::variant<JobError, std::optional<ident::Digest>> groupKeptKey(Group& g, const std::string& name, const std::optional<ident::Digest>& own) {
        std::lock_guard lock(mu_);
        g.keptKeys[name] = own;
        if (auto end = groupStepLocked(g, name, "kept key")) return *end;
        keep::Writer w;
        for (const auto& m : g.members) {
            const auto& k = g.keptKeys.at(m);
            if (!k) return std::optional<ident::Digest>{};
            keep::Put(w, m);
            keep::Put(w, *k);
        }
        keep::Put(w, name);
        return std::optional<ident::Digest>(ident::HashBytes(w.out));
    }
    std::variant<JobError, bool> groupKeptVerdict(Group& g, const std::string& name, bool ok) {
        std::lock_guard lock(mu_);
        g.keptOk[name] = ok;
        if (auto end = groupStepLocked(g, name, "kept verdict")) return *end;
        return std::all_of(g.members.begin(), g.members.end(), [&](const std::string& m) { return g.keptOk.at(m); });
    }

    // What isn't kept (rule 5): a task instance whose jobs create jobs, and
    // one whose evaluation read what a session keeps of a toolchain's
    // packages, which rule 2 doesn't name.
    static bool keepable(const dsl::TaskEvaluation& te) {
        if (!te.creating.empty() || usesPython(te) || usesPerl(te)) return false;
        for (const auto& j : te.jobs) {
            if (createsJobs(j) || j.kind.starts_with("go.") || dotnet::UsesToolchain(j) || java::UsesJdk(j.kind) || node::RunsNode(j.kind)) return false;
        }
        return true;
    }

    // What a task instance gives those that require it, as a hash: its
    // own artifacts, and what the task instances it requires give, which
    // is what it passes up of theirs. Not what it was evaluated from: a
    // recipe that changes and gives the same leaves those above it kept.
    std::optional<ident::Digest> ownGives(const std::optional<KeptItems>& items, const Evaluated& ev) {
        if (!items) return std::nullopt;
        const dsl::TaskEvaluation& te = *ev.evaluation;
        if (!te.creating.empty() || std::any_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) { return createsJobs(j); })) return std::nullopt;
        keep::Writer w;
        w.digests = true;
        w.memo = &keptMemo_;
        // Its name and requires entries, and what each of those gives.
        auto from = std::find_if(items->begin(), items->end(), [](const auto& i) { return i.first == requiresItem; });
        for (; from != items->end(); ++from) keep::Put(w, from->second);
        keep::Put(w, te.exports);
        keep::Put(w, te.session);
        keep::Put(w, ev.own_origins);
        keep::Put(w, te.env_exports);
        if (!te.env_exports.empty()) {
            for (const auto& j : te.jobs) {
                keep::Put(w, j.id);
                keep::Put(w, j.outputs);
            }
        }
        return ident::HashBytes(w.out);
    }

    static ident::Digest keptKeyOf(const KeptItems& items) {
        keep::Writer w;
        for (const auto& [what, d] : items) keep::Put(w, d);
        return ident::HashBytes(w.out);
    }

    // The name the items of a task instance's last evaluation are kept
    // under, to say which differs (rule 9).
    static std::string itemsName(const std::string& name) { return name + std::string("\0items", 6); }

    // Why no evaluation is kept under a task instance's key: the first
    // item that isn't as its last evaluation had it.
    std::string keptMissReason(const keep::Store& store, const std::string& name, const KeptItems& items) {
        auto bytes = store.Read(itemsName(name), ident::Digest{});
        KeptItems last;
        if (!bytes || !keep::Decode(*bytes, last)) return "no evaluation of it is kept";
        for (std::size_t k = 0; k < items.size(); ++k) {
            if (k < last.size() && last[k] == items[k]) continue;
            // An item of another name: one that was added, or left.
            if (k < last.size() && last[k].first != items[k].first) return "what it is evaluated from changed";
            return items[k].first;
        }
        return "what it is evaluated from changed";
    }

    // What a glob a kept evaluation made matches now, as its answer
    // (rule 3): from the workspace index's snapshot, once it is made, for
    // the directories the walk listed, and from the disk for the others
    // (hidden and excluded ones, other workspaces' roots) and until then;
    // it doesn't wait for the walk. A pattern answered with the snapshot is
    // answered once per build.
    std::string globNow(const std::string& pattern) {
        if (!executor_) return dsl::DiskAnswer(dsl::DiskRead::Kind::glob, pattern, root_);
        const ident::WorkspaceIndex* index = &executor_->Index();
        if (!index->Listable()) return dsl::DiskAnswer(dsl::DiskRead::Kind::glob, pattern, root_);
        {
            std::lock_guard lock(globsNowMu_);
            if (auto it = globsNow_.find(pattern); it != globsNow_.end()) return it->second;
        }
        const dsl::GlobLister lister = [index](const std::string& rel, const std::function<void(std::string_view, bool, bool)>& each) {
            return index->List(rel, [&](std::string_view name, ident::IndexType type) {
                each(name, type == ident::IndexType::directory, type == ident::IndexType::file);
            });
        };
        std::string answer = dsl::DiskAnswer(dsl::DiskRead::Kind::glob, pattern, root_, &lister);
        std::lock_guard lock(globsNowMu_);
        globsNow_.emplace(pattern, answer);
        return answer;
    }

    // Why a kept evaluation can't be used, if it can't: a read of the disk
    // that has another answer now (rule 2 d and e), or a toolchain or root
    // image from a task that isn't as it was (rule 2 f).
    std::optional<std::string> keptInvalid(JobContext& ctx, const dsl::Config& cfg, const Instance* self, const std::string& ws,
                                           const std::vector<dsl::DiskRead>& disk, const std::vector<KeptLookup>& lookups, const Evaluated& ev) {
        for (const auto& l : lookups) {
            if (lookupNow(l) == l.answer) continue;
            switch (l.kind) {
            case KeptLookup::rule: return std::format("the rule {} it uses is another, or its rules file changed", l.name);
            case KeptLookup::host: return std::format("the host program {} it uses is defined otherwise", l.name);
            case KeptLookup::preset: return std::format("the preset {} it uses is another, or its file changed", l.name);
            case KeptLookup::declared: return std::format("whether a rule or use block declares {} changed", l.name);
            default: return std::format("whether the workspace has a task {} changed", l.name);
            }
        }
        for (const auto& r : disk) {
            if ((r.kind == dsl::DiskRead::Kind::glob ? globNow(r.path) : dsl::DiskAnswer(r.kind, r.path, root_)) == r.answer) continue;
            switch (r.kind) {
            case dsl::DiskRead::Kind::glob: return std::format("glob(\"{}\") matches other files", r.path);
            case dsl::DiskRead::Kind::file: return std::format("the file {} changed", shownPath(r.path));
            case dsl::DiskRead::Kind::below:
            case dsl::DiskRead::Kind::below_links: return std::format("the files below {} are others", shownPath(r.path));
            default: return std::format("{} is no longer what it was", shownPath(r.path));
            }
        }
        std::optional<TaskToolchain> tt;
        if (const dsl::Toolchain* t = cfg.CxxToolchain(); t && !t->task.empty()) {
            auto found = toolchainFromTask(ctx, cfg, t->task, self);
            if (std::holds_alternative<std::string>(found)) return std::format("the toolchain task \"{}\" can't be used", t->task);
            tt = std::get<TaskToolchain>(found);
        }
        if (keep::DigestBytes(tt, &keptMemo_) != keep::DigestBytes(ev.task_toolchain, &keptMemo_)) return "its toolchain's task gives something else";
        std::optional<RootImage> root;
        if (cfg.root) {
            auto found = rootImage(ctx, cfg, self);
            if (std::holds_alternative<std::string>(found)) return "its root image can't be used";
            root = std::get<RootImage>(found);
        }
        if (keep::DigestBytes(root, &keptMemo_) != keep::DigestBytes(ev.image_root, &keptMemo_)) return "its root image is another";
        // Each check it read is the job it was: its fingerprint, computed
        // as its lookup would compute it, is the recorded one (DSL-044
        // rule 12, ENGINE-020 rule 2 j).
        for (const auto& c : ev.checks) {
            auto now = checkFingerprintNow(c.call, cfg, ws, self->info.name, tt, root);
            if (!now || *now != c.fingerprint) {
                return std::format("the check {} is another job: the toolchain, or what the check compiles and links with, changed", c.call.Shown());
            }
        }
        return std::nullopt;
    }

    // ---- checks (DSL-044, CXX-019)

    // The check job of a call in the configuration cfg, as it is declared:
    // its request and its job, whose id is the same for every call that
    // gives the job, in whatever task instance (rule 5). instance is the
    // task instance its line names (rule 9). An error for a configuration
    // without a gcc, clang or msvc toolchain (CXX-019 rule 1) and for a
    // system library that isn't defined.
    std::variant<Declared, std::string> checkDeclared(const dsl::CheckCall& call, const dsl::Config& cfg, const std::string& ws,
                                                      const std::string& instance, const std::optional<TaskToolchain>& tt,
                                                      const std::optional<RootImage>& root) {
        cxx::Context cc;
        if (auto tc = cfg.attrs.find("toolchain"); tc != cfg.attrs.end()) cc.toolchain = tc->second.Plain();
        cc.target_os = cfg.attrs.at("os").Plain();
        cc.target_arch = cfg.attrs.at("arch").Plain();
        cc.exec_os = cfg.exec_os;
        cc.exec_arch = cfg.exec_arch;
        cc.sysroot = (tt && tt->sysroot) || cfg.attrs.contains("sysroot");
        if (tt) {
            cc.toolchain_incpaths = tt->incpaths;
            cc.toolchain_libpaths = tt->libpaths;
        }
        cc.config_name = cfg.name;
        cxx::Check check;
        check.language = call.language;
        check.function = call.function;
        check.args = call.args;
        check.includes = call.includes;
        check.prefix = call.prefix;
        cxx::CheckSettings set;
        set.std = call.std;
        set.defines = call.defines;
        set.flags = call.flags;
        set.ldflags = call.ldflags;
        Declared d;
        std::string key = cfg.name;
        auto add = [&](std::string_view part) {
            key += '\0';
            key += part;
        };
        auto addAll = [&](const std::vector<std::string>& parts) {
            add(std::to_string(parts.size()));
            for (const auto& x : parts) add(x);
        };
        add(call.language);
        add(call.function);
        addAll(call.args);
        addAll(call.includes);
        addAll(call.defines);
        addAll(call.flags);
        addAll(call.ldflags);
        add(call.prefix);
        add(call.std);
        // The system libraries it requires, as a task that requires them
        // gets them (CXX-019 rule 2): the libs of one that names them, and
        // for one that a pkg-config module describes, its flags and
        // libraries where the job runs (PKGCONFIG-002).
        for (const auto& lib : call.syslibs) {
            auto def = waitFor(syslibs_, ws, lib);
            if (!def) return std::format("there is no system library named \"syslib.{}\"", lib);
            add("syslib " + lib);
            add(def->pkgconfig);
            addAll(def->libs);
            if (!def->pkgconfig.empty()) {
                AddSyslibModule(d.req.syslib_modules, lib, def->pkgconfig);
            } else {
                d.req.syslibs[lib] = def->libs;
                for (const auto& l : def->libs) set.libs.push_back(l);
            }
        }
        auto cmd = cxx::CheckCommand(check, set, cc);
        if (auto* e = std::get_if<std::string>(&cmd)) return *e;
        cxx::Command& c = std::get<cxx::Command>(cmd);
        const cxx::CheckPlan plan = cxx::PlanCheck(check, cc.toolchain);
        // The library cc.has_library names counts as a system library's
        // does: by the file it resolves to, or that it resolves to none
        // (CXX-019 rules 12 and 14).
        if (!plan.library.empty()) d.req.syslibs["cc.has_library"] = {plan.library};
        dsl::DeclaredJob job;
        job.id = std::string(cxx::CheckKind) + "/" + ident::Hex(ident::HashBytes(key));
        job.kind = cxx::CheckKind;
        job.file = call.file;
        job.pos = call.pos;
        job.outputs = c.outputs;
        job.outputs.push_back(cxx::CheckLogFile);
        job.run.Mut() = std::move(c.run);
        job.steps = std::move(c.steps);
        job.files = std::move(c.files);
        job.language = c.language;
        job.fields["function"] = dsl::Value::String(call.function);
        job.fields["language"] = dsl::Value::String(call.language);
        {
            std::vector<dsl::Value> args;
            for (const auto& a : call.args) args.push_back(dsl::Value::String(a));
            job.fields["args"] = dsl::Value::List(std::move(args));
        }
        job.fields["links"] = dsl::Value::String(plan.step == cxx::CheckStep::link ? "true" : "false");
        d.req.name = std::format("{} {} {}", instance, cxx::CheckKind, call.Shown());
        d.req.config = &cfg;
        if (!logDir_.empty()) {
            d.req.log_file = filepath::Join(logDir_, encode(cfg.name), std::string(cxx::CheckKind), job.id.substr(job.id.find('/') + 1, 16) + ".log").str();
        }
        // The toolchain's files, with what its task exports (DSL-016), and
        // the image of a configuration with a root (SANDBOX-008): the job
        // waits for the jobs that produce them, and for nothing else
        // (DSL-044 rule 8).
        withToolchainAndEnv(d, tt, tt ? tt->env : std::vector<ExportedEnv>{});
        withRoot(d, root);
        d.job = std::make_shared<dsl::DeclaredJob>(std::move(job));
        return d;
    }

    // The check job of a call, declared and needed: looked up, and run if
    // no cache has it, as any job (rule 4), once for the build (rule 5).
    std::variant<std::shared_ptr<CheckState>, std::string> checkJob(const dsl::CheckCall& call, const dsl::Config& cfg, const std::string& ws,
                                                                    const std::string& instance, const std::optional<TaskToolchain>& tt,
                                                                    const std::optional<RootImage>& root) {
        auto made = checkDeclared(call, cfg, ws, instance, tt, root);
        if (auto* e = std::get_if<std::string>(&made)) return *e;
        Declared& d = std::get<Declared>(made);
        const std::string id = d.job->id;
        std::lock_guard lock(mu_);
        if (auto it = checks_.find(id); it != checks_.end()) return it->second;
        auto st = std::make_shared<CheckState>();
        st->id = id;
        st->name = d.req.name;
        // It belongs to no task instance: a stand-in holds it, as each of
        // the engine's jobs is of one.
        Instance inst;
        inst.info.name = id;
        inst.info.task = cxx::CheckKind;
        inst.info.config = cfg.name;
        inst.state = Instance::State::evaluated;
        inst.check = true;
        inst.info.jobs.push_back(*d.job);
        instances_.emplace(id, std::move(inst));
        d.instance = id;
        declared_.insert_or_assign(id, std::move(d));
        checks_.emplace(id, st);
        // Its result is read once it has run or hit; cancelled with it,
        // the evaluations that wait stop waiting.
        const JobId job = need(id);
        build_.Add(JobSpec{"check", st->name, {job},
                           [this, st](JobContext&) -> JobError {
                               checkEnded(*st);
                               return std::nullopt;
                           },
                           false, [st] { st->Fail({}); }});
        return st;
    }

    // Reads the result of a check job that has run or hit, from its
    // artifact in the local cache, fetched from the shared cache if only
    // that has it.
    void checkEnded(CheckState& st) {
        {
            std::lock_guard lock(st.mu);
            if (st.done) return;
        }
        auto fp = fingerprintOf(st.id);
        if (fp.cancelled) return st.Fail({});
        if (fp.error) return st.Fail(*fp.error);
        if (!fp.fingerprint) return st.Fail(std::format("{}: it has no fingerprint", st.name));
        const std::string hex = ident::Hex(*fp.fingerprint);
        if (!cache_->Contains(hex) && !(shared_ && shared_->Fetch(*fp.fingerprint, st.name, stopCtx_.first))) {
            return st.Fail(stopping_ ? std::string() : std::format("{}: its artifact isn't in the local cache or the shared cache", st.name));
        }
        std::string why;
        auto text = readOutput(*fp.fingerprint, cxx::CheckResultFile, why);
        if (!text) return st.Fail(std::format("{}: its result can't be read: {}", st.name, why));
        while (!text->empty() && (text->back() == '\n' || text->back() == '\r')) text->pop_back();
        st.End(std::move(*text), hex);
    }

    // A check job's failure fails the evaluations that read its result
    // (rule 6), and nothing by itself (rule 7): its job ends as succeeded,
    // without an artifact. The error of any other job is its own.
    JobError unlessCheck(const std::string& id, JobError error) {
        if (!error) return error;
        std::shared_ptr<CheckState> st;
        {
            std::lock_guard lock(mu_);
            if (auto it = checks_.find(id); it != checks_.end()) st = it->second;
        }
        if (!st) return error;
        st->Fail(*error);
        return std::nullopt;
    }

    // The toolchain and the image that a configuration takes from tasks,
    // which the check jobs of a task instance wait for (rule 8): an error,
    // empty if the build stopped, or nothing. Called with ic.mu held.
    std::optional<std::string> checkToolchain(InstanceChecks& ic) {
        if (ic.known) return std::nullopt;
        const dsl::Config& cfg = *ic.cfg;
        const dsl::Toolchain* t = cfg.CxxToolchain();
        const bool fromTask = t && !t->task.empty();
        if ((fromTask || cfg.root) && !ic.ctx) return std::string("the toolchain of its configuration isn't known");
        if (fromTask) {
            auto tt = toolchainFromTask(*ic.ctx, cfg, t->task, ic.self);
            if (auto* e = std::get_if<std::string>(&tt)) return *e;
            ic.toolchain = std::get<TaskToolchain>(std::move(tt));
        }
        if (cfg.root) {
            auto ri = rootImage(*ic.ctx, cfg, ic.self);
            if (auto* e = std::get_if<std::string>(&ri)) return e->empty() ? *e : std::format("{}: {}", ic.instance, *e);
            ic.root = std::get<RootImage>(std::move(ri));
        }
        ic.known = true;
        return std::nullopt;
    }

    // What names a check for jolt lsp (rule 11): its configuration and
    // everything of its call.
    static std::string checkKey(const std::string& config, const dsl::CheckCall& c) {
        std::string k = config;
        auto add = [&](std::string_view s) {
            k += '\x1f';
            k += s;
        };
        auto list = [&](const std::vector<std::string>& v) {
            k += '\x1e';
            for (const auto& s : v) add(s);
        };
        add(c.language);
        add(c.function);
        list(c.args);
        list(c.includes);
        list(c.defines);
        list(c.flags);
        list(c.ldflags);
        add(c.prefix);
        add(c.std);
        list(c.syslibs);
        return k;
    }

    // Records a check that an evaluation read, for jolt lsp, once.
    void checkRead(const dsl::Config& cfg, const dsl::CheckCall& call, CheckAnswer::State state, const std::string& text) {
        if (!check_ && !recipeChecks_) return;
        CheckAnswer a;
        a.key = checkKey(cfg.name, call);
        a.config = cfg.name;
        a.call = call.Shown();
        a.file = call.file;
        a.line = call.pos.line;
        a.col = call.pos.col;
        a.state = state;
        (state == CheckAnswer::State::failed ? a.error : a.result) = text;
        std::lock_guard lock(checkAnswersMu_);
        for (auto& have : checkAnswers_) {
            if (have.key != a.key) continue;
            // An answer counts over none.
            if (have.state == CheckAnswer::State::missing && state != CheckAnswer::State::missing) have = std::move(a);
            return;
        }
        checkAnswers_.push_back(std::move(a));
    }

    // The error of a task instance whose evaluation for diagnostics read a
    // check without an answer, or requires one that did: jolt lsp reports
    // nothing for it (rule 11). Called with mu_ held.
    std::string pendingCheckLocked(const std::string& instance) {
        pendingInstances_.insert(instance);
        return std::string(PendingCheck) + instance;
    }
    std::string pendingCheck(const std::string& instance) {
        std::lock_guard lock(mu_);
        return pendingCheckLocked(instance);
    }

    // The value of a check's result, or the error of one that isn't of
    // the function's type.
    static std::variant<dsl::Value, std::string> checkValue(const dsl::CheckFunction& fn, const std::string& result, const std::string& instance,
                                                            const std::string& shown) {
        switch (fn.result) {
        case dsl::CheckFunction::Result::boolean:
            if (result != "true" && result != "false") return std::format("{}: the check {} gave \"{}\", which is no bool", instance, shown, result);
            return dsl::Value::Bool(result == "true");
        case dsl::CheckFunction::Result::integer: {
            std::int64_t n = 0;
            auto [end, ec] = std::from_chars(result.data(), result.data() + result.size(), n);
            if (ec != std::errc() || end != result.data() + result.size()) {
                return std::format("{}: the check {} gave \"{}\", which is no int", instance, shown, result);
            }
            return dsl::Value::Int(n);
        }
        case dsl::CheckFunction::Result::string: return dsl::Value::String(result);
        }
        return dsl::Value::String(result);
    }

    // The result of a check call in the evaluation of a task instance,
    // which waits for the check job (rule 1), or the error the evaluation
    // fails with at the call.
    std::variant<dsl::Value, std::string> askCheck(InstanceChecks& ic, const dsl::CheckCall& call) {
        const std::string shown = call.Shown();
        const dsl::CheckFunction* fn = dsl::FindCheckFunction(call.function);
        if (!fn) return std::format("{} is no check function", shown);
        if (check_) {
            // Diagnostics run no job (IDE-001 rule 4): the answer is the
            // one jolt lsp has, from the local cache or from the check job
            // it ran in the background (rule 11).
            const CheckAnswer* have = nullptr;
            if (opts_.check_answers) {
                if (auto it = opts_.check_answers->find(checkKey(ic.cfg->name, call)); it != opts_.check_answers->end()) have = &it->second;
            }
            if (have && have->state == CheckAnswer::State::answered) {
                checkRead(*ic.cfg, call, CheckAnswer::State::answered, have->result);
                return checkValue(*fn, have->result, ic.instance, shown);
            }
            if (have && have->state == CheckAnswer::State::failed) {
                checkRead(*ic.cfg, call, CheckAnswer::State::failed, have->error);
                return std::format("{}: the check {} has no result: {}", ic.instance, shown, have->error);
            }
            checkRead(*ic.cfg, call, CheckAnswer::State::missing, {});
            std::lock_guard lock(ic.mu);
            ic.pending = true;
            return std::format("the check {} has no result yet", shown);
        }
        std::optional<TaskToolchain> tt;
        std::optional<RootImage> root;
        {
            std::lock_guard lock(ic.mu);
            if (auto e = checkToolchain(ic)) {
                if (e->empty()) ic.stopped = true;
                return e->empty() ? std::format("the build stopped before the check {} had a result", shown) : *e;
            }
            tt = ic.toolchain;
            root = ic.root;
        }
        auto job = checkJob(call, *ic.cfg, ic.ws, ic.instance, tt, root);
        if (auto* e = std::get_if<std::string>(&job)) return std::format("{}: {}", shown, *e);
        const std::shared_ptr<CheckState> st = std::get<std::shared_ptr<CheckState>>(job);
        CheckRead read;
        bool unanswered = false;
        std::string failure;
        {
            std::lock_guard lock(st->mu);
            while (!st->done) st->changed.Wait();
            unanswered = st->failed && st->error.empty();
            if (st->failed) failure = st->error;
            read.result = st->answer;
            read.fingerprint = st->fingerprint;
        }
        if (unanswered || failure == NotRun) {
            // Its job was cancelled or skipped: the build stopped, or a
            // job it waits for failed, as its toolchain's.
            checkRead(*ic.cfg, call, CheckAnswer::State::missing, {});
            bool stopped;
            {
                std::lock_guard lock(mu_);
                stopped = stopped_;
            }
            if (!stopped || failure == NotRun) {
                return std::format("{}: the check {} has no result: {}", ic.instance, shown,
                                   failure == NotRun ? "its job didn't run" : "a job that it waits for failed");
            }
            std::lock_guard lock(ic.mu);
            ic.stopped = true;
            return std::format("the build stopped before the check {} had a result", shown);
        }
        if (!failure.empty()) {
            checkRead(*ic.cfg, call, CheckAnswer::State::failed, failure);
            return std::format("{}: the check {} has no result: {}", ic.instance, shown, failure);
        }
        read.call = call;
        auto value = checkValue(*fn, read.result, ic.instance, shown);
        if (std::holds_alternative<std::string>(value)) return value;
        checkRead(*ic.cfg, call, CheckAnswer::State::answered, read.result);
        std::lock_guard lock(ic.mu);
        const bool seen = std::any_of(ic.reads.begin(), ic.reads.end(),
                                      [&](const CheckRead& r) { return r.fingerprint == read.fingerprint && r.call.Shown() == shown; });
        if (!seen) ic.reads.push_back(std::move(read));
        return value;
    }

    // The fingerprint, in hex, of the check job that a call gives now, as
    // its lookup would compute it; nothing if it can't be known. A job
    // that reads no other job's outputs is neither declared nor looked up
    // (rule 12). One of a configuration that takes its toolchain or its
    // image from a task has a fingerprint that covers theirs, which is
    // known as its lookup knows it: the job is declared and waited for.
    std::optional<std::string> checkFingerprintNow(const dsl::CheckCall& call, const dsl::Config& cfg, const std::string& ws,
                                                   const std::string& instance, const std::optional<TaskToolchain>& tt,
                                                   const std::optional<RootImage>& root) {
        auto made = checkDeclared(call, cfg, ws, instance, tt, root);
        if (std::holds_alternative<std::string>(made) || !executor_) return std::nullopt;
        Declared& d = std::get<Declared>(made);
        if (d.producers.empty()) {
            RunRequest req = d.req;
            req.job = d.job.get();
            req.salt = opts_.salt;
            req.describe = true;
            RunResult r = executor_->Run(req);
            if (r.error || r.cancelled) return std::nullopt;
            return ident::Hex(r.fingerprint);
        }
        auto job = checkJob(call, cfg, ws, instance, tt, root);
        if (std::holds_alternative<std::string>(job)) return std::nullopt;
        const std::shared_ptr<CheckState> st = std::get<std::shared_ptr<CheckState>>(job);
        std::lock_guard lock(st->mu);
        while (!st->done) st->changed.Wait();
        if (st->failed) return std::nullopt;
        return st->fingerprint;
    }

    // A path as a message shows it: relative to the workspace root.
    std::string shownPath(const std::string& p) const {
        if (p.starts_with(root_ + "/")) return p.substr(root_.size() + 1);
        return p;
    }

    // ---- a task instance's kept fingerprints (IDENT-005)

    // What a build knows of a task instance whose jobs may have kept
    // fingerprints (rule 7); under instanceKeptMu_.
    struct InstanceKept {
        // Which kept evaluation its jobs were declared from (rule 2 a),
        // once it is read or written.
        std::optional<ident::Digest> evaluation;
        std::vector<std::string> ids;  // its jobs', in the evaluation's order
        // What the lookups of its jobs read (rule 2), and why they have no
        // record, if they read what it doesn't name (rule 7).
        std::set<KeptRead> reads;
        std::map<std::string, ident::Digest> candidates;  // by job id
        // By job id, of the last time each was looked up or executed: the
        // one its fingerprint is of. A compile that is looked up before
        // the job that generates one of its candidate headers has run
        // can't count them by one hash, and can once it runs itself.
        std::map<std::string, std::string> unsupported;
        bool changed = false;  // an answer changed during the build
        // The records the local cache had of it, the most recently used
        // first, and the one it uses, or would without the check.
        std::vector<InstanceFingerprints> records;
        bool records_read = false;
        std::shared_ptr<const InstanceFingerprints> used;
    };
    gopp::sync::Mutex instanceKeptMu_;
    std::map<std::string, InstanceKept> instanceKept_;
    // The kept evaluations this build wrote, by task instance: which each
    // is (rule 2 a).
    std::map<std::string, ident::Digest> instanceEvaluations_;
    // With JOLT_CHECK_KEPT=1: the kept fingerprint each job of a task
    // instance that would use its own must have (rule 13), by job id.
    std::map<std::string, ident::Digest> instanceExpected_;

    static ident::Digest keptEvaluationId(const ident::Digest& key, std::string_view bytes) {
        ident::Hasher h;
        ident::Encoder e(h);
        e.Bytes(key);
        e.Bytes(ident::HashBytes(bytes));
        return h.Final();
    }
    void instanceEvaluationKept(const std::string& name, const ident::Digest& is) {
        std::lock_guard lock(instanceKeptMu_);
        instanceEvaluations_.insert_or_assign(name, is);
    }
    static bool instanceKind(const std::string& kind) { return kind == "cxx.compile" || kind == "cxx.archive" || kind == "cxx.link"; }

    // Rule 7: a task instance all of whose jobs are C++ compiles, archives
    // and links, in a build that looks its jobs up in the local cache; not
    // one of task instances that require each other, whose jobs are
    // declared together, nor one whose jobs run tools or programs.
    //
    // Nor one whose jobs' lookups read what a record doesn't hold yet: a
    // job of an included workspace, an image, a host program, or what
    // pkg-config answers on this machine. Which task instances these are
    // is known from their evaluations, so that one that reads their
    // outputs knows that they never use kept fingerprints (rule 4).
    bool instanceFingerprintsAllowed(const dsl::TaskEvaluation& te, const std::map<std::string, ToolFiles>& tools,
                                     const std::map<std::string, ToolFiles>& programs, bool grouped, const std::string& workspace,
                                     const dsl::Config& cfg, bool pkgconfig) const {
        if (!keptWrite_ || !cache_ || !executor_ || remote_ || inspect_ || list_ || check_ || opts_.compdb || grouped) return false;
        if (te.jobs.empty() || !te.creating.empty() || !tools.empty() || !programs.empty() || !te.tools.empty()) return false;
        if (!workspace.empty() || cfg.root || pkgconfig) return false;
        return std::all_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) {
            return instanceKind(j.kind) && !createsJobs(j) && j.hosts.empty() && j.system_programs.empty();
        });
    }

    // What a variable of the client's environment is now, as a read's
    // answer: as declareJobs and the executor give a job its value.
    ident::Digest variableNow(const std::string& name) const {
        if (opts_.environment) {
            for (const auto& [k, v] : *opts_.environment) {
                if (k == name) return ident::HashBytes(v);
            }
            return NoAnswer;
        }
        auto [v, set] = os::LookupEnv(name);
        return set ? ident::HashBytes(v.str()) : NoAnswer;
    }
    static constexpr const char* saltOption = "--salt";

    // The record of a task instance whose kept evaluation is used, if what
    // it says computing its jobs' fingerprints read is what is read now,
    // and the local cache has each job's artifact (rules 3, 4 and 6):
    // found without declaring or looking up a job. Says which, or what
    // differs, at the debug level (rule 12). The task instance's jobs are
    // traced from here on either way, for the record this build keeps.
    std::shared_ptr<const InstanceFingerprints> instanceFingerprints(const std::string& name, const dsl::Config& cfg, const dsl::TaskEvaluation& te,
                                                                     const std::optional<ident::Digest>& evaluation, JobError& failure) {
        const keep::Store* store = keptStore();
        InstanceKept kept;
        kept.evaluation = evaluation;
        for (const auto& j : te.jobs) kept.ids.push_back(j.id);
        std::shared_ptr<const InstanceFingerprints> used;
        std::string why;
        if (!evaluation || !store) {
            // Evaluated in this build: its jobs are looked up, and nothing
            // is said (rule 12).
        } else if (opts_.force) {
            why = "of --force";
        } else if (auto records = ReadInstanceFingerprints(*store, name); !records) {
            why = !os::Stat(InstanceFingerprintsFile(*store, name)).second ? "they can't be read" : "none are kept";
        } else {
            kept.records = std::move(*records);
            kept.records_read = true;
            auto it = std::find_if(kept.records.begin(), kept.records.end(), [&](const InstanceFingerprints& f) { return f.evaluation == *evaluation; });
            if (it == kept.records.end()) {
                why = "none are kept of its kept evaluation";
            } else if (auto differs = instanceRecordDiffers(name, *it, cfg, te, failure)) {
                why = *differs;
            } else {
                // The most recently used now (rule 11).
                if (it != kept.records.begin()) {
                    std::rotate(kept.records.begin(), it, it + 1);
                    WriteInstanceFingerprints(*store, name, kept.records);
                }
                if (checkKept_) {
                    used = std::make_shared<const InstanceFingerprints>(kept.records.front());
                } else {
                    // The others aren't written again (keepInstanceFingerprints).
                    used = std::make_shared<const InstanceFingerprints>(std::move(kept.records.front()));
                    kept.records.clear();
                    kept.records_read = false;
                }
            }
        }
        kept.used = used;
        {
            std::lock_guard lock(instanceKeptMu_);
            if (used && checkKept_) {
                for (const auto& j : used->jobs) instanceExpected_[j.id] = j.fingerprint;
            }
            instanceKept_.insert_or_assign(name, std::move(kept));
        }
        if (used) {
            // Its include records are used, as its artifacts (rule 8).
            if (!checkKept_) executor_->UseInstanceFingerprints(*used);
            if (opts_.verbosity >= 2) jobEmit(2, std::format("kept: {}: its kept fingerprints are used\n", name));
        } else if (!why.empty() && opts_.verbosity >= 2) {
            jobEmit(2, std::format("kept: {}: its kept fingerprints aren't used because {}\n", name, why));
        }
        return used;
    }

    // The records whose lists of candidate headers were found the same
    // (VerifiedLists): as kept, with what each of their directories is in
    // this build's workspace index, and as this build found them.
    struct ListsFound {
        ident::Digest record{};
        std::vector<std::string> dirs;  // in the order of their paths
        ident::Digest content{};
        std::vector<std::pair<ident::Digest, ident::Digest>> producers;
    };
    gopp::sync::Mutex listsMu_;
    bool listsRead_ = false;
    VerifiedLists listsKept_;
    std::vector<std::optional<ident::Digest>> listsDirsNow_;  // of listsKept_.dirs; none if it isn't one now
    std::map<std::string, ListsFound> listsNow_;

    // Reads what is kept, once, when the first record asks. Called with
    // listsMu_ held; waits for the workspace index's snapshot, as comparing
    // a list does.
    void readListsLocked() {
        if (listsRead_) return;
        listsRead_ = true;
        const keep::Store* store = keptStore();
        if (!store || !executor_) return;
        auto kept = ReadVerifiedLists(*store);
        if (!kept) return;
        listsKept_ = std::move(*kept);
        listsDirsNow_.reserve(listsKept_.dirs.size());
        for (const auto& dir : listsKept_.dirs) listsDirsNow_.push_back(executor_->DirectoryNow(dir));
    }
    // Whether a task instance's record is one whose lists were found the
    // same, when the directories that hold their files were what they are
    // now, and the local cache's artifacts that the generated ones were
    // read in hold what they held, read as comparing the lists reads them.
    bool listsFound(const std::string& name, const ident::Digest& record) {
        std::vector<std::pair<ident::Digest, ident::Digest>> producers;
        {
            std::lock_guard lock(listsMu_);
            readListsLocked();
            auto it = listsKept_.records.find(name);
            if (it == listsKept_.records.end() || it->second.record != record) return false;
            std::vector<std::pair<std::string_view, ident::Digest>> now;
            now.reserve(it->second.dirs.size());
            for (std::uint32_t dir : it->second.dirs) {
                if (!listsDirsNow_[dir]) return false;
                now.emplace_back(listsKept_.dirs[dir], *listsDirsNow_[dir]);
            }
            if (DirectoriesContent(now) != it->second.content) return false;
            producers = it->second.producers;
        }
        return std::all_of(producers.begin(), producers.end(), [&](const auto& producer) {
            auto now = executor_->ArtifactContent(producer.first);
            return now && *now == producer.second;
        });
    }
    // Its lists were compared and are the same: with the directories of
    // their files, if every one is a file of the workspace index's
    // snapshot and the snapshot has each directory.
    void listsAreFound(const std::string& name, const ident::Digest& record, Executor::CandidateDirs in,
                       const std::map<std::string, ident::Digest>& producers) {
        if (!in.in_snapshot) return;
        std::sort(in.ids.begin(), in.ids.end());
        in.ids.erase(std::unique(in.ids.begin(), in.ids.end()), in.ids.end());
        ListsFound found;
        found.record = record;
        for (std::uint32_t id : in.ids) found.dirs.push_back(executor_->CandidateDirectory(id));
        std::sort(found.dirs.begin(), found.dirs.end());
        std::vector<std::pair<std::string_view, ident::Digest>> now;
        now.reserve(found.dirs.size());
        for (const auto& dir : found.dirs) {
            auto digest = executor_->DirectoryNow(dir);
            if (!digest) return;
            now.emplace_back(dir, *digest);
        }
        found.content = DirectoriesContent(now);
        std::sort(in.producers.begin(), in.producers.end());
        in.producers.erase(std::unique(in.producers.begin(), in.producers.end()), in.producers.end());
        for (const auto& producer : in.producers) {
            auto fp = producers.find(producer);
            if (fp == producers.end()) return;
            auto held = executor_->ArtifactContent(fp->second);
            if (!held) return;
            found.producers.emplace_back(fp->second, *held);
        }
        std::lock_guard lock(listsMu_);
        listsNow_.insert_or_assign(name, std::move(found));
    }
    // Keeps them at the end of the build, with those that are kept, if
    // this build found one that isn't kept so.
    void keepLists() {
        const keep::Store* store = keptWrite_ ? keptStore() : nullptr;
        std::lock_guard lock(listsMu_);
        if (!store || listsNow_.empty()) return;
        readListsLocked();
        const bool news = std::any_of(listsNow_.begin(), listsNow_.end(), [&](const auto& found) {
            auto it = listsKept_.records.find(found.first);
            return it == listsKept_.records.end() || it->second.record != found.second.record || it->second.content != found.second.content ||
                   it->second.producers != found.second.producers;
        });
        if (!news) {
            listsNow_.clear();
            return;
        }
        // The directories of those that stay and of this build's, each
        // once.
        VerifiedLists out;
        std::map<std::string, std::uint32_t, std::less<>> ids;
        auto dirOf = [&](const std::string& dir) {
            auto [it, added] = ids.try_emplace(dir, static_cast<std::uint32_t>(out.dirs.size()));
            if (added) out.dirs.push_back(dir);
            return it->second;
        };
        for (const auto& [name, kept] : listsKept_.records) {
            if (listsNow_.contains(name)) continue;
            VerifiedLists::Record r;
            r.record = kept.record;
            r.content = kept.content;
            r.producers = kept.producers;
            for (std::uint32_t dir : kept.dirs) r.dirs.push_back(dirOf(listsKept_.dirs[dir]));
            out.records.emplace(name, std::move(r));
        }
        for (const auto& [name, found] : listsNow_) {
            VerifiedLists::Record r;
            r.record = found.record;
            r.content = found.content;
            r.producers = found.producers;
            for (const auto& dir : found.dirs) r.dirs.push_back(dirOf(dir));
            out.records.emplace(name, std::move(r));
        }
        WriteVerifiedLists(*store, out);
        listsNow_.clear();
        listsKept_ = std::move(out);
        listsDirsNow_.clear();
        for (const auto& dir : listsKept_.dirs) listsDirsNow_.push_back(executor_ ? executor_->DirectoryNow(dir) : std::nullopt);
    }

    // What of a record isn't what is read now, for the debug output: the
    // first of its options, variables, toolchain, system libraries, files,
    // lists of candidate headers and other task instances' jobs, and then
    // a job whose artifact the local cache doesn't have (rule 6).
    std::optional<std::string> instanceRecordDiffers(const std::string& name, const InstanceFingerprints& rec, const dsl::Config& cfg,
                                                     const dsl::TaskEvaluation& te, JobError& failure) {
        if (rec.jobs.size() != te.jobs.size()) return "they can't be read";
        for (std::size_t k = 0; k < rec.jobs.size(); ++k) {
            if (rec.jobs[k].id != te.jobs[k].id) return "they can't be read";
        }
        std::map<std::string, ident::Digest> producers;
        for (const KeptRead& r : rec.reads) {
            if (r.kind == KeptRead::Kind::option) {
                if (r.what != saltOption || r.answer != ident::HashBytes(opts_.salt)) return std::format("the option {} changed", r.what);
            } else if (r.kind == KeptRead::Kind::variable) {
                if (variableNow(r.what) != r.answer) return std::format("the variable {} changed", r.what);
            } else if (r.kind == KeptRead::Kind::producer) {
                producers.emplace(r.what.substr(r.what.find('\n') + 1), r.answer);
            }
        }
        if (auto changed = executor_->ReadsChanged(rec.reads, cfg)) return changed;
        // Its lists of candidate headers, with the fingerprints the jobs
        // that generate some of them had, which are checked next. Not
        // those of a record that was found the same when the directories
        // that hold the lists' files were what they are now: no file of
        // them changed since. With the check they are compared anyway, and
        // the build fails if one differs.
        if (std::any_of(rec.jobs.begin(), rec.jobs.end(), [](const InstanceJobFingerprint& j) { return j.candidates.has_value(); })) {
            const ident::Digest record = ListsRecord(rec);
            const bool found = listsFound(name, record);
            if (!found || checkKept_) {
                Executor::CandidateDirs dirs;
                for (std::size_t k = 0; k < rec.jobs.size(); ++k) {
                    if (!rec.jobs[k].candidates) continue;
                    auto now = executor_->CandidatesContent(te.jobs[k], producers, &dirs);
                    if (found && (!now || *now != *rec.jobs[k].candidates)) {
                        failure = std::format("{}: JOLT_CHECK_KEPT: the list of candidate headers of its job {} was found the same, with the "
                                              "directories of its files as they are now, and isn't: its hash {} isn't the kept fingerprints' {}",
                                              name, rec.jobs[k].name, now ? ident::Hex(*now) : std::string("can't be made"),
                                              ident::Hex(*rec.jobs[k].candidates));
                    }
                    if (!now || *now != *rec.jobs[k].candidates) return "a list of candidate headers changed";
                }
                listsAreFound(name, record, std::move(dirs), producers);
            }
        }
        // The jobs of other task instances that its jobs read (rule 4):
        // those of one that uses its kept fingerprints have them.
        std::vector<std::pair<std::string, const KeptRead*>> others;  // of task instances that never have any
        {
            std::lock_guard lock(instanceKeptMu_);
            for (const KeptRead& r : rec.reads) {
                if (r.kind != KeptRead::Kind::producer) continue;
                const std::size_t nl = r.what.find('\n');
                const std::string other = r.what.substr(0, nl), id = r.what.substr(nl + 1);
                auto it = instanceKept_.find(other);
                if (it == instanceKept_.end()) {
                    others.emplace_back(other, &r);
                    continue;
                }
                if (!it->second.used) return std::format("the task instance \"{}\" doesn't use its own", other);
                const auto& jobs = it->second.used->jobs;
                auto j = std::find_if(jobs.begin(), jobs.end(), [&](const InstanceJobFingerprint& f) { return f.id == id; });
                if (j == jobs.end() || j->fingerprint != r.answer) return std::format("the task instance \"{}\" has other fingerprints", other);
            }
        }
        // Each artifact it finds is used (rule 8): marked here, where the
        // task instances' own jobs do it beside each other. With the check
        // its jobs are looked up, and their hits mark them.
        for (const auto& j : rec.jobs) {
            const std::string fp = ident::Hex(j.fingerprint);
            if (!(checkKept_ ? cache_->Contains(fp) : cache_->Has(fp))) return std::format("the artifact of its job {} isn't in the local cache", j.name);
        }
        // The jobs of task instances that never have kept fingerprints
        // (rule 7), such as one that builds the toolchain or generates a
        // source: each one's fingerprint, computed as its lookup computes
        // it, which waits for no job. Last, when everything of its own is
        // the same and the local cache has its artifacts: no job of it
        // could start before these fingerprints are known.
        for (const auto& [other, r] : others) {
            const std::string id = r->what.substr(r->what.find('\n') + 1);
            std::string job;
            {
                std::lock_guard lock(mu_);
                auto d = declared_.find(id);
                if (d == declared_.end() || d->second.instance != other) {
                    return std::format("the task instance \"{}\" no longer has a job it read the output of", other);
                }
                job = d->second.req.name;
            }
            prefetchFingerprints(id);
            const Fingerprinted fp = fingerprintOf(id);
            if (!fp.fingerprint) {
                return std::format("the fingerprint of the job {} isn't known before a job has run", job);
            }
            if (*fp.fingerprint != r->answer) return std::format("the job {} has another fingerprint", job);
        }
        return std::nullopt;
    }

    // Whether the lookups of a task instance's jobs are traced for its
    // record: not those of one that uses its kept fingerprints, whose jobs
    // aren't looked up, unless the check looks them up (rule 13).
    bool instanceTraced(const std::string& name) {
        if (name.empty() || opts_.force) return false;
        std::lock_guard lock(instanceKeptMu_);
        return instanceKept_.contains(name);
    }
    // What the lookup of a job read: the executor's trace, the build's
    // --salt, and the fingerprints of the jobs of other task instances it
    // was given (rule 2 c).
    void instanceRead(const RunRequest& req, const std::string& id, ReadTrace trace) {
        std::vector<KeptRead> producers;
        if (!req.producers.empty()) {
            std::lock_guard lock(mu_);
            for (const auto& [p, fp] : req.producers) {
                auto d = declared_.find(p);
                if (d == declared_.end()) {
                    trace.Unsupported("a job that isn't declared");
                    continue;
                }
                if (d->second.instance != req.instance) producers.push_back(KeptRead{KeptRead::Kind::producer, d->second.instance + "\n" + p, fp});
            }
        }
        if (!req.taint.empty()) trace.Unsupported("--force");
        std::lock_guard lock(instanceKeptMu_);
        auto it = instanceKept_.find(req.instance);
        if (it == instanceKept_.end()) return;
        InstanceKept& kept = it->second;
        if (trace.unsupported.empty()) kept.unsupported.erase(id);
        else kept.unsupported.insert_or_assign(id, trace.unsupported);
        auto add = [&](KeptRead r) {
            // One answer for each read in a build: a file that changed
            // while it ran has none.
            auto at = kept.reads.lower_bound(KeptRead{r.kind, r.what, NoAnswer});
            for (; at != kept.reads.end() && at->kind == r.kind && at->what == r.what; ++at) {
                if (at->answer != r.answer) kept.changed = true;
            }
            kept.reads.insert(std::move(r));
        };
        add(KeptRead{KeptRead::Kind::option, saltOption, ident::HashBytes(req.salt)});
        for (auto& r : trace.reads) add(std::move(r));
        for (auto& r : producers) add(std::move(r));
        if (trace.candidates) kept.candidates[id] = *trace.candidates;
    }

    // JOLT_CHECK_KEPT=1: the error of a job whose fingerprint isn't the one
    // its task instance's kept fingerprints have for it (rule 13).
    JobError instanceFingerprintDiffers(const std::string& id, const std::string& job, const ident::Digest& fingerprint) {
        if (!checkKept_) return std::nullopt;
        std::lock_guard lock(instanceKeptMu_);
        auto it = instanceExpected_.find(id);
        if (it == instanceExpected_.end() || it->second == fingerprint) return std::nullopt;
        return std::format("{}: JOLT_CHECK_KEPT: its task instance's kept fingerprint {} isn't its fingerprint {}", job, ident::Hex(it->second),
                           ident::Hex(fingerprint));
    }

    // Keeps the fingerprints of each task instance whose jobs' fingerprints
    // this build all found, and whose artifacts the local cache has, with
    // the record of what computing them read (rule 1): at the end of the
    // build, once the kept evaluations are written. Not those of a forced
    // build, nor of a task instance that used its own.
    void keepInstanceFingerprints() {
        if (!keptWrite_ || !executor_ || !cache_ || opts_.force) return;
        const keep::Store* store = keptStore();
        if (!store) return;
        std::vector<std::pair<std::string, InstanceKept>> all;
        {
            std::lock_guard lock(instanceKeptMu_);
            for (auto& [name, kept] : instanceKept_) {
                // The kept evaluation this build wrote, or the one it read.
                if (auto it = instanceEvaluations_.find(name); it != instanceEvaluations_.end()) kept.evaluation = it->second;
                if ((kept.used && !checkKept_) || !kept.evaluation || !kept.unsupported.empty() || kept.changed) continue;
                all.emplace_back(name, std::move(kept));
            }
            // A session whose process exits after it leaves the rest as it
            // is (SessionOptions::exits_after): a record of every task
            // instance takes a while to destroy.
            if (opts_.exits_after) (void)new std::map<std::string, InstanceKept>(std::move(instanceKept_));
            instanceKept_.clear();
            instanceEvaluations_.clear();
        }
        for (auto& [name, kept] : all) {
            InstanceFingerprints rec;
            rec.evaluation = *kept.evaluation;
            rec.reads.assign(kept.reads.begin(), kept.reads.end());
            bool whole = true;
            {
                std::lock_guard lock(mu_);
                std::lock_guard known(*fpsMu_);
                // Jobs it has that its evaluation didn't declare aren't in
                // the record: it has none then.
                if (auto of = declaredOf_.find(name); of == declaredOf_.end() || of->second.size() != kept.ids.size()) whole = false;
                for (const auto& id : kept.ids) {
                    if (!whole) break;
                    auto d = declared_.find(id);
                    auto fp = fps_->find(id);
                    if (d == declared_.end() || fp == fps_->end() || !d->second.job || d->second.instance != name) {
                        whole = false;
                        break;
                    }
                    InstanceJobFingerprint j;
                    j.id = id;
                    j.name = d->second.req.name;
                    j.fingerprint = fp->second;
                    if (auto c = kept.candidates.find(id); c != kept.candidates.end()) j.candidates = c->second;
                    // A compile with candidate headers that no lookup of
                    // this build counted has no record.
                    if (d->second.job->kind == "cxx.compile" && d->second.job->inputs.size() > 1 && !j.candidates) whole = false;
                    rec.jobs.push_back(std::move(j));
                }
            }
            if (!whole) continue;
            for (auto& j : rec.jobs) {
                if (!cache_->Contains(ident::Hex(j.fingerprint))) {
                    whole = false;
                    break;
                }
                if (j.candidates) j.record = executor_->KeptRecordOf(name, j.name, j.fingerprint);
            }
            if (!whole) continue;
            if (!kept.records_read) {
                if (auto records = ReadInstanceFingerprints(*store, name)) kept.records = std::move(*records);
            }
            std::erase_if(kept.records, [&](const InstanceFingerprints& f) { return f.evaluation == rec.evaluation; });
            kept.records.insert(kept.records.begin(), std::move(rec));
            if (kept.records.size() > MostInstanceFingerprints) kept.records.resize(MostInstanceFingerprints);
            WriteInstanceFingerprints(*store, name, kept.records);
        }
    }

    // Waits for the kept evaluations being written, and counts what was
    // written in the local cache's size, which may evict (rule 8).
    void finishKept() {
        if (executor_) executor_->FinishKeptFingerprints();  // IDENT-004
        keptWrites_.Wait();
        keepInstanceFingerprints();  // IDENT-005
        keepLists();
        if (!keptStore_ || !cache_) return;
        const std::uint64_t written = keptStore_->Written();
        const std::uint64_t counted = keptCounted_.exchange(written);
        if (written > counted) cache_->CountKept(written - counted);
    }

    // A value as an error shows it.
    static std::string shownValue(const dsl::Value& v) { return v.String(); }

    // The first difference between what two evaluations gave (rule 10), if
    // there is one: the member by name, and for a named artifact its field
    // and the values, the kept one's first.
    std::optional<std::string> evaluatedDiffer(const Evaluated& a, const Evaluated& b) {
        for (const auto* side : {&a, &b}) {
            const auto& other = side == &a ? b : a;
            for (const auto& [art, fields] : side->visible) {
                auto oa = other.visible.find(art);
                if (oa == other.visible.end()) return std::format("its artifacts: only {} has the artifact {}", side == &a ? "the kept evaluation" : "evaluating", art);
                for (const auto& [f, v] : fields) {
                    auto of = oa->second.find(f);
                    const dsl::Value* kept = side == &a ? &v : of == oa->second.end() ? nullptr : &of->second;
                    const dsl::Value* now = side == &a ? (of == oa->second.end() ? nullptr : &of->second) : &v;
                    if (kept && now && dsl::Identical(*kept, *now)) continue;
                    return std::format("{} of its artifact {}: {} is kept, and evaluating gives {}", f, art, kept ? shownValue(*kept) : "nothing", now ? shownValue(*now) : "nothing");
                }
            }
        }
        std::optional<std::string> differs;
        template for (constexpr std::meta::info m : keep::detail::Members<Evaluated>()) {
            if (!differs && keep::DigestBytes(a.[:m:], &keptMemo_) != keep::DigestBytes(b.[:m:], &keptMemo_)) {
                differs = std::string(std::meta::identifier_of(m));
            }
        }
        return differs;
    }

    // Puts what an evaluation gave into the task instance's record
    // (ENGINE-020): made before the session's mutex is taken, and swapped
    // in under it, so that evaluations hold it no longer than that takes;
    // what a round before this one filled in (ENGINE-019) is freed after
    // it. Also the reads of its rules and host programs (DSL-006, DSL-015).
    void recordEvaluated(const std::string& name, const dsl::Config& cfg, const Evaluated& ev, std::vector<std::uint64_t> passedCover,
                         const std::optional<ident::Digest>& ownGives) {
        const dsl::TaskEvaluation& te = *ev.evaluation;
        std::vector<std::pair<std::string, dsl::Value>> instReads;
        for (const auto& r : ev.reads) instReads.emplace_back(r, cfg.attrs.at(r));
        dsl::CowVector<dsl::DeclaredJob> jobs(te.jobs);
        auto env = te.env;
        auto headerSources = te.header_sources;
        auto exports = te.exports;
        auto session = te.session;  // ENGINE-016
        auto rules = te.rules;
        auto ruleParams = inspect_ ? te.rule_params : decltype(te.rule_params){};  // ENGINE-009
        auto perFile = inspect_ ? te.per_file : decltype(te.per_file){};
        auto instSeenSyslibs = ev.seen_syslibs;
        auto instToolchain = ev.task_toolchain;
        auto createdResources = te.created_resources;
        auto instSeenEnv = ev.seen_env;
        auto seenModuleScans = ev.seen_module_scans;
        auto visible = ev.visible;
        auto ownOrigins = ev.own_origins;
        auto passedSyslibs = ev.syslibs;
        auto passedModules = ev.syslib_modules;
        auto passedModuleHeaders = ev.syslib_module_headers;
        auto instEnv = ev.env;
        auto checksRead = ev.checks;
        std::lock_guard lock(mu_);
        auto& inst = instances_.at(name);
        inst.reads.swap(instReads);
        inst.checks.swap(checksRead);
        std::swap(inst.info.jobs, jobs);
        inst.info.env.swap(env);
        inst.info.header_sources.swap(headerSources);
        inst.exports.swap(exports);
        inst.session.swap(session);
        inst.rules.swap(rules);
        if (inspect_) {
            inst.rule_params.swap(ruleParams);
            inst.per_file.swap(perFile);
        }
        inst.seen_syslibs.swap(instSeenSyslibs);
        inst.task_toolchain.swap(instToolchain);
        inst.created_resources.swap(createdResources);
        inst.seen_env.swap(instSeenEnv);
        if (seenModuleScans) inst.seen_modules.swap(*seenModuleScans);
        for (const auto& cf : te.component_files) {
            auto [it, added] = componentFiles_.emplace(std::format("{}:{}:{}", cf.file, cf.pos.line, cf.pos.col), cf);
            if (!added) it->second.matched = it->second.matched || cf.matched;
        }
        inst.visible.swap(visible);
        inst.own_origins = SharedMap<std::string, std::string>(std::move(ownOrigins));
        inst.passed_origins = ev.passed_origins;
        inst.origins_id = ++originsIds_;
        passedCover.push_back(inst.origins_id);  // the newest id: the greatest
        inst.origins_cover = std::make_shared<const std::vector<std::uint64_t>>(std::move(passedCover));
        inst.syslibs.swap(passedSyslibs);
        inst.syslib_modules.swap(passedModules);  // PKGCONFIG-002
        inst.syslib_module_headers.swap(passedModuleHeaders);
        inst.env.swap(instEnv);
        inst.own_gives = ownGives;
    }

    // With JOLT_CHECK_KEPT=1 (ENGINE-020 rule 10): what an evaluation gave
    // is written and read back, and must be written the same again, with
    // the same digest, or a kept evaluation wouldn't be what was evaluated.
    std::optional<std::string> checkWritten(const std::string& name, const Evaluated& ev) {
        const std::string bytes = keep::Encode(ev);
        Evaluated back;
        if (!keep::Decode(bytes, back)) return std::format("{}: JOLT_CHECK_KEPT: what its evaluation gave can't be read back from its written form", name);
        if (keep::Encode(back) != bytes) {
            // The member, and the bytes of both where they first differ.
            std::string where;
            template for (constexpr std::meta::info m : keep::detail::Members<Evaluated>()) {
                if (where.empty()) {
                    const std::string a = keep::Encode(ev.[:m:]), b = keep::Encode(back.[:m:]);
                    if (a != b) {
                        std::size_t at = 0;
                        while (at < a.size() && at < b.size() && a[at] == b[at]) ++at;
                        auto shown = [&](const std::string& s) {
                            std::string out;
                            for (std::size_t k = at > 48 ? at - 48 : 0; k < s.size() && k < at + 48; ++k) {
                                const unsigned char c = static_cast<unsigned char>(s[k]);
                                out += c >= 0x20 && c < 0x7f && c != '\\' ? std::string(1, static_cast<char>(c)) : std::format("\\x{:02x}", c);
                            }
                            return out;
                        };
                        where = std::format(": {} at byte {} of {} and {}: \"{}\" and \"{}\"", std::meta::identifier_of(m), at, a.size(), b.size(), shown(a), shown(b));
                    }
                }
            }
            return std::format("{}: JOLT_CHECK_KEPT: what its evaluation gave is written differently once read back{}", name, where);
        }
        if (keep::DigestBytes(back) != keep::DigestBytes(ev)) return std::format("{}: JOLT_CHECK_KEPT: what its evaluation gave has another digest once read back", name);
        return std::nullopt;
    }

    JobError instantiateOrFail(JobContext& ctx, const dsl::TaskDef& def, const dsl::BoundParams& params, const dsl::Config& cfg,
                               const std::string& name) {
        std::set<std::string> reads;
        dsl::EvalContext ectx{def.file, root_, nullptr};
        ectx.config_reads = &reads;
        // What it reads of the disk, for its kept evaluation (ENGINE-020).
        dsl::DiskReads diskReads;
        if (keptWrite_) ectx.disk = &diskReads;
        auto looked = std::make_shared<LookupRecord>();
        looked->on = keptWrite_;
        // Its recipe's workspace, whose rules directory it sees (DSL-022).
        const std::string ws = wsOf(def.file);
        const Instance* self;
        {
            std::lock_guard lock(mu_);
            self = &instances_.at(name);
        }
        // Its checks (DSL-044): a call waits for its check job. Shared
        // with the evaluation of its for each blocks over outputs(), which
        // comes later (DSL-031), when this job has ended.
        auto checks = std::make_shared<InstanceChecks>();
        checks->cfg = &cfg;
        checks->instance = name;
        checks->ws = ws;
        checks->ctx = &ctx;
        checks->self = self;
        struct ChecksEnd {
            std::shared_ptr<InstanceChecks> of;
            ~ChecksEnd() {
                std::lock_guard lock(of->mu);
                of->ctx = nullptr;
            }
        } checksEnd{checks};
        auto checksStopped = [&] {
            std::lock_guard lock(checks->mu);
            return checks->stopped;
        };
        auto checksPending = [&] {
            std::lock_guard lock(checks->mu);
            return checks->pending;
        };
        ectx.checks = std::make_shared<const dsl::Checker>([this, checks](const dsl::CheckCall& c) { return askCheck(*checks, c); });
        bool local = false;  // DIST-006
        auto deps = dsl::EvaluateRequires(def, params, cfg, ectx, &local);
        // The build stopped while it waited for a check.
        if (std::holds_alternative<dsl::Error>(deps) && checksStopped()) return std::nullopt;
        if (std::holds_alternative<dsl::Error>(deps) && checksPending()) return pendingCheck(name);
        if (auto* e = std::get_if<dsl::Error>(&deps)) return e->String();
        {
            std::lock_guard lock(mu_);
            instances_.at(name).local = local;
        }
        // Its dependencies first, so that its rules can read their artifacts
        // (DSL-009); only their evaluation is waited for, never their jobs.
        struct Dep {
            std::string name;
            bool private_;
        };
        std::vector<Dep> resolved;
        auto resolveDep = [&](const dsl::DepRef& d, bool entry) -> std::optional<std::string> {
            if (d.task.starts_with("syslib.")) {
                // A system library (DSL-018): an instance that is evaluated
                // as soon as it exists, whose archive artifact holds its libs.
                std::string lib = d.task.substr(7);
                auto def = waitFor(syslibs_, ws, lib);
                if (!def) return std::format("{}:{}:{}: there is no system library named \"{}\"", d.file, d.pos.line, d.pos.col, d.task);
                // Each workspace's system libraries are its own (DSL-022).
                const std::string instName = ws.empty() ? d.task : std::format("{} in {}", d.task, ws);
                std::lock_guard lock(mu_);
                auto it = instances_.find(instName);
                if (it == instances_.end()) {
                    Instance inst;
                    inst.info.name = instName;
                    inst.info.task = d.task;
                    inst.state = Instance::State::evaluated;
                    std::vector<dsl::Value> libs;
                    for (const auto& l : def->libs) libs.push_back(dsl::Value::String(l));
                    inst.exports["archive"]["libs"] = dsl::Value::List(std::move(libs));
                    inst.visible = inst.exports;
                    // One described by a pkg-config module gets its flags
                    // and libraries on the machine that runs each job that
                    // sees it, when the job is staging (PKGCONFIG-002).
                    if (!def->pkgconfig.empty()) inst.syslib_modules = inst.syslib_module_headers = SyslibModules{{lib, def->pkgconfig}};
                    else inst.syslibs[lib] = def->libs;
                    {
                        keep::Writer w;
                        keep::Put(w, std::string("syslib"));
                        keep::Put(w, instName);
                        keep::Put(w, def->libs);
                        keep::Put(w, def->pkgconfig);
                        inst.own_gives = ident::HashBytes(w.out);
                    }
                    instances_.emplace(instName, std::move(inst));
                }
                instances_.at(name).info.deps.push_back(instName);
                resolved.push_back(Dep{instName, d.private_});
                return std::nullopt;
            }
            // Named as the workspace of the file that names it names it
            // (DSL-030).
            std::string unlisted;
            auto depDef = resolveTask(wsOf(d.file), d.task, &unlisted);
            if (!depDef && !unlisted.empty()) return std::format("{}:{}:{}: {}", d.file, d.pos.line, d.pos.col, unlisted);
            if (!depDef) {
                // An entry of a class's list<task> param names the requires
                // line that used it too (DSL-038).
                std::string via = d.via_file.empty() ? std::string()
                                                     : std::format(", used by the requires in {} line {}", d.via_file, d.via_pos.line);
                return std::format("{}:{}:{}: there is no task named \"{}\" in the workspace{}", d.file, d.pos.line, d.pos.col, d.task, via);
            }
            // An abstract task is only a base: it can't be required or be a
            // tool (DSL-019).
            if (depDef->abstract_) {
                return std::format("{}:{}:{}: the task \"{}\" is abstract: only tasks derived from it can be built, required or used as a tool", d.file,
                                   d.pos.line, d.pos.col, d.task);
            }
            if (auto e = compose(*depDef)) return e;
            const dsl::Config* dc = &cfg;
            if (d.exec) {
                dc = execConfig(cfg);
            } else if (d.config) {
                auto c = config(d.config);
                if (auto* e = std::get_if<std::string>(&c)) return std::format("{}:{}:{}: {}", d.file, d.pos.line, d.pos.col, *e);
                dc = std::get<const dsl::Config*>(c);
            }
            if (d.exec || d.config) {
                auto pin = pinned(*depDef);
                if (auto* e = std::get_if<std::string>(&pin)) return *e;
                const auto& p = std::get<std::optional<Pinned>>(pin);
                if (p && p->config->name != dc->name) return std::format("{}:{}:{}: {}", d.file, d.pos.line, d.pos.col, pinnedElsewhere(*depDef, *p, dc->name));
            }
            if (auto why = absentIn(*depDef, *dc)) return std::format("{}:{}:{}: {}", d.file, d.pos.line, d.pos.col, *why);
            std::string root;
            {
                std::lock_guard lock(mu_);
                root = self->root;
            }
            // A request of it passes on to default's direct requires, and
            // to those of a task that uses no rule, such as an alias task
            // (ENGINE-004).
            auto r = resolve(ctx, *depDef, d.bindings, *dc, self, root, /*requested=*/false, /*direct=*/true, entry);
            if (!r.error.empty()) return r.error;
            if (r.self) {
                return std::format("{}:{}:{}: the task instance \"{}\" requires itself: a task can't be in its own requires", d.file, d.pos.line,
                                   d.pos.col, name);
            }
            std::lock_guard lock(mu_);
            instances_.at(name).info.deps.push_back(r.name);
            if (d.exec) instances_.at(name).exec_deps.insert(r.name);  // SBOM-001 rule 3
            resolved.push_back(Dep{r.name, d.private_});
            return std::nullopt;
        };
        for (const auto& d : std::get<std::vector<dsl::DepRef>>(deps)) {
            if (auto e = resolveDep(d, /*entry=*/true)) return e;
        }
        {
            std::lock_guard lock(mu_);
            auto& inst = instances_.at(name);
            for (const auto& d : resolved) inst.dep_entries.emplace_back(d.name, d.private_);
        }
        // What its dependencies' evaluation is waited for, in the order of
        // its requires entries; a task instance that requires it back isn't
        // waited for (ENGINE-019).
        const std::size_t entries = resolved.size();
        std::vector<const Instance*> evaluatedDeps(entries, nullptr);
        std::shared_ptr<Group> group;
        {
            std::lock_guard lock(mu_);
            for (std::size_t k = 0; k < entries; ++k) {
                auto [st, grouped] = waitSettledOrGroupedLocked(resolved[k].name, name);
                if (grouped) continue;
                if (st == Instance::State::failed) {
                    if (pendingInstances_.contains(resolved[k].name)) return pendingCheckLocked(name);
                    return std::format("the dependency \"{}\" of \"{}\" failed", resolved[k].name, name);
                }
                // The build stopped because of another job's error, which
                // is the one to report.
                if (st != Instance::State::evaluated) return std::nullopt;
                // An evaluated instance's artifacts don't change any more, and
                // instances_ keeps it where it is: they are read, and merged,
                // without holding the session's mutex, so that instances merge
                // their dependencies' artifacts in parallel.
                evaluatedDeps[k] = &instances_.at(resolved[k].name);
            }
            if (auto g = groupOf_.find(name); g != groupOf_.end()) {
                // With task instances that require it back: once each of
                // them has its other dependencies evaluated, so that no
                // further one can join them.
                g->second->ready.insert(name);
                // Wakes them when the last one is: none of those waiting
                // goes on before.
                if (g->second->ready.size() >= g->second->members.size()) grouped_.Broadcast();
                for (;;) {
                    group = groupOf_.at(name);
                    if (stopped_) return std::nullopt;
                    if (group->failed) return groupFailed(*group->failed, name);
                    if (group->ready.size() == group->members.size()) break;
                    grouped_.Wait();
                }
            }
        }
        // What an evaluation of the task finds, kept for its jobs: one
        // evaluation, or with task instances that require it back, the
        // last of the rounds (ENGINE-019).
        const std::set<std::string> requiresReads = reads;
        Evaluated ev;
        auto& evaluation = ev.evaluation;
        auto& sessionDeps = ev.session_deps;
        auto& seenSyslibs = ev.seen_syslibs;
        auto& seenModules = ev.seen_modules;
        auto& seenModuleHeaders = ev.seen_module_headers;
        auto& seenEnv = ev.seen_env;
        auto& stagedShared = ev.staged;
        std::vector<std::uint64_t> passedCover;  // the origins whose keys what it passes up holds all of
        dsl::DirectDeps direct;
        dsl::DirectReads directReads;
        std::map<std::string, std::string> directInstance;  // a direct dependency as the task names it -> its task instance
        auto& taskToolchain = ev.task_toolchain;
        auto& fromTasks = ev.from_tasks;
        std::shared_ptr<Own> own;
        std::optional<ident::Digest> keptKey;  // what its evaluation is kept under, if it can be (ENGINE-020)
        std::optional<KeptItems> keptOf;       // what that is made of
        auto round = [&](const GroupInputs* gin) -> RoundEnd {
        reads = requiresReads;
        Merged mg;
        // Without a private dependency, it passes up the transitive
        // artifacts it sees: the same merge, made once and shared.
        const bool anyPrivate = std::any_of(resolved.begin(), resolved.begin() + entries, [](const Dep& d) { return d.private_; });
        // With task instances that require it back, it walks them once
        // over all of its entries (ENGINE-019 rule 5), never to itself
        // (rule 4).
        GroupWalk walk(gin ? gin->index.size() : 0);
        if (gin) walk.Add(gin->index.at(name), 0);
        // The artifacts of every entry, as mergeDep merges them, in the
        // order of the entries: merged all at once after the last one
        // (mergeAll), so that a list field is gone through once, not once
        // for each entry that adds to it.
        Merges seen, passed;
        std::vector<std::shared_ptr<const Instance>> collected;  // what seen and passed point into
        auto whole = [&](const Instance& dep, bool private_) {
            seen.emplace_back(&dep.visible, Which::transitive);
            seen.emplace_back(&dep.exports, Which::other);
            if (anyPrivate && !private_) passed.emplace_back(&dep.visible, Which::transitive);
            MergeParts parts;
            parts.artifacts = false;
            mergeDep(mg, dep, private_, anyPrivate, parts);
        };
        for (std::size_t k = 0; k < entries; ++k) {
            if (evaluatedDeps[k]) {
                whole(*evaluatedDeps[k], resolved[k].private_);
                continue;
            }
            const std::size_t d = gin->index.at(resolved[k].name);
            const unsigned restrictions = resolved[k].private_ ? GroupWalk::seenOnly : 0u;
            if (walk.Covered(d, restrictions)) {
                collected.push_back(groupEntryCollected(*gin, d));
                whole(*collected.back(), resolved[k].private_);
            } else {
                walk.Add(d, restrictions);
                std::vector<WalkItem> items;
                walkGroup(*gin, d, walk, restrictions, items);
                // An evaluated task instance that many members require is
                // given as often (MergeParts).
                std::map<std::pair<const Instance*, bool>, std::size_t> lastOf;
                for (std::size_t i = 0; i < items.size(); ++i) lastOf[{items[i].inst, items[i].noArchives}] = i;
                std::set<std::pair<const Instance*, bool>> given;
                for (std::size_t i = 0; i < items.size(); ++i) {
                    const Instance& inst = *items[i].inst;
                    const std::pair<const Instance*, bool> key{&inst, items[i].noArchives};
                    MergeParts parts{i == 0, items[i].noArchives, lastOf.at(key) == i, given.insert(key).second};
                    // Its artifacts as mergeDep merges them, all at once.
                    if (parts.artifacts) {
                        const Which passing = parts.noArchives ? Which::transitiveButArchive : Which::transitive;
                        seen.emplace_back(&inst.visible, passing);
                        if (parts.direct) seen.emplace_back(&inst.exports, Which::other);
                        if (anyPrivate && !resolved[k].private_) passed.emplace_back(&inst.visible, passing);
                    }
                    parts.artifacts = false;
                    if (parts.direct || parts.rest) mergeDep(mg, inst, resolved[k].private_, anyPrivate, parts);
                }
            }
        }
        mergeAll(mg.depArtifacts, seen);
        mergeAll(mg.passedUp, passed);
        auto& depArtifacts = mg.depArtifacts;
        auto& passedUp = mg.passedUp;
        auto& staged = mg.staged;
        auto& passedOrigins = mg.passedOrigins;
        auto& passedSyslibs = mg.passedSyslibs;
        auto& passedModules = mg.passedModules;
        auto& passedModuleHeaders = mg.passedModuleHeaders;
        auto& passedEnv = mg.passedEnv;
        sessionDeps = std::move(mg.sessionDeps);
        seenSyslibs = std::move(mg.seenSyslibs);
        seenModules = std::move(mg.seenModules);
        seenModuleHeaders = std::move(mg.seenModuleHeaders);
        seenEnv = std::move(mg.seenEnv);
        // (No list of depArtifacts holds a value twice: merge and mergeAll
        // keep the last of each as they add.)
        if (!anyPrivate) {
            for (const auto& [art, fields] : depArtifacts) {
                if (transitive(art)) passedUp[art] = fields;
            }
        }
        // Its jobs share one map of where their dependencies' files are
        // staged, rather than a copy each; the task instance passes the same
        // map up when it passes everything up (no private dependency adds
        // to it).
        // Neither is a map of its own unless something reads it as one: it
        // is the maps of the task instances below it (UnionOf).
        stagedShared = UnionOf(staged);
        passedCover = anyPrivate ? std::move(mg.passedCover) : std::move(mg.stagedCover);
        const bool sameMaps = passedOrigins.size() == staged.size() &&
                              std::equal(passedOrigins.begin(), passedOrigins.end(), staged.begin(),
                                         [](const auto& a, const auto& b) { return a.SharesWith(b); });
        SharedMap<std::string, std::string> passedShared = !anyPrivate || sameMaps ? stagedShared : UnionOf(passedOrigins);
        // Its direct dependencies' own artifacts, which its body reads by
        // task name (DSL-009).
        direct = dsl::DirectDeps{};
        directReads = dsl::DirectReads{};
        directInstance.clear();
        direct.task = def.name;
        direct.task_exists = [this, ws, looked](const std::string& n) {  // DSL-030
            const bool is = resolveTask(ws, n).has_value();
            looked->Add(KeptLookup::task, ws, n, whether(is));
            return is;
        };
        {
            const auto& refs = std::get<std::vector<dsl::DepRef>>(deps);
            std::lock_guard lock(mu_);
            for (std::size_t k = 0; k < refs.size() && k < resolved.size(); ++k) {
                const dsl::DepRef& d = refs[k];
                std::string at = std::format("{}:{}:{}", d.file, d.pos.line, d.pos.col);
                if (auto first = direct.entries.find(d.task); first != direct.entries.end()) {
                    const auto& [file, pos] = first->second;
                    direct.twice.emplace(d.task, std::format("{}:{}:{} and {}", file, pos.line, pos.col, at));
                    direct.artifacts.erase(d.task);
                    continue;
                }
                direct.entries.emplace(d.task, std::pair{d.file, d.pos});
                directInstance.emplace(d.task, resolved[k].name);
                if (evaluatedDeps[k]) {
                    direct.artifacts.emplace(d.task, toValue(evaluatedDeps[k]->exports));
                } else if (const Own* o = gin->Prev(gin->index.at(resolved[k].name))) {
                    direct.artifacts.emplace(d.task, toValue(o->view.exports));
                } else {
                    // One that requires it back and isn't evaluated yet: its
                    // artifacts read as empty in this round (ENGINE-019).
                    direct.artifacts.emplace(d.task, toValue({}));
                    directReads.pending.insert(d.task);
                }
            }
        }
        ectx.direct = &direct;
        ectx.direct_reads = gin ? &directReads : nullptr;
        ectx.session_deps = &sessionDeps;  // ENGINE-016
        // Its toolchain, from a task (DSL-016), whose exported environment
        // reaches every job of the configuration, before its dependencies'.
        taskToolchain.reset();
        if (const dsl::Toolchain* t = cfg.CxxToolchain(); t && !t->task.empty()) {
            auto tt = toolchainFromTask(ctx, cfg, t->task, self);
            if (auto* e = std::get_if<std::string>(&tt)) {
                if (e->empty()) return RoundEnd{true, std::nullopt};  // the build stopped, for another job's error
                return RoundEnd{true, *e};
            }
            taskToolchain = std::get<TaskToolchain>(tt);
            std::vector<ExportedEnv> first = taskToolchain->env;
            for (const auto& x : seenEnv) {
                auto same = [&](const ExportedEnv& y) { return y.instance == x.instance && y.name == x.name && y.op == x.op; };
                if (std::none_of(first.begin(), first.end(), same)) first.push_back(x);
            }
            seenEnv = std::move(first);
        }
        // The image its jobs run in, in a configuration with a root
        // (SANDBOX-008).
        if (cfg.root) {
            auto ri = rootImage(ctx, cfg, self);
            if (auto* e = std::get_if<std::string>(&ri)) {
                if (e->empty()) return RoundEnd{true, std::nullopt};  // the build stopped, for another job's error
                return RoundEnd{true, std::format("{}: {}", name, *e)};
            }
            ev.image_root = std::get<RootImage>(ri);
            std::lock_guard lock(mu_);
            instances_.at(name).image_root = ev.image_root;
        }
        // Its checks compile with that toolchain, in that image (DSL-044
        // rule 8). Those whose arguments are all literals are declared now,
        // also those of a branch its evaluation doesn't take, so that they
        // run in parallel (rule 7); their errors are those of the calls
        // the evaluation reaches.
        {
            std::vector<dsl::CheckCall> literal;
            std::optional<RootImage> imageRoot;
            {
                std::lock_guard lock(checks->mu);
                checks->toolchain = taskToolchain;
                checks->root = ev.image_root;
                imageRoot = checks->root;
                // Diagnostics declare no job (IDE-001 rule 4).
                if (!checks->known && executor_) {
                    for (const auto& part : dsl::PartsOf(def)) {
                        dsl::EvalContext at = ectx;
                        at.file = part.file;
                        for (const dsl::Stmt* st : part.stmts) dsl::LiteralChecks(*st, at, literal);
                    }
                }
                checks->known = true;
            }
            for (const auto& c : literal) (void)checkJob(c, cfg, ws, name, taskToolchain, imageRoot);
        }
        ectx.toolchain_sysroot = (taskToolchain && taskToolchain->sysroot) || cfg.attrs.contains("sysroot");
        ectx.workspace_dir = wsOf(def.file);  // DSL-022, CXX-010
        // An msvc toolchain's include and library directories, which its
        // compiles and links name on their command lines (CXX-004 rule 10).
        if (taskToolchain) {
            ectx.toolchain_incpaths = taskToolchain->incpaths;
            ectx.toolchain_libpaths = taskToolchain->libpaths;
        }
        // Two dependencies that set a variable to different values (DSL-016).
        for (std::size_t a = 0; a < seenEnv.size(); ++a) {
            for (std::size_t b = a + 1; b < seenEnv.size(); ++b) {
                const auto& x = seenEnv[a];
                const auto& y = seenEnv[b];
                if (x.op != "=" || y.op != "=" || x.name != y.name || x.instance == y.instance) continue;
                if (x.values.at(0).String() == y.values.at(0).String()) continue;
                return RoundEnd{true, std::format("{}: the variable {} is set to different values by \"{}\" and \"{}\"", name, x.name, x.instance, y.instance)};
            }
        }

        // The task's body through its rules (DSL-008).
        // By value: a for each over outputs("<dir>/<pattern>") evaluates
        // the task again later (DSL-031).
        // What it looks up by name is recorded for its kept evaluation
        // (ENGINE-020 rule 2 a and b).
        auto eval = dsl::EvaluateTask(
            def, params, cfg,
            [this, ws, looked](const std::string& n) {
                auto d = waitFor(rules_, ws, n);
                looked->Add(KeptLookup::rule, ws, n, definedIn(d ? &d->file : nullptr));
                return d;
            },
            [this, ws, looked](const std::string& n) {
                auto d = hostFor(ws, n);
                looked->Add(KeptLookup::host, ws, n, definedIn(d ? &d->file : nullptr));
                return d;
            },
            ectx, toValue(depArtifacts), name + "/",
            [this, ws, looked](const std::string& n) {
                auto d = waitFor(presets_, ws, n);
                looked->Add(KeptLookup::preset, ws, n, definedIn(d ? &d->file : nullptr));
                return d;
            },
            inspect_,
            // The configuration's presets are the root workspace's, the one
            // whose jolt.workspace holds its config block (DSL-027).
            dsl::ConfigPresets{[this, looked](const std::string& n) {
                                   auto d = waitFor(presets_, std::string(), n);
                                   looked->Add(KeptLookup::preset, std::string(), n, definedIn(d ? &d->file : nullptr));
                                   return d;
                               },
                               [this, looked](const std::string& a) {
                                   const bool is = declaredAnywhere(a);
                                   looked->Add(KeptLookup::declared, std::string(), a, whether(is));
                                   return is;
                               }});
        // The build stopped while it waited for a check.
        if (std::holds_alternative<dsl::Error>(eval) && checksStopped()) return RoundEnd{true, std::nullopt};
        if (std::holds_alternative<dsl::Error>(eval) && checksPending()) return RoundEnd{true, pendingCheck(name)};
        if (auto* e = std::get_if<dsl::Error>(&eval)) return RoundEnd{true, e->String()};
        evaluation = std::move(std::get<dsl::TaskEvaluation>(eval));
        auto& te = *evaluation;
        // A toolchain a task provides is found also for the jobs that its
        // for each blocks over outputs("<dir>/<pattern>") may create, which
        // get what its declared jobs get (DSL-031).
        const bool creates = !te.creating.empty();
        fromTasks = ToolchainsFromTasks{};
        // Its python jobs and pytest's run the configuration's python
        // toolchain, and its environment if it sets packages (PYTHON-001,
        // PYTHON-002).
        std::optional<std::pair<dsl::Value, dsl::Value>> pythonInterpreter;
        if (const dsl::Toolchain* py = cfg.PythonToolchain(); py && !py->task.empty() && (usesPython(te) || creates)) {
            auto found = pythonFromTask(ctx, cfg, *py, self);
            if (auto* e = std::get_if<std::string>(&found)) {
                if (e->empty()) return RoundEnd{true, std::nullopt};  // the build stopped, for another job's error
                return RoundEnd{true, std::format("{}: {}", name, *e)};
            }
            pythonInterpreter = std::get<std::pair<dsl::Value, dsl::Value>>(found);
        }
        fromTasks.python = pythonInterpreter;
        if (auto e = usePythonToolchain(name, def, cfg, te, pythonInterpreter)) return RoundEnd{true, *e};
        // Its jobs that use perl use the configuration's perl toolchain, or
        // the builtin perl, and its library if it sets modules (PERL-001).
        std::optional<std::pair<dsl::Value, dsl::Value>> perlInterpreter;
        if (const dsl::Toolchain* pl = cfg.PerlToolchain(); pl && !pl->task.empty() && !cfg.root && (usesPerl(te) || creates)) {
            auto found = perlFromTask(ctx, cfg, *pl, self);
            if (auto* e = std::get_if<std::string>(&found)) {
                if (e->empty()) return RoundEnd{true, std::nullopt};  // the build stopped, for another job's error
                return RoundEnd{true, std::format("{}: {}", name, *e)};
            }
            perlInterpreter = std::get<std::pair<dsl::Value, dsl::Value>>(found);
        }
        fromTasks.perl = perlInterpreter;
        if (auto e = usePerlToolchain(cfg, te, perlInterpreter)) return RoundEnd{true, std::format("{}: {}", name, *e)};
        // Its .NET jobs use the configuration's dotnet toolchain and its
        // packages (DOTNET-001, DOTNET-003): the SDK a task provides, if its
        // definition sets task (DOTNET-001 rule 4).
        std::optional<std::pair<dsl::Value, dsl::Value>> dotnetSdk;
        if (const dsl::Toolchain* dn = cfg.DotnetToolchain();
            dn && !dn->task.empty() && (creates || std::any_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) { return dotnet::UsesToolchain(j); }))) {
            auto found = dotnetFromTask(ctx, cfg, *dn, self);
            if (auto* e = std::get_if<std::string>(&found)) {
                if (e->empty()) return RoundEnd{true, std::nullopt};  // the build stopped, for another job's error
                return RoundEnd{true, std::format("{}: {}", name, *e)};
            }
            dotnetSdk = std::get<std::pair<dsl::Value, dsl::Value>>(found);
        }
        fromTasks.dotnet = dotnetSdk;
        if (auto e = useDotnetToolchain(cfg, te, dotnetSdk)) return RoundEnd{true, std::format("{}: {}", name, *e)};
        // Its Java jobs use the configuration's java toolchain, and the jars
        // of its lock if it sets artifacts (JAVA-001).
        std::optional<std::pair<dsl::Value, dsl::Value>> javaHome;
        if (const dsl::Toolchain* jt = cfg.JavaToolchain();
            jt && !jt->task.empty() && (creates || std::any_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) { return java::UsesJdk(j.kind); }))) {
            auto found = javaFromTask(ctx, cfg, *jt, self);
            if (auto* e = std::get_if<std::string>(&found)) {
                if (e->empty()) return RoundEnd{true, std::nullopt};  // the build stopped, for another job's error
                return RoundEnd{true, std::format("{}: {}", name, *e)};
            }
            javaHome = std::get<std::pair<dsl::Value, dsl::Value>>(found);
        }
        fromTasks.java = javaHome;
        if (auto e = useJavaToolchain(cfg, te, javaHome)) return RoundEnd{true, std::format("{}: {}", name, *e)};
        // Its jobs that run node use the configuration's node toolchain:
        // node and npm from a task, if its definition sets task (NODE-001
        // rule 2).
        std::optional<NodeFromTask> nodeTask;
        if (const dsl::Toolchain* nt = cfg.NodeToolchain();
            nt && !nt->task.empty() && (creates || std::any_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) { return node::RunsNode(j.kind); }))) {
            auto found = nodeFromTask(ctx, cfg, *nt, self);
            if (auto* e = std::get_if<std::string>(&found)) {
                if (e->empty()) return RoundEnd{true, std::nullopt};  // the build stopped, for another job's error
                return RoundEnd{true, std::format("{}: {}", name, *e)};
            }
            nodeTask = std::get<NodeFromTask>(found);
        }
        fromTasks.node = nodeTask;
        useNodeToolchain(te, nodeTask);
        useGoCaches(name, def, cfg, te);  // GO-001 rule 9
        // What tasks that require it see, made before the session's mutex is
        // taken: its own artifacts and those it passes up.
        std::map<std::string, dsl::ArtifactFields> visible;
        merge(visible, te.exports, Which::all);
        // A shared library's archives are linked into it, not passed
        // further up through it (CXX-002).
        if (te.exports.contains("shared")) passedUp.erase("archive");
        // Its headers files, its own and those it passes up, are usually its
        // compiles' candidate headers (IDENT-002): its own and those of every
        // dependency, when none is private. Then the two share one list
        // instead of each holding a copy, and the list of those it passes up
        // is neither merged into another nor, if it isn't made yet, made.
        bool sharedFiles = false;
        dsl::Value* mine = nullptr;  // its own headers files
        if (auto vh = visible.find("headers"); vh != visible.end()) {
            if (auto f = vh->second.find("files"); f != vh->second.end() && f->second.kind == dsl::Value::Kind::list) mine = &f->second;
        }
        if (auto ph = passedUp.find("headers"); mine && !mine->items.empty() && ph != passedUp.end()) {
            if (auto pf = ph->second.find("files"); pf != ph->second.end() && pf->second.kind == dsl::Value::Kind::list) {
                const auto& passed = pf->second.items;
                for (const auto& c : te.candidate_lists) {
                    if (c.size() != mine->items.size() + passed.size()) continue;
                    // The candidates list no header twice: one that begins
                    // with its own and goes on with those passed up is what
                    // merging them gives. Lists in runs aren't made for it.
                    if (!dsl::IdenticalLists({&mine->items, &passed}, c)) continue;
                    mine->items = c;
                    ph->second.erase(pf);
                    sharedFiles = true;
                    break;
                }
            }
        }
        merge(visible, passedUp, Which::transitive);
        if (auto h = visible.find("headers"); !sharedFiles && h != visible.end()) {
            if (auto f = h->second.find("files"); f != h->second.end() && f->second.kind == dsl::Value::Kind::list) {
                auto& items = f->second.items;
                for (const auto& c : te.candidate_lists) {
                    if (dsl::IdenticalLists({&items}, c)) {
                        items = c;
                        break;
                    }
                }
            }
        }
        // The scan results in the modules artifacts it sees (CXX-006).
        std::optional<std::vector<dsl::Value>> seenModuleScans;
        if (auto m = depArtifacts.find("modules"); m != depArtifacts.end()) {
            if (auto sc = m->second.find("scans"); sc != m->second.end()) seenModuleScans = sc->second.items;
        }
        // Its own artifacts at <config>/<task>/<artifact>/<path>, as in
        // .jolt/out; those it passes up keep theirs.
        std::map<std::string, std::string> ownOrigins;
        std::string base = encode(cfg.name) + "/" + outName(def, params, cfg);
        {
            std::string taskDir = parentPath(def.file);
            for (const auto& [art, fields] : te.exports) {
                std::vector<dsl::Value> paths;
                for (const auto& [f, v] : fields) {
                    // Not the files a coverage field only names, staged
                    // where their own artifacts place them (COVERAGE-001).
                    if (!coverageOnly(art, f)) artifactFiles(v, paths);
                }
                for (const auto& p : paths) ownOrigins.emplace(StagedKey(p.producer, p.text), base + "/" + encode(art) + "/" + placement(p, taskDir));
            }
        }
        // Its export env, with the outputs of its jobs as ${root}, then
        // those it passes up (DSL-016).
        std::vector<ExportedEnv> instEnv;
        {
            std::vector<dsl::Value> outputs;
            std::map<std::string, std::string> outputJob;  // output path -> job, for ${root} (DSL-016)
            for (const auto& j : te.jobs) {
                for (const auto& o : j.outputs) {
                    if (!te.env_exports.empty()) {
                        auto [it, added] = outputJob.emplace(o, j.id);
                        if (!added) {
                            return RoundEnd{true, std::format("{}: the jobs \"{}\" and \"{}\" both output \"{}\", which ${{root}} can hold only once",
                                                              name, it->second, j.id, o)};
                        }
                    }
                    outputs.push_back(dsl::Value::Generated(j.id, o));
                }
            }
            for (const auto& x : te.env_exports) {
                instEnv.push_back(ExportedEnv{x.name, x.op, x.values, name, base + "/env", outputs});
            }
        }
        if (gin) {
            auto o = std::make_shared<Own>();
            o->ok = true;
            o->view.exports = te.exports;
            o->view.visible = te.exports;
            o->view.session = te.session;
            o->view.own_origins = ownOrigins;
            o->view.env = instEnv;
            own = std::move(o);
        }
        for (const auto& x : passedEnv) instEnv.push_back(x);
        // Like its archives, a shared library's system libraries are
        // linked into it, not passed up (CXX-002).
        const bool passesSyslibs = !te.exports.contains("shared");
        if (!passesSyslibs) {
            passedSyslibs.clear();
            passedModules.clear();
        }
        ev.reads = reads;
        ev.visible = std::move(visible);
        ev.own_origins = std::move(ownOrigins);
        ev.passed_origins = passedShared;
        ev.syslibs = std::move(passedSyslibs);
        ev.syslib_modules = std::move(passedModules);  // PKGCONFIG-002
        ev.syslib_module_headers = std::move(passedModuleHeaders);
        ev.env = std::move(instEnv);
        ev.seen_module_scans = std::move(seenModuleScans);
        {
            std::lock_guard lock(checks->mu);
            ev.checks = checks->reads;
        }
        if (checkKept_) {
            if (auto e = checkWritten(name, ev)) return RoundEnd{true, *e};
        }
        recordEvaluated(name, cfg, ev, std::move(passedCover), ownGives(keptOf, ev));
        return RoundEnd{};
        };
        // Its kept evaluation, if everything that evaluation read is as it
        // was (ENGINE-020 rules 2 to 4): found under what is known before
        // evaluating, then checked for what it read of the disk and of
        // tasks' toolchains. Task instances that require each other use
        // theirs only if each of them can.
        std::optional<Evaluated> keptEv;
        std::string evaluatedWhy;
        // Which kept evaluation it is, for its kept fingerprints (IDENT-005
        // rule 2 a).
        std::optional<ident::Digest> keptIs;
        const keep::Store* store = keptWrite_ ? keptStore() : nullptr;
        if (keptWrite_) {
            std::vector<std::pair<std::string, bool>> depEntries;
            for (std::size_t k = 0; k < entries; ++k) depEntries.emplace_back(resolved[k].name, resolved[k].private_);
            keptOf = keptItems(name, def, params, cfg, depEntries, evaluatedDeps);
            if (keptOf) keptKey = keptKeyOf(*keptOf);
            if (group) {
                auto all = groupKeptKey(*group, name, keptKey);
                if (auto* e = std::get_if<JobError>(&all)) return *e;
                keptKey = std::get<std::optional<ident::Digest>>(all);
            }
            bool ok = false;
            std::vector<dsl::DiskRead> disk;
            std::vector<KeptLookup> lookups;
            Evaluated kept;
            if (!keptRead_) {
                evaluatedWhy = "of --evaluate";
            } else if (!store || !keptKey) {
                evaluatedWhy = "its evaluation can't be kept";
            } else if (auto bytes = store->Read(name, *keptKey); !bytes) {
                if (store->Has(name, *keptKey)) evaluatedWhy = "its kept evaluation can't be read";
                else evaluatedWhy = keptOf ? keptMissReason(*store, name, *keptOf) : std::string("its evaluation can't be kept");
            } else {
                // Its big lists and maps are kept apart, each once.
                keep::RecordBlobs blobs(&*keptBlobs_);
                keep::Reader r(*bytes);
                r.blobs = &blobs;
                keep::Get(r, disk);
                keep::Get(r, lookups);
                keep::Get(r, kept);
                if (!r.ok || r.at != bytes->size() || !kept.evaluation) evaluatedWhy = "its kept evaluation can't be read";
                else if (auto bad = keptInvalid(ctx, cfg, self, ws, disk, lookups, kept)) evaluatedWhy = *bad;
                else ok = true;
                if (ok && !group) keptIs = keptEvaluationId(*keptKey, *bytes);
            }
            if (group) {
                auto all = groupKeptVerdict(*group, name, ok);
                if (auto* e = std::get_if<JobError>(&all)) return *e;
                if (ok && !std::get<bool>(all)) evaluatedWhy = "a task instance that requires it back is evaluated";
                ok = std::get<bool>(all);
            }
            if (ok) keptEv = std::move(kept);
        }
        if (keptEv && !checkKept_) {
            ev = std::move(*keptEv);
            keptEv.reset();
            reads = ev.reads;
            // The origins that what it passes up holds all of: those its
            // dependencies' do, as merging them finds (mergeDep).
            std::vector<std::uint64_t> cover;
            const bool anyPrivate = std::any_of(resolved.begin(), resolved.begin() + entries, [](const Dep& d) { return d.private_; });
            for (std::size_t k = 0; k < entries; ++k) {
                const Instance* dep = evaluatedDeps[k];
                if (!dep || (anyPrivate && resolved[k].private_) || dep->origins_id == 0 || !dep->origins_cover) continue;
                std::vector<std::uint64_t> all;
                std::set_union(cover.begin(), cover.end(), dep->origins_cover->begin(), dep->origins_cover->end(), std::back_inserter(all));
                cover.swap(all);
            }
            if (ev.image_root) {
                std::lock_guard lock(mu_);
                instances_.at(name).image_root = ev.image_root;
            }
            recordEvaluated(name, cfg, ev, std::move(cover), ownGives(keptOf, ev));
            if (group) {
                std::lock_guard lock(mu_);
                if (auto end = groupStepLocked(*group, name, "evaluated")) return *end;
            }
            keptUsed_.fetch_add(1);
            if (opts_.verbosity >= 2) jobEmit(2, std::format("kept: {}: its kept evaluation is used\n", name));
        } else {
            if (!group) {
                RoundEnd end = round(nullptr);
                if (end.done) return end.err;
            } else if (auto end = evaluateGrouped(*group, name, def.name, round, own, directReads, directInstance)) {
                return *end;
            }
            keptEvaluated_.fetch_add(1);
            // JOLT_CHECK_KEPT=1: what was kept is what evaluating gives
            // (rule 10); the debug output is as without the check.
            if (keptEv) {
                if (auto member = evaluatedDiffer(*keptEv, ev)) {
                    return std::format("{}: JOLT_CHECK_KEPT: its kept evaluation isn't what evaluating it gives: they differ in {}", name, *member);
                }
                if (opts_.verbosity >= 2) jobEmit(2, std::format("kept: {}: its kept evaluation is used\n", name));
            } else if (keptWrite_ && opts_.verbosity >= 2) {
                jobEmit(2, std::format("kept: {}: evaluated because {}\n", name, evaluatedWhy));
            }
            if (store && keptKey && keptOf && keepable(*ev.evaluation)) {
                std::vector<dsl::DiskRead> disk;
                for (const auto& [what, answer] : diskReads.answers) disk.push_back(dsl::DiskRead{what.first, what.second, answer});
                std::vector<KeptLookup> lookups;
                {
                    std::lock_guard lock(looked->mu);
                    for (const auto& [what, answer] : looked->seen) lookups.push_back(KeptLookup{std::get<0>(what), std::get<1>(what), std::get<2>(what), answer});
                }
                // Its big lists and maps are kept apart, each as what it
                // adds to that of a task instance it requires: the header
                // lists and maps of staged files it got of them, mostly.
                keep::RecordBlobs blobs(&*keptBlobs_);
                for (std::size_t k = 0; k < entries; ++k) {
                    const Instance* dep = evaluatedDeps[k];
                    if (!dep) continue;
                    // One that is the maps below it stays that: the store
                    // reads the one it kept from those.
                    const auto* lazy = dep->passed_origins.Kept();
                    blobs.maps.push_back(lazy && lazy->Leaves() ? dep->passed_origins.Hold() : dep->passed_origins.Share());
                    for (const auto& [art, fields] : dep->visible) {
                        for (const auto& [f, v] : fields) {
                            if (v.kind != dsl::Value::Kind::list || v.items.size() < keep::BlobStore::Least) continue;
                            // A list in runs stays that: the store reads
                            // the one it kept by its runs.
                            const auto* lazy = v.items.Pieces();
                            blobs.lists.push_back(lazy && lazy->InRuns() ? v.items.Hold() : v.items.Share());
                        }
                    }
                }
                // On a fiber of its own, with its own copy: writing it
                // isn't in the way of the task instances that require
                // this one, nor of the build's first command. The session
                // ends once they are written.
                keptWrites_.Add(1);
                gopp::go([this, store, name, key = *keptKey, of = *keptOf, disk = std::move(disk), lookups = std::move(lookups), blobs = std::move(blobs),
                          kept = std::make_shared<const Evaluated>(ev)]() mutable {
                    keep::Writer w;
                    w.blobs = &blobs;
                    keep::Put(w, disk);
                    keep::Put(w, lookups);
                    keep::Put(w, *kept);
                    store->Write(name, key, w.out);
                    store->Write(itemsName(name), ident::Digest{}, keep::Encode(of));
                    instanceEvaluationKept(name, keptEvaluationId(key, w.out));  // IDENT-005
                    keptWrites_.Done();
                });
            }
        }
        {
            std::lock_guard lock(looked->mu);
            looked->on = false;
        }
        auto& te = *evaluation;
        // The programs its googletest jobs run (CXX-007).
        std::vector<std::string> depNames;
        for (const auto& d : resolved) depNames.push_back(d.name);
        std::map<std::string, ToolFiles> programs;  // by job id
        if (auto e = googletestPrograms(name, def, params, cfg, te.jobs, te.exports, depNames, programs)) return e;
        // Its tools: the executables in their tasks' bin artifacts (DSL-008).
        std::map<std::string, ToolFiles> tools;
        std::map<std::string, std::pair<dsl::ToolRef, std::string>> toolRefs;  // the tool line and the tool's instance
        for (const auto& t : te.tools) {
            if (auto e = resolveDep(t.dep, /*entry=*/false)) return e;
            std::string inst = resolved.back().name;
            std::lock_guard lock(mu_);
            {
                auto st = waitSettledLocked(inst);
                if (st == Instance::State::failed) {
                    if (pendingInstances_.contains(inst)) return pendingCheckLocked(name);
                    return std::format("the tool \"{}\" of \"{}\" failed", inst, name);
                }
                if (st != Instance::State::evaluated) return std::nullopt;  // as for dependencies above
            }
            auto tf = toolFiles(t, inst, instances_.at(inst).exports);
            if (auto* e = std::get_if<std::string>(&tf)) return *e;
            withLib(std::get<ToolFiles>(tf), instances_.at(inst).exports, instances_.at(inst).own_origins.Map());  // DSL-037 rules 10 to 12
            tools[t.name] = std::get<ToolFiles>(tf);
            // A Java program's launcher runs with the java toolchain of the
            // tool task's configuration (JAVA-003 rule 6).
            if (const auto& jobs = instances_.at(inst).info.jobs;
                std::any_of(jobs.begin(), jobs.end(), [](const dsl::DeclaredJob& j) { return j.kind == "java.bin"; })) {
                const std::string& c = instances_.at(inst).info.config;
                const dsl::Config* cp = nullptr;
                if (auto it = configs_.find(c); it != configs_.end()) cp = &it->second;
                else if (auto d = derived_.find(c); d != derived_.end()) cp = &d->second;
                if (cp && cp->JavaToolchain()) tools[t.name].java_config = cp;
            }
            instances_.at(name).tools_used[t.name] = inst;
            toolRefs.insert_or_assign(t.name, std::pair{t, inst});
        }
        if (auto e = checkToolUses(te, tools, toolRefs)) return e;
        // A job the client would run whose secret it doesn't have fails the
        // build before the job runs (SANDBOX-007); with --remote, the jobs
        // of a task with local = true (DIST-006).
        if (opts_.run_jobs && !inspect_ && !list_ && machine_ && (!remote_ || local)) {
            for (const auto& job : te.jobs) {
                for (const auto& cap : job.caps) {
                    if (!cap.starts_with("secret.")) continue;
                    SecretValue v = LookUpSecret(*machine_, cap.substr(7));
                    if (!v.value) return std::format("{}:{}:{}: {}: caps.{}: {}", job.file, job.pos.line, job.pos.col, name, cap, v.error);
                }
            }
        }
        // A rust toolchain without the llvm-tools that coverage measures
        // Rust tests with fails the evaluation, before any job runs
        // (COVERAGE-001 rule 6); with --remote, or in an image, where the
        // job runs checks its own.
        if (opts_.run_jobs && !inspect_ && !list_ && executor_ && !cfg.root) {
            for (const auto& job : te.jobs) {
                auto cov = job.fields.find("coverage");
                if ((job.kind != "rust.test" && job.kind != "rust.list") || cov == job.fields.end() || !cov->second.b) continue;
                if (auto e = executor_->RustCoverageError(cfg)) return std::format("{}:{}:{}: {}: {}", job.file, job.pos.line, job.pos.col, name, *e);
                break;
            }
        }
        // rule.cxx.tidy with a toolchain that has no clang-tidy fails the
        // evaluation, before any job runs (CXX-010 rule 9); with --remote,
        // or in an image, the machine that runs the job checks its own
        // (rule 12).
        if (opts_.run_jobs && !inspect_ && !list_ && executor_ && !cfg.root &&
            std::any_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) { return j.kind == "cxx.tidy"; })) {
            std::optional<std::string> e;
            if (taskToolchain && !taskToolchain->clang_tidy) {
                const dsl::Toolchain* named = cfg.CxxToolchain();
                e = std::format("the toolchain \"{}\" of the configuration \"{}\" is the task \"{}\"'s, whose export toolchain names no clang_tidy; a "
                                "toolchain definition sets clang_tidy, and a toolchain task exports it (export toolchain {{ clang_tidy = ... }})",
                                named ? named->name : std::string(), cfg.name, taskToolchain->task);
            } else if (!taskToolchain) {
                e = executor_->ClangTidyError(cfg);
            }
            if (e) return std::format("{}:{}:{}: {}: the task \"{}\" uses rule.cxx.tidy, but {}", def.file, def.pos.line, def.pos.col, name, def.name, *e);
        }
        // A task whose links split their programs' debug information with
        // a toolchain that lacks a program they need fails the evaluation,
        // before any job runs (CXX-015 rule 9); with --remote, or in an
        // image, the machine that runs the job checks its own.
        if (opts_.run_jobs && !inspect_ && !list_ && executor_ && !cfg.root) {
            const dsl::Toolchain* named = cfg.CxxToolchain();
            const std::string os = cfg.attrs.contains("os") ? cfg.attrs.at("os").Plain() : std::string();
            for (const auto& job : te.jobs) {
                if (job.kind != "cxx.link" || !named) continue;
                const auto programs = cxx::SplitDebugPrograms(named->kind, os, job.fields);
                if (programs.empty()) continue;
                std::optional<std::string> e;
                if (taskToolchain) {
                    for (const auto& p : programs) {
                        const auto& v = p == "objcopy" ? taskToolchain->objcopy : p == "dsymutil" ? taskToolchain->dsymutil : taskToolchain->strip;
                        if (v) continue;
                        e = std::format("the toolchain \"{}\" of the configuration \"{}\" is the task \"{}\"'s, whose export toolchain names no {}; a "
                                        "toolchain task exports it (export toolchain {{ {} = ... }})",
                                        named->name, cfg.name, taskToolchain->task, p, p);
                        break;
                    }
                } else {
                    e = executor_->SplitDebugError(cfg, programs);
                }
                if (e) {
                    return std::format("{}:{}:{}: {}: the task \"{}\" sets cxx.split_debug = true, which splits its debug information, but {}", def.file,
                                       def.pos.line, def.pos.col, name, def.name, *e);
                }
                break;
            }
        }
        // A task with Windows resources whose toolchain has no resource
        // compiler fails before any job runs (CXX-017 rule 10); with
        // --remote, or in an image, the machine that runs the job checks.
        if (opts_.run_jobs && !inspect_ && !list_ && executor_ && !cfg.root) {
            const dsl::Toolchain* named = cfg.CxxToolchain();
            if (named && std::any_of(te.jobs.begin(), te.jobs.end(), [](const dsl::DeclaredJob& j) { return j.kind == "cxx.resource"; })) {
                const std::string prog = cxx::ResourceCompilerName(named->kind);
                std::optional<std::string> e;
                if (taskToolchain) {
                    if (!taskToolchain->rc) {
                        e = std::format("the toolchain \"{}\" of the configuration \"{}\" is the task \"{}\"'s, whose export toolchain names no rc, its "
                                        "resource compiler ({}); a toolchain task exports it (export toolchain {{ rc = ... }})",
                                        named->name, cfg.name, taskToolchain->task, prog);
                    }
                } else {
                    e = executor_->ResourceCompilerError(cfg);
                }
                if (e) {
                    return std::format("{}:{}:{}: {}: the task \"{}\" has Windows resources (cxx.resources, cxx.version or cxx.manifest), but {}", def.file,
                                       def.pos.line, def.pos.col, name, def.name, *e);
                }
            }
        }
        if (opts_.run_jobs) declareToolchainJobs(name, cfg, te);  // PYTHON-001, PERL-001, DOTNET-001, JAVA-001
        if (opts_.run_jobs && !te.creating.empty()) {  // DSL-031
            auto fe = std::make_shared<ForEachCreation>();
            fe->creating = te.creating;
            fe->create = te.create;
            fe->def = def;
            fe->params = params;
            fe->cfg = &cfg;
            fe->env = te.env;
            fe->reads = reads;
            fe->tools = tools;
            fe->programs = programs;
            fe->staged = stagedShared;
            fe->syslibs = seenSyslibs;
            fe->syslib_modules = seenModules;
            fe->syslib_module_headers = seenModuleHeaders;
            fe->task_toolchain = taskToolchain;
            fe->seen_env = seenEnv;
            fe->from_tasks = fromTasks;
            fe->tool_refs = toolRefs;
            fe->deps = depNames;
            fe->exports = te.exports;
            std::lock_guard lock(mu_);
            instances_.at(name).for_each = std::move(fe);
        }
        // Whether it uses its kept fingerprints (IDENT-005), found before
        // its jobs are declared.
        std::shared_ptr<const InstanceFingerprints> keptFingerprints;
        if (opts_.run_jobs &&
            instanceFingerprintsAllowed(te, tools, programs, group != nullptr, wsOf(def.file), cfg, !seenModules.empty() && !taskToolchain)) {
            JobError listsDiffer;  // JOLT_CHECK_KEPT
            keptFingerprints = instanceFingerprints(name, cfg, te, keptIs, listsDiffer);
            if (listsDiffer) return listsDiffer;
        }
        if (keptFingerprints && !checkKept_ && defers(te.jobs, *keptFingerprints)) {
            // Its jobs, which have their kept fingerprints before one is
            // looked up, are declared in full only if one is executed.
            auto later = std::make_shared<DeferredJobs>();
            later->def = def;
            later->params = params;
            later->cfg = &cfg;
            // The evaluation's jobs, which its record holds too
            // (recordEvaluated): shared, not copied.
            later->jobs = te.jobs.Share();
            if (!later->jobs) later->jobs = std::make_shared<const std::vector<dsl::DeclaredJob>>();
            te.jobs.clear();
            later->env = te.env;
            later->reads = std::move(reads);
            later->staged = stagedShared;
            later->syslibs = std::move(seenSyslibs);
            later->syslib_modules = std::move(seenModules);
            later->syslib_module_headers = std::move(seenModuleHeaders);
            later->task_toolchain = taskToolchain;
            later->seen_env = std::move(seenEnv);
            deferJobs(name, std::move(later), *keptFingerprints);
        } else {
            if (opts_.run_jobs) declareJobs(name, def, params, cfg, te, reads, tools, programs, stagedShared, seenSyslibs, seenModules, seenModuleHeaders,
                                            taskToolchain, seenEnv);
            // Its jobs have their kept fingerprints before one is looked up.
            if (keptFingerprints && !checkKept_) {
                for (const auto& j : keptFingerprints->jobs) recordFingerprint(j.id, j.fingerprint);
            }
            if (opts_.run_jobs) declareGoCaches(name, cfg, te, taskToolchain);  // GO-001 rule 9, once its jobs are declared
        }
        if (group) {
            // With task instances that require it back: once the jobs of
            // each are declared, since theirs read each other's outputs;
            // and not when they read them in a cycle (ENGINE-019 rule 10).
            std::lock_guard lock(mu_);
            if (auto end = groupStepLocked(*group, name, "declared")) return *end;
            if (!group->jobCycle) group->jobCycle = jobCycleLocked(*group);
            if (const auto& cycle = *group->jobCycle) {
                if (name != *group->members.begin()) return afterGroupFailureLocked(*group, name);
                return *cycle;
            }
        }
        {
            // Evaluated, and its jobs are declared, so tasks that read its
            // artifacts can need them.
            std::lock_guard lock(mu_);
            auto& inst = instances_.at(name);
            inst.out_dir = filepath::Join(root_, ".jolt", "out", encode(cfg.name), outName(def, params, cfg)).str();
            inst.task_dir = parentPath(def.file);
            inst.state = Instance::State::evaluated;
            settledLocked(inst);
            placeArtifacts(name);
            changed_.Broadcast();
            for (const auto& o : inst.wanted) {
                if (auto e = wantJob(name, o)) return e;
            }
        }
        return std::nullopt;
    }

    // Whether a job has a request's output, or an output that matches it
    // when it is a pattern (ENGINE-010, ENGINE-014 rules 1 and 2).
    static bool hasOutput(const dsl::DeclaredJob& j, const std::string& output) {
        if (!IsOutputPattern(output)) return std::find(j.outputs.begin(), j.outputs.end(), output) != j.outputs.end();
        return std::any_of(j.outputs.begin(), j.outputs.end(), [&](const std::string& o) { return MatchesOutputPattern(output, o); });
    }

    // The error of a request's output that no job has, naming it and the
    // task instance (ENGINE-010 rule 2, ENGINE-014 rule 5).
    static std::string noJob(const std::string& instance, const std::string& output, bool created) {
        if (IsOutputPattern(output)) {
            return std::format("no output of a job of the task instance \"{}\" matches the pattern \"{}\"{}", instance, output,
                               created ? ", nor one of a job its jobs created" : "");
        }
        if (created) return std::format("no job of the task instance \"{}\" declares the output \"{}\", and no job its jobs created has it", instance, output);
        return std::format("no job of the task instance \"{}\" declares the output \"{}\"", instance, output);
    }

    // Needs the job of an evaluated task instance that has output
    // (ENGINE-010): a job it declares, which wins (rule 7), or else a job
    // that one of its creating jobs creates when it runs (rule 6). A
    // pattern needs every job with an output that matches, those its
    // creating jobs create too, and so all of its creating jobs, whether or
    // not a declared job matches (ENGINE-014 rule 3). Called with mu_ held.
    JobError wantJob(const std::string& instance, const std::string& output) {
        const auto& inst = instances_.at(instance);
        const bool pattern = IsOutputPattern(output);
        bool found = false;
        for (const auto& j : inst.info.jobs) {
            if (!hasOutput(j, output)) continue;
            found = true;
            if (!declared_.contains(j.id)) return std::nullopt;  // jobs aren't run (tests of evaluation)
            announced_.insert(j.id);
            need(j.id);
            if (!pattern) return std::nullopt;
        }
        // Without a creating job, no job can have it: an error before any
        // job runs (rule 2, ENGINE-014 rule 5).
        const auto creating = std::find_if(inst.info.jobs.begin(), inst.info.jobs.end(), [](const dsl::DeclaredJob& j) { return createsJobs(j); });
        if (creating == inst.info.jobs.end()) {
            if (found) return std::nullopt;
            return noJob(instance, output, false);
        }
        // Jobs aren't run (tests of evaluation, jolt inspect, jolt list):
        // what its creating jobs create isn't known.
        if (!declared_.contains(creating->id) || inspect_ || list_) return std::nullopt;
        wantCreated(instance, output);
        return std::nullopt;
    }

    // The job that needs every creating job of a task instance that hasn't
    // created its jobs yet, and, once they all have, those they created
    // that create jobs too, at any depth; then the created job that has
    // output, or every job with an output that matches a pattern
    // (ENGINE-014 rule 3), or fails the build if none has (ENGINE-010 rules
    // 6 and 8, ENGINE-014 rule 5). A creating job that fails fails the
    // build before it (rule 9). Called with mu_ held.
    JobId wantCreated(const std::string& instance, const std::string& output) {
        std::vector<JobId> deps;
        std::set<std::string> pending;
        bool scans = false;
        for (const auto& id : declaredOf(instance)) {
            const Declared& d = declared_.at(id);
            if (!d.creates || d.created) continue;
            pending.insert(id);
            // A scan's compile is created with the others of its task
            // instance, once every scan result is known (CXX-006).
            if (d.job->kind == "cxx.scan") {
                scans = true;
                continue;
            }
            deps.push_back(need(id));
        }
        if (scans) deps.push_back(modulesJob(instance));
        return build_.Add(JobSpec{"want", std::format("{}:{}", instance, output), std::move(deps),
                                  [this, instance, output, pending = std::move(pending)](JobContext& ctx) -> JobError {
            std::lock_guard lock(mu_);
            if (!pending.empty()) {
                // The jobs they created that create jobs (rule 6). Each
                // creating job is needed once: it has created its jobs once
                // it succeeded.
                for (const auto& id : pending) {
                    if (!declared_.at(id).created) return std::format("{}: it succeeded without creating its jobs", declared_.at(id).req.name);
                }
                ctx.HandOver(wantCreated(instance, output));
                return std::nullopt;
            }
            bool found = false;
            for (const auto& j : instances_.at(instance).info.jobs) {
                if (!hasOutput(j, output)) continue;
                found = true;
                announced_.insert(j.id);
                need(j.id);
                if (!IsOutputPattern(output)) return std::nullopt;
            }
            if (found) return std::nullopt;
            return noJob(instance, output, true);
        }});
    }

    // ---- jolt compdb (IDE-002)

    std::string compdbPath_;  // the database's path
    // The requests' task instances, by the request's position (rule 3).
    std::vector<std::pair<std::size_t, std::string>> compdbRoots_;
    // The task instances whose compiles belong to the database, and those
    // of them whose compiles are known (rule 2); under mu_.
    std::set<std::string> compdbReached_, compdbDeclared_;
    // Each task instance's compiles, by job id, in their order, and each
    // one's entry once it is known (rule 3); under mu_.
    std::map<std::string, std::vector<std::string>> compdbCompiles_;
    std::map<std::string, CompdbEntry> compdbEntries_;

    // A task instance's directory below .jolt/out and .jolt/compdb:
    // <config>/<task> (ENGINE-004 rules 11 and 12). Called with mu_ held.
    std::string instanceDir(const std::string& name) {
        const std::string out = filepath::Join(root_, ".jolt", "out").str() + "/";
        const std::string& dir = instances_.at(name).out_dir;
        return dir.starts_with(out) ? dir.substr(out.size()) : dir;
    }

    // A task instance whose compiles belong to the database: requested, or
    // required by one, directly or through others (rule 2). Once it is
    // evaluated, its compiles' entries are made, which needs the jobs that
    // make their inputs available, and the task instances it requires are
    // reached; those are evaluated before it is. Called with mu_ held.
    void compdbReach(const std::string& name, bool) {
        if (inspect_ || !opts_.run_jobs) return;
        compdbReached_.insert(name);
        Instance& inst = instances_.at(name);
        if (inst.state != Instance::State::evaluated || !compdbDeclared_.insert(name).second) return;
        compdbDeclare(name);
        const std::vector<std::string> deps = inst.info.deps;
        for (const auto& d : deps) compdbReach(d, true);
    }

    // The job that makes the entries of a task instance's compiles, in the
    // order it declares them (rule 3), once the jobs that create its
    // compiles have: its C++20 modules' scans (CXX-006). Called with mu_
    // held.
    void compdbDeclare(const std::string& name) {
        std::vector<JobId> deps;
        bool scans = false;
        for (const auto& id : declaredOf(name)) {
            const Declared& d = declared_.at(id);
            if (d.creates && !d.created && d.job->kind == "cxx.scan") scans = true;
            // The import jobs of rule.cmake's and rule.meson's native modes,
            // which create the imported compiles (CMAKE-002, MESON-002).
            if (d.creates && !d.created && cmake::native::IsImport(d.job->kind)) deps.push_back(need(id));
        }
        if (scans) deps.push_back(modulesJob(name));
        build_.Add(JobSpec{"compdb", name, std::move(deps), [this, name](JobContext&) -> JobError {
            std::lock_guard lock(mu_);
            std::vector<std::pair<std::size_t, std::string>> compiles;
            for (const auto& id : declaredOf(name)) {
                const Declared& d = declared_.at(id);
                if (d.job->kind == "cxx.compile" || compdbEdge(*d.job)) compiles.emplace_back(d.index, id);
            }
            std::sort(compiles.begin(), compiles.end());
            auto& list = compdbCompiles_[name];
            for (const auto& [k, id] : compiles) {
                list.push_back(id);
                compdbEntry(id);
            }
            return std::nullopt;
        }});
    }

    // An imported job whose edge has deps = gcc and a depfile: a compile
    // (IDE-002 rule 2).
    static bool compdbEdge(const dsl::DeclaredJob& job) {
        // Not yet rule.ninja's, whose sources are in its build directory
        // (NINJA-001).
        if (!cmake::native::IsEdge(job.kind) || job.kind == "ninja.edge") return false;
        auto it = job.fields.find("depfile");
        return it != job.fields.end() && !it->second.Plain().empty();
    }

    // Whether the job produces the toolchain artifact of a toolchain from a
    // task (DSL-016).
    static bool producesToolchain(const TaskToolchain& tt, const std::string& id) {
        for (const dsl::Value* v : {&tt.cc, &tt.cxx, &tt.ar}) {
            if (v->producer == id) return true;
        }
        return (tt.sysroot && tt.sysroot->producer == id) || (tt.link && tt.link->producer == id) || (tt.rc && tt.rc->producer == id);
    }

    // The job that makes a compile's entry, after the jobs that make its
    // inputs available, which become needed; the compile itself isn't
    // looked up or run (rule 4). Called with mu_ held.
    void compdbEntry(const std::string& id) {
        const Declared& d = declared_.at(id);
        std::vector<JobId> deps;
        for (const auto& p : d.producers) deps.push_back(need(p));
        auto creq = std::make_shared<CompdbRequest>();
        creq->dir = filepath::Join(root_, ".jolt", "compdb").str();
        creq->own = instanceDir(d.instance);
        creq->tmp = std::to_string(d.index);
        for (const auto& p : d.producers) {
            const bool toolchain = d.req.task_toolchain && producesToolchain(*d.req.task_toolchain, p);
            creq->producers[p] = filepath::Join(instanceDir(declared_.at(p).instance), toolchain ? "toolchain" : ".out").str();
        }
        build_.Add(JobSpec{"compdb", d.req.name, std::move(deps), [this, id, creq = std::shared_ptr<const CompdbRequest>(std::move(creq))](JobContext&) -> JobError {
            RunRequest req;
            std::shared_ptr<const dsl::DeclaredJob> job;
            std::set<std::string> producers;
            {
                std::lock_guard lock(mu_);
                const Declared& x = declared_.at(id);
                if (x.error) return *x.error;
                req = x.req;
                job = x.job;
                producers = x.producers;
                markLocked(req, x.instance);
            }
            req.job = job.get();
            {
                std::lock_guard lock(*fpsMu_);
                for (const auto& p : producers) req.producers[p] = fps_->at(p);
            }
            req.compdb = creq;
            RunResult r = executor_->Run(req);
            if (r.error) return *r.error;
            if (!r.compdb) return std::format("{}: it has no compilation database entry", req.name);
            std::lock_guard lock(mu_);
            compdbEntries_[id] = std::move(*r.compdb);
            return std::nullopt;
        }});
    }

    // Once every needed job has succeeded: places what the entries name
    // below .jolt/compdb and writes the database (rules 6, 11, 12, 14).
    void finishCompdb(SessionResult& res) {
        std::vector<CompdbEntry> entries;
        std::size_t compiles = 0;  // the entries of compiles (rule 14)
        std::vector<std::string> roots;
        {
            std::lock_guard lock(mu_);
            std::sort(compdbRoots_.begin(), compdbRoots_.end());
            std::set<std::string> seen;
            std::vector<std::string> order;
            // Each task instance followed by those it requires, in
            // dependency order, each where it is first reached (rule 3).
            std::function<void(const std::string&)> visit = [&](const std::string& n) {
                if (!seen.insert(n).second) return;
                order.push_back(n);
                auto it = instances_.find(n);
                if (it == instances_.end()) return;
                for (const auto& d : it->second.info.deps) visit(d);
            };
            for (const auto& [k, n] : compdbRoots_) {
                if (std::find(roots.begin(), roots.end(), n) == roots.end()) roots.push_back(n);
                visit(n);
            }
            for (const auto& n : order) {
                // The entry of its first C++ compile, else of its first C
                // one, in the order it declares them, which follows its
                // sources (CXX-012 rule 4).
                const CompdbEntry* cxx = nullptr;
                const CompdbEntry* c = nullptr;
                for (const auto& id : compdbCompiles_[n]) {
                    auto it = compdbEntries_.find(id);
                    if (it == compdbEntries_.end()) continue;
                    entries.push_back(it->second);
                    ++compiles;
                    const dsl::DeclaredJob& job = *declared_.at(id).job;
                    if (job.kind != "cxx.compile") continue;
                    std::string language = job.language;
                    if (language.empty() && !job.inputs.empty()) language = cxx::LanguageOf(job.inputs[0].text).value_or("");
                    if (language == "c++" && !cxx) cxx = &it->second;
                    if (language == "c" && !c) c = &it->second;
                }
                // Its header sources' entries, after its compiles' (CXX-012
                // rule 4); none without a C or C++ compile. A header source
                // is a file of its workspace (DSL-002).
                auto inst = instances_.find(n);
                if (inst == instances_.end() || (!cxx && !c)) continue;
                for (const auto& h : inst->second.info.header_sources) {
                    if (!h.producer.empty()) continue;
                    entries.push_back(CompdbHeaderEntry(cxx ? *cxx : *c, cxx ? "c++" : "c", filepath::Join(root_, h.text).str()));
                }
            }
        }
        std::vector<CompdbPlacement> placements;
        for (const auto& e : entries) placements.insert(placements.end(), e.placements.begin(), e.placements.end());
        auto failed = [&](const std::string& e) {
            res.errors.push_back(e);
            res.report.succeeded = false;
        };
        if (auto e = PlaceCompdb(*cache_, filepath::Join(root_, ".jolt", "compdb").str(), placements, compdbPath_)) return failed(*e);
        if (auto e = ReplaceFile(compdbPath_, CompdbJson(entries))) return failed(*e);
        // Header sources' entries aren't compiles (CXX-012 rule 4).
        if (compiles == 0) {
            std::string names;
            for (std::size_t k = 0; k < roots.size(); ++k) names += (k == 0 ? "" : k + 1 == roots.size() ? " and " : ", ") + roots[k];
            std::lock_guard lock(mu_);
            notes_.push_back(std::format("warning: {} {} no C or C++ compiles", names,
                                         roots.size() == 1 ? "and the task instances it requires have" : "and the task instances they require have"));
        }
        res.compdb_path = compdbPath_;
        res.compdb_entries = entries.size();
    }

};

}  // namespace

std::variant<Request, std::string> ParseRequest(const std::string& s) {
    constexpr auto npos = std::string::npos;
    Request r;
    r.text = s;
    auto fail = [&](std::string_view why) { return std::format("\"{}\": {}", s, why); };
    std::size_t i = s.find_first_of(":@");
    r.task = s.substr(0, i);
    if (r.task.empty()) return fail("the task's name is missing");
    if (i == npos) return r;
    // Whether the part at p binds a parameter: it holds "=" before the first
    // ",", "@" or ":". A part after ":" that doesn't names a job by its
    // output (ENGINE-010).
    auto binds = [&](std::size_t p) {
        std::size_t e = s.find_first_of(",@:=", p);
        return e != npos && s[e] == '=';
    };
    // The ":" that separate parameters in the form with one colon per
    // parameter, an error whose hint gives the form with commas.
    std::vector<std::size_t> colons;
    if (s[i] == ':' && binds(i + 1)) {
        std::size_t p = i + 1;
        for (;;) {
            std::size_t eq = s.find('=', p);
            std::string name = s.substr(p, eq - p);
            if (name.empty()) return fail("a parameter's name is missing before \"=\"");
            p = eq + 1;
            std::string value;
            const bool quoted = p < s.size() && (s[p] == '\'' || s[p] == '"');
            if (quoted) {
                // A quoted value, in which ",", ":" and "@" are literal.
                const char q = s[p];
                std::size_t close = s.find(q, p + 1);
                if (close == npos) return fail(std::format("the value of the parameter \"{}\" has no closing {}", name, q));
                value = s.substr(p + 1, close - p - 1);
                p = close + 1;
                if (p < s.size() && s[p] != ',' && s[p] != '@' && s[p] != ':') {
                    return fail(std::format("the quoted value of the parameter \"{}\" is followed by \"{}\", not by \",\", \"@\" or \":\"", name, s[p]));
                }
            } else {
                // An unquoted value ends at the next ",", "@" or ":".
                std::size_t e = s.find_first_of(",@:", p);
                if (e == npos) e = s.size();
                value = s.substr(p, e - p);
                p = e;
            }
            // An unquoted none is the literal none (DSL-033).
            const bool none = !quoted && value == "none";
            r.bindings.push_back(dsl::Binding{std::move(name), std::move(value), "", {}});
            r.bindings.back().none = none;
            if (p < s.size() && s[p] == ',') {
                if (!binds(p + 1)) return fail("parameters are bound as <param>=<value>, separated by \",\"");
                ++p;
                continue;
            }
            if (p < s.size() && s[p] == ':' && binds(p + 1)) {
                colons.push_back(p++);
                continue;
            }
            i = p;
            break;
        }
    }
    if (!colons.empty()) {
        std::string hint = s;
        for (std::size_t c : colons) hint[c] = ',';
        return fail(std::format("params are separated by ',': {}", hint));
    }
    if (i < s.size() && s[i] == '@') {
        std::size_t e = s.find(':', i + 1);
        r.config = s.substr(i + 1, e == npos ? npos : e - i - 1);
        if (r.config->empty()) return fail("a configuration's name is missing after \"@\"");
        // A request can't name an execution platform (DSL-007).
        if (*r.config == "exec" || r.config->ends_with(".exec")) {
            return fail("exec names the execution platform of the configuration of a requiring task, in a requires entry or a tool; a request "
                        "names a configuration of jolt.workspace or host");
        }
        i = e;
    }
    if (i < s.size()) {
        // What follows the last ":" names one job by its output (ENGINE-010).
        r.output = s.substr(i + 1);
        if (r.output->empty()) return fail("a job's output is missing after \":\"");
    }
    return r;
}

bool IsOutputPattern(std::string_view output) { return output.find_first_of("*?") != std::string_view::npos; }

namespace {

// One path part against one part of a pattern: '*' and '?' within it,
// every other character itself (ENGINE-014 rule 2).
bool matchPart(std::string_view pat, std::string_view part) {
    if (pat.empty()) return part.empty();
    if (pat[0] == '*') {
        for (std::size_t k = 0; k <= part.size(); ++k) {
            if (matchPart(pat.substr(1), part.substr(k))) return true;
        }
        return false;
    }
    if (part.empty()) return false;
    if (pat[0] != '?' && pat[0] != part[0]) return false;
    return matchPart(pat.substr(1), part.substr(1));
}

std::vector<std::string_view> splitSlash(std::string_view s) {
    std::vector<std::string_view> out;
    for (std::size_t b = 0;;) {
        const std::size_t e = s.find('/', b);
        out.push_back(s.substr(b, e == std::string_view::npos ? std::string_view::npos : e - b));
        if (e == std::string_view::npos) return out;
        b = e + 1;
    }
}

bool matchParts(const std::vector<std::string_view>& pat, std::size_t p, const std::vector<std::string_view>& path, std::size_t k) {
    if (p == pat.size()) return k == path.size();
    if (pat[p] == "**") {
        // As the last part, any file below, as in the recipes' glob
        // (DSL-003); otherwise any number of directories, none included.
        if (p + 1 == pat.size()) return k < path.size();
        for (std::size_t j = k; j < path.size(); ++j) {
            if (matchParts(pat, p + 1, path, j)) return true;
        }
        return false;
    }
    return k < path.size() && matchPart(pat[p], path[k]) && matchParts(pat, p + 1, path, k + 1);
}

}  // namespace

bool MatchesOutputPattern(std::string_view pattern, std::string_view output) {
    return matchParts(splitSlash(pattern), 0, splitSlash(output), 0);
}

std::string StatusText(const BuildStatus& s, std::size_t width) {
    std::string t = std::format("{} succeeded, {} cached, {} running, {} waiting, {} failed", s.succeeded, s.cached, s.running, s.waiting, s.failed);
    if (!s.longest.empty()) {
        // As job lines write it, but in whole seconds under 10 s, so that it
        // changes once per second (ENGINE-006 rule 14).
        const std::string running = s.longest_seconds < 10 ? std::format("{} s", static_cast<int>(std::max(0.0, s.longest_seconds)))
                                                           : TotalTimeText(std::chrono::duration<double>(s.longest_seconds));
        t += std::format(" | {} {}", s.longest, running);
    }
    return CutToWidth(t, width);
}

std::string InterruptedText(std::size_t running) {
    if (running == 0) return "interrupted";
    return std::format("interrupted: waiting for {} running job{}; interrupt again to cancel them", running, running == 1 ? "" : "s");
}

ListResult ListTasks(const SessionOptions& opts) {
    SessionOptions o = opts;
    o.requests.clear();
    o.run_jobs = false;
    Session s(o);
    s.SetList();
    SessionResult r = s.Run();
    ListResult out;
    out.exit_code = r.exit_code;
    out.errors = r.errors;
    if (r.exit_code == 0) out.tasks = s.TaskNames();
    return out;
}

NugetLockResult NugetLock(const SessionOptions& opts, const std::vector<std::string>& names, const std::function<void(const std::string&)>& print) {
    NugetLockResult out;
    SessionOptions o = opts;
    o.requests.clear();
    o.run_jobs = false;
    o.logs = false;
    Session s(o);
    s.SetList();
    SessionResult r = s.Run();
    if (r.exit_code != 0) {
        // An error of jolt.workspace or the rules files (DOTNET-002 rule 8).
        out.exit_code = 2;
        out.errors = r.errors;
        return out;
    }
    const dsl::Toolchains& all = s.RootToolchains();
    std::vector<const dsl::Toolchain*> chosen;
    if (names.empty()) {
        for (const auto& [n, t] : all) {
            if (t.kind == "dotnet" && !t.nuget_packages.empty() && !t.file.empty()) chosen.push_back(&t);
        }
    }
    for (const auto& n : names) {
        auto it = all.find(n);
        if (it == all.end()) {
            out.errors.push_back(std::format("jolt generate nuget.lock: \"{}\" isn't a toolchain of the workspace's rules", n));
        } else if (it->second.kind != "dotnet") {
            out.errors.push_back(std::format("jolt generate nuget.lock: the toolchain \"{}\" is a {} toolchain, not a dotnet toolchain", n, it->second.kind));
        } else if (it->second.nuget_packages.empty()) {
            out.errors.push_back(std::format("jolt generate nuget.lock: the dotnet toolchain \"{}\" sets no packages", n));
        } else {
            chosen.push_back(&it->second);
        }
    }
    if (!out.errors.empty()) {
        out.exit_code = 2;
        return out;
    }
    // The requests carry the credentials of the feed's hosts, from
    // client.conf and this machine's secrets (DOTNET-002 rule 2,
    // DOWNLOAD-003 rule 2); no value is in what it prints (rule 6).
    download::Options http = opts.http;
    if (!http.credentials) http.credentials = s.Credentials();
    auto redact = [&](std::string text) { return http.credentials ? http.credentials->Redact(std::move(text)) : text; };
    auto [tmp, terr] = os::MkdirTemp("", "jolt-nuget-*");
    if (terr) {
        out.exit_code = 1;
        out.errors.push_back(std::format("jolt generate nuget.lock: can't make a temporary directory: {}", std::string(terr.Error().view())));
        return out;
    }
    for (const dsl::Toolchain* t : chosen) {
        dotnet::LockRequest req;
        req.toolchain = t->name;
        req.packages = t->nuget_packages;
        req.target_framework = t->target_framework;
        req.source = s.NugetSourceOf(*t).first;
        req.lock_path = t->lock;
        req.lock_file = filepath::Join(s.Root(), t->lock).str();
        auto res = dotnet::LockToolchain(req, filepath::Join(tmp.str(), t->name).str(), http);
        if (!res.ok) {
            out.exit_code = 1;
            out.errors.push_back(redact(res.error));
            continue;
        }
        for (const auto& l : res.lines) print(redact(std::format("{}: {}", t->name, l)));
    }
    (void)os::RemoveAll(tmp.str());
    return out;
}

NugetLockResult HelmLock(const SessionOptions& opts, const std::vector<std::string>& dirs, const std::function<void(const std::string&)>& print) {
    NugetLockResult out;
    SessionOptions o = opts;
    o.requests.clear();
    o.run_jobs = false;
    o.logs = false;
    Session s(o);
    s.SetList();
    SessionResult r = s.Run();
    if (r.exit_code != 0) {
        // An error of the recipes or rules (K8S-005 rule 9, DSL-011 rule 9).
        out.exit_code = 2;
        out.errors = r.errors;
        return out;
    }
    const std::string root = s.Root();
    auto hasChart = [&](const std::string& rel) {
        auto [fi, err] = os::Stat(filepath::Join(root, rel, "Chart.yaml").str());
        return !err && !fi->IsDir();
    };
    // The charts: those named, relative to the working directory, as
    // workspace paths; or every one the root's recipes render that lists
    // dependencies.
    std::vector<std::string> charts;
    for (const auto& d : dirs) {
        std::string abs = filepath::IsAbs(d) ? d : filepath::Join(opts.cwd, d).str();
        auto [rel, rerr] = filepath::Rel(root, abs);
        std::string shown = rerr ? d : rel.str();
        if (rerr || shown.starts_with("..") || !hasChart(shown)) {
            out.errors.push_back(std::format("jolt generate helm.lock: \"{}\" isn't a chart directory of the workspace: it holds no Chart.yaml", d));
            continue;
        }
        charts.push_back(shown);
    }
    if (!out.errors.empty()) {
        out.exit_code = 1;
        return out;
    }
    if (dirs.empty()) {
        for (const auto& c : s.HelmCharts()) {
            if (!hasChart(c)) continue;
            auto [data, err] = os::ReadFile(filepath::Join(root, c, "Chart.yaml").str());
            if (err) continue;
            auto parsed = k8s::ParseChart(gopp::asStringView(data));
            if (auto* ch = std::get_if<k8s::Chart>(&parsed); ch && !ch->dependencies.empty()) charts.push_back(c);
        }
    }
    // The requests carry the credentials of the Docker config file for
    // registries and of client.conf for chart repositories (K8S-005 rule 7);
    // no value is in what it prints.
    download::Options http = opts.http;
    if (!http.credentials) http.credentials = s.Credentials();
    auto redact = [&](std::string text) { return http.credentials ? http.credentials->Redact(std::move(text)) : text; };
    auto [tmp, terr] = os::MkdirTemp("", "jolt-helm-*");
    if (terr) {
        out.exit_code = 1;
        out.errors.push_back(std::format("jolt generate helm.lock: can't make a temporary directory: {}", std::string(terr.Error().view())));
        return out;
    }
    for (const auto& c : charts) {
        auto res = k8s::LockChart(filepath::Join(root, c).str(), c, tmp.str(), http);
        if (!res.ok) {
            out.exit_code = 1;
            out.errors.push_back(redact(std::format("jolt generate helm.lock: {}", res.error)));
            continue;
        }
        for (const auto& l : res.lines) print(redact(l));
    }
    (void)os::RemoveAll(tmp.str());
    return out;
}

CompletionData LoadCompletionData(const SessionOptions& opts) {
    // Every recipe parsed, nothing instantiated, as for jolt list (CLI-001
    // rule 3).
    SessionOptions o = opts;
    o.requests.clear();
    o.defaults.clear();
    o.run_jobs = false;
    o.force = false;
    o.logs = false;
    Session s(o);
    s.SetList();
    SessionResult r = s.Run();
    if (r.exit_code != 0) {
        CompletionData out;
        out.exit_code = r.exit_code;
        return out;
    }
    return s.TakeCompletionData();
}

bool BareJoltBuilds(const SessionOptions& opts) {
    if (FindWorkspace(opts.cwd, opts.cwd).index() == 1) return false;
    ListResult r = ListTasks(opts);
    // With errors, the build reports them as jolt build does.
    if (r.exit_code != 0) return true;
    return std::binary_search(r.tasks.begin(), r.tasks.end(), std::string("default"));
}

InspectResult InspectTask(const SessionOptions& opts, const std::string& request, InspectLevel level) {
    // Neither the session nor the options it reads are destroyed if the
    // process exits after it (SessionOptions::exits_after): a large task's
    // session holds every job it sees.
    std::optional<SessionOptions> ownOptions;
    std::optional<Session> own;
    SessionOptions& o = opts.exits_after ? *new SessionOptions(opts) : ownOptions.emplace(opts);
    o.requests = {request};
    o.run_jobs = true;
    o.force = false;
    Session* s = o.exits_after ? new Session(o) : &own.emplace(o);
    s->SetInspect(level);
    SessionResult r = s->Run();
    InspectResult out;
    out.exit_code = r.exit_code;
    out.errors = r.errors;
    out.inspection = s->TakeInspection();
    if (o.exits_after) {
        s->Finish();
        new std::pair(std::move(r.instances), std::move(r.jobs));
        r.instances.clear();
        r.jobs.clear();
    }
    return out;
}

TaskClash ResolveTaskClash(bool first_remote, bool second_remote) {
    // A task of the workspace root or a directory include of it replaces a
    // remote include's (DSL-024); two of either kind are an error (DSL-004,
    // DSL-022, DSL-024).
    if (first_remote == second_remote) return TaskClash::error;
    return first_remote ? TaskClash::use_second : TaskClash::keep_first;
}

bool IsDefinitionRequest(const std::string& request) {
    for (const char* p : {"rule.", "preset.", "host.", "syslib."}) {
        if (request.starts_with(p)) return true;
    }
    return false;
}

DefinitionsResult InspectDefinitions(const SessionOptions& opts, const std::string& request) {
    DefinitionsResult out;
    auto dot = request.find('.');
    std::string kind = request.substr(0, dot);
    std::string name = dot == std::string::npos ? std::string() : request.substr(dot + 1);
    // Every recipe parsed, nothing instantiated, as for jolt list.
    SessionOptions o = opts;
    o.requests.clear();
    o.run_jobs = false;
    o.force = false;
    o.logs = false;
    Session s(o);
    s.SetList();
    SessionResult r = s.Run();
    out.exit_code = r.exit_code;
    out.errors = r.errors;
    if (r.exit_code != 0) return out;
    out.definitions = s.Definitions(kind, name);
    if (out.definitions.empty()) {
        static const std::map<std::string, std::string> what = {
            {"rule", "rule"}, {"preset", "preset"}, {"host", "host program"}, {"syslib", "system library"}};
        out.exit_code = 2;
        out.errors.push_back(std::format("there is no {} named \"{}\"", what.at(kind), request));
    }
    return out;
}

CheckResult CheckRecipe(const SessionOptions& opts, const std::string& file) {
    SessionOptions o = opts;
    o.requests.clear();
    o.run_jobs = false;
    o.force = false;
    o.logs = false;
    o.keep_going = true;
    o.status = nullptr;
    o.print = nullptr;
    Session s(o);
    s.SetCheck(file);
    SessionResult r = s.Run();
    // A task instance that read a check without an answer has no errors
    // yet (DSL-044 rule 11).
    std::erase_if(r.errors, [](const std::string& e) { return e.find(PendingCheck) != std::string::npos; });
    return CheckResult{r.errors, s.TakeSymbols(), s.TakeCheckAnswers()};
}

std::vector<CheckAnswer> RunRecipeChecks(const SessionOptions& opts, const std::string& file, bool run) {
    SessionOptions o = opts;
    o.requests.clear();
    o.run_jobs = true;
    o.force = false;
    o.logs = false;
    o.kept = false;
    // A task whose evaluation fails doesn't stop the checks of the others.
    o.keep_going = true;
    o.status = nullptr;
    o.print = nullptr;
    o.check_answers = nullptr;
    Session s(o);
    s.SetRecipeChecks(file, run);
    (void)s.Run();
    return s.TakeCheckAnswers();
}

SessionResult RunSession(const SessionOptions& opts) {
    if (opts.exits_after) {
        // Not destroyed: what it holds goes when the process exits.
        auto* s = new Session(opts);
        SessionResult r = s->Run();
        s->Finish();
        new std::pair(std::move(r.instances), std::move(r.jobs));
        r.instances.clear();
        r.jobs.clear();
        return r;
    }
    Session s(opts);
    SessionResult r = s.Run();
    std::sort(r.instances.begin(), r.instances.end(), [](const InstanceInfo& a, const InstanceInfo& b) { return a.name < b.name; });
    return r;
}

}  // namespace jolt::engine
