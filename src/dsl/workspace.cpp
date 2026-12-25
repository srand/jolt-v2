#include "dsl/format.hpp"
#include "dsl/workspace.hpp"

#include "dsl/eval.hpp"
#include "dsl/lexer.hpp"

#include <algorithm>
#include <format>

namespace jolt::dsl {

namespace {

struct Fail {
    Error err;
};

class Loader {
public:
    explicit Loader(const File& f) : f_(f), ctx_{f.path, {}, nullptr} {}

    WorkspaceSettings Load() {
        const Stmt* ws = nullptr;
        for (const auto& s : f_.stmts) {
            if (s.kind == Stmt::Kind::block && s.keyword == "workspace") {
                if (ws) fail(s.pos, std::format("{} has more than one workspace block; the first is on line {}", f_.path, ws->pos.line));
                ws = &s;
            } else if (s.kind == Stmt::Kind::block && s.keyword == "config") {
                continue;  // DSL-005
            } else {
                fail(s.pos, "jolt.workspace may contain only one workspace block and config blocks");
            }
        }
        if (!ws) fail(Pos{1, 1}, std::format("{} has no workspace block", f_.path));
        if (ws->label) fail(ws->label->pos, "the workspace block has no name: write workspace { ... }");

        WorkspaceSettings out;
        for (const auto& s : ws->body->stmts) {
            if (s.kind == Stmt::Kind::assign && s.target.size() == 1 && s.op == "=") {
                assign(out, s);
            } else if (s.kind == Stmt::Kind::block && !s.label && (s.keyword == "cache" || s.keyword == "scheduler")) {
                std::string url = urlOf(s);
                (s.keyword == "cache" ? out.cache_url : out.scheduler_url) = url;
            } else if (s.kind == Stmt::Kind::block && !s.label && s.keyword == "nix") {
                if (out.nix_shell) fail(s.pos, "the workspace block has more than one nix block");
                out.nix_shell = nixShell(s);
            } else if (s.kind == Stmt::Kind::block && s.keyword == "email") {
                // The email report's recipients (DSL-011 rule 11, ENGINE-015 rule 13).
                if (out.email) fail(s.pos, std::format("the workspace block has more than one email block; the first is on line {}", out.email->line));
                auto e = LoadEmailBlock(f_.path, s, false);
                if (auto* err = std::get_if<Error>(&e)) throw Fail{*err};
                out.email = std::get<EmailBlock>(e);
            } else {
                fail(s.pos, "the workspace block holds default_config, host_toolchain, audit, exclude, include, rules, ca, cache { url = ... }, "
                            "scheduler { url = ... }, nix { shell = ... } and email { ... }");
            }
        }
        return out;
    }

private:
    const File& f_;
    EvalContext ctx_;

    [[noreturn]] void fail(Pos pos, std::string msg) const { throw Fail{Error{f_.path, pos, std::move(msg)}}; }

    Value eval(const Expr& e, const ValueType& t) const {
        auto r = Evaluate(e, Scope(), ctx_, t);
        if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        return std::get<Value>(r);
    }

    void assign(WorkspaceSettings& out, const Stmt& s) const {
        const std::string& key = s.target[0];
        const ValueType path = ValueType::Of(ValueType::Kind::path);
        if (key == "default_config") {
            // A configuration is named by a bare name, as linux-amd64-gcc,
            // whose parts may be joined by "." (DSL-005).
            auto dotted = [](auto& self, const Expr& e) -> std::string {
                if (e.kind == Expr::Kind::name && e.parts.empty()) return e.text;
                if (e.kind != Expr::Kind::member) return {};
                std::string base = self(self, *e.args[0]);
                return base.empty() ? base : base + "." + e.text;
            };
            std::string name = dotted(dotted, *s.value);
            if (name.empty()) fail(s.value->pos, "default_config is the name of a configuration, as default_config = linux-amd64-gcc");
            out.default_config = std::move(name);
        } else if (key == "host_toolchain") {
            // The name of a toolchain, checked once the workspace's
            // toolchains are known (DSL-011, DSL-023).
            Value v = eval(*s.value, ValueType::Of(ValueType::Kind::string));
            if (!v.IsPlainString() || v.Plain().empty()) {
                fail(s.value->pos, "host_toolchain is the name of a C/C++ toolchain, as host_toolchain = \"gcc\"");
            }
            out.host_toolchain = v.Plain();
            out.host_toolchain_pos = s.value->pos;
        } else if (key == "exclude") {
            for (const auto& v : eval(*s.value, ValueType::ListOf(path)).items) out.exclude.push_back(v.text);
        } else if (key == "include") {
            include(out, s);
        } else if (key == "rules") {
            rules(out, s);
        } else if (key == "ca") {
            out.ca = eval(*s.value, path).text;
        } else if (key == "audit") {
            // Whether the workspace's builds audit (DSL-011 rule 12,
            // SANDBOX-011): true or false, as written.
            if (s.value->kind != Expr::Kind::boolean) {
                fail(s.value->pos, std::format("audit = {}: audit is true or false, as audit = true", FormatExpr(*s.value)));
            }
            out.audit = s.value->text == "true";
        } else {
            fail(s.pos, std::format("unknown setting \"{}\"; the workspace block holds default_config, host_toolchain, audit, exclude, include, rules, "
                                    "ca, cache, scheduler, nix and email",
                                    key));
        }
    }

    // rules = "<dir>" or rules = ["<dir>", ...] (DSL-011): directories
    // relative to the workspace root, each with the position of its entry,
    // for errors. A directory listed twice, in whatever spelling, is an
    // error naming it and the lines of both entries.
    void rules(WorkspaceSettings& out, const Stmt& s) const {
        std::vector<const Expr*> items;
        if (s.value->kind == Expr::Kind::list) {
            for (const auto& item : s.value->args) items.push_back(item.get());
        } else {
            items.push_back(s.value.get());
        }
        out.rules.clear();
        for (const Expr* item : items) {
            Value v = eval(*item, ValueType::Of(ValueType::Kind::path));
            Value written = eval(*item, ValueType::Of(ValueType::Kind::string));
            RulesEntry e{v.text, written.IsPlainString() ? written.Plain() : v.text, item->pos};
            for (const auto& other : out.rules) {
                if (other.dir != e.dir) continue;
                // Named as in its own workspace (DSL-022).
                std::string name = ResolvePath("", e.written).value_or(e.dir);
                fail(item->pos, std::format("the rules directory \"{}\" is listed twice, on lines {} and {}", name.empty() ? "." : name,
                                            other.pos.line, item->pos.line));
            }
            out.rules.push_back(std::move(e));
        }
    }

    // include = ["<dir>", ...] (DSL-022): directories relative to the
    // workspace root, each with the position of its entry, for errors; or
    // remote includes { url = "...", sha256 = "..." } (DSL-024); or
    // { dir = "..." }, each object with an optional namespace and tasks
    // (DSL-030).
    void include(WorkspaceSettings& out, const Stmt& s) const {
        if (s.value->kind != Expr::Kind::list) fail(s.value->pos, "include is a list of directories, as include = [\"third_party/lib\"]");
        for (const auto& item : s.value->args) {
            if (item->kind == Expr::Kind::map) {
                out.include.push_back(object(*item));
                continue;
            }
            Value v = eval(*item, ValueType::Of(ValueType::Kind::string));
            if (!v.IsPlainString()) fail(item->pos, "an include entry can't contain placeholders");
            IncludeEntry e;
            e.dir = v.Plain();
            e.pos = item->pos;
            out.include.push_back(std::move(e));
        }
    }

    // An include entry's object (DSL-030): { dir = "<dir>" } or the remote
    // include's { url = ..., sha256 = ... } (DSL-024), each with the
    // optional namespace and tasks. Both dir and url, neither, or any other
    // field is an error naming the entry's line.
    IncludeEntry object(const Expr& m) const {
        const Entry* dir = nullptr;
        const Entry* url = nullptr;
        const Entry* ns = nullptr;
        const Entry* tasks = nullptr;
        for (const auto& en : m.entries) {
            const Entry** slot = en.key == "dir" ? &dir : en.key == "url" ? &url : en.key == "namespace" ? &ns : en.key == "tasks" ? &tasks : nullptr;
            if (en.key == "sha256") continue;  // the remote include's (DSL-024)
            if (!slot) {
                fail(en.pos, std::format("unknown key \"{}\" in an include entry; it holds dir, or url and sha256, and optionally namespace and "
                                         "tasks",
                                         en.key));
            }
            if (*slot) fail(en.pos, std::format("an include entry has {} only once", en.key));
            *slot = &en;
        }
        if (dir && url) fail(m.pos, "an include entry has dir or url, not both: { dir = \"<dir>\" } or { url = \"https://...\", sha256 = \"...\" }");
        const bool sha = std::any_of(m.entries.begin(), m.entries.end(), [](const Entry& en) { return en.key == "sha256"; });
        if (!dir && !url && !sha) {
            fail(m.pos, "an include entry needs dir, a directory, or url and sha256, a remote include: { dir = \"<dir>\" } or "
                        "{ url = \"https://...\", sha256 = \"...\" }");
        }
        auto text = [&](const Entry& en, const char* what) {
            Value v = eval(*en.value, ValueType::Of(ValueType::Kind::string));
            if (!v.IsPlainString()) fail(en.value->pos, std::format("the {} of an include entry can't contain placeholders", what));
            return v.Plain();
        };
        IncludeEntry e;
        if (dir) {
            for (const auto& en : m.entries) {
                if (en.key == "sha256") fail(en.pos, "unknown key \"sha256\" in an include entry with dir; sha256 goes with url, in a remote include");
            }
            e.dir = text(*dir, "dir");
            e.pos = m.pos;
        } else {
            e = remote(m);
        }
        if (ns) {
            e.namespace_ = text(*ns, "namespace");
            e.namespace_pos = ns->value->pos;
            e.has_namespace = true;
        }
        if (tasks) {
            e.tasks.emplace();
            for (const auto& v : eval(*tasks->value, ValueType::ListOf(ValueType::Of(ValueType::Kind::string))).items) {
                if (!v.IsPlainString()) fail(tasks->value->pos, "the tasks of an include entry can't contain placeholders");
                e.tasks->push_back(v.Plain());
            }
        }
        return e;
    }

    // { url = "https://.../<file>.tar.gz", sha256 = "<64 hex>" } (DSL-024):
    // both required; url an absolute https:// URL of a tar or zip archive
    // with one of DOWNLOAD-001's archive extensions, sha256 64 lower-case
    // hexadecimal characters.
    IncludeEntry remote(const Expr& m) const {
        IncludeEntry e;
        e.pos = m.pos;
        const Entry* url = nullptr;
        const Entry* sha = nullptr;
        for (const auto& en : m.entries) {
            if (en.key == "namespace" || en.key == "tasks") continue;  // DSL-030
            const Entry** slot = en.key == "url" ? &url : en.key == "sha256" ? &sha : nullptr;
            if (!slot) fail(en.pos, std::format("unknown key \"{}\" in a remote include; it holds url and sha256", en.key));
            if (*slot) fail(en.pos, std::format("a remote include has {} only once", en.key));
            *slot = &en;
        }
        if (!url) fail(m.pos, "a remote include needs url, the https:// URL of its archive, as { url = \"https://...\", sha256 = \"...\" }");
        if (!sha) fail(m.pos, "a remote include needs sha256, the SHA-256 of its archive as 64 lower-case hexadecimal characters");
        auto text = [&](const Entry& en) {
            Value v = eval(*en.value, ValueType::Of(ValueType::Kind::string));
            if (!v.IsPlainString()) fail(en.value->pos, std::format("the {} of a remote include can't contain placeholders", en.key));
            return v.Plain();
        };
        e.url = text(*url);
        e.sha256 = text(*sha);
        const std::string scheme = "https://";
        std::string host;
        if (e.url.starts_with(scheme)) {
            auto end = e.url.find_first_of("/?#", scheme.size());
            host = e.url.substr(scheme.size(), end == std::string::npos ? std::string::npos : end - scheme.size());
        }
        if (host.empty() || host.find_first_of(" \t\\") != std::string::npos) {
            fail(url->value->pos, std::format("the url \"{}\" of a remote include isn't an absolute https:// URL", e.url));
        }
        std::string file = RemoteIncludeFilename(e.url);
        static const std::vector<std::string> extensions = {".tar",     ".tar.gz", ".tgz",  ".tar.xz", ".txz",     ".tar.bz2",
                                                            ".tbz2",    ".tbz",    ".tar.zst", ".tzst", ".tar.lz4", ".zip"};
        bool archive = false;
        for (const auto& ext : extensions) archive = archive || (file.size() > ext.size() && file.ends_with(ext));
        if (!archive) {
            std::string list;
            for (std::size_t k = 0; k < extensions.size(); ++k) list += (k == 0 ? "" : k + 1 == extensions.size() ? " or " : ", ") + extensions[k];
            fail(url->value->pos, std::format("the url \"{}\" of a remote include doesn't name a {} archive", e.url, list));
        }
        if (e.sha256.size() != 64 || e.sha256.find_first_not_of("0123456789abcdef") != std::string::npos) {
            fail(sha->value->pos, std::format("the sha256 \"{}\" of a remote include isn't 64 lower-case hexadecimal characters", e.sha256));
        }
        return e;
    }

    // nix { shell = "<file>" } (DSL-011, DIST-005): a file relative to the
    // workspace root, inside it; an error names the setting and where it is.
    std::string nixShell(const Stmt& block) const {
        const Stmt* shell = nullptr;
        for (const auto& s : block.body->stmts) {
            if (s.kind == Stmt::Kind::assign && s.target.size() == 1 && s.target[0] == "shell" && s.op == "=" && !shell) {
                shell = &s;
            } else {
                fail(s.pos, "the nix block holds only shell = \"<file>\", the Nix shell of the build relative to the workspace root");
            }
        }
        if (!shell) fail(block.pos, "the setting nix.shell is missing: the nix block names the build's Nix shell, as nix { shell = \"shell.nix\" }");
        Value v = eval(*shell->value, ValueType::Of(ValueType::Kind::string));
        if (!v.IsPlainString()) fail(shell->value->pos, "the setting nix.shell can't contain placeholders");
        std::string rel = v.Plain();
        if (rel.empty()) fail(shell->value->pos, "the setting nix.shell is empty; it names a file relative to the workspace root");
        bool absolute = rel.starts_with("/") || rel.starts_with("\\") || (rel.size() >= 2 && rel[1] == ':');
        if (absolute) fail(shell->value->pos, std::format("the setting nix.shell \"{}\" is an absolute path; it names a file relative to the workspace root", rel));
        // Inside this jolt.workspace's own workspace, and relative to the
        // including workspace's root for an included one (DSL-022).
        if (!ResolvePath("", rel)) fail(shell->value->pos, std::format("the setting nix.shell \"{}\" points outside the workspace root", rel));
        auto slash = f_.path.rfind('/');
        auto p = ResolvePath(slash == std::string::npos ? std::string() : f_.path.substr(0, slash), rel);
        if (!p || p->empty()) fail(shell->value->pos, std::format("the setting nix.shell \"{}\" names no file inside the workspace root", rel));
        return *p;
    }

    std::string urlOf(const Stmt& block) const {
        const auto& stmts = block.body->stmts;
        if (stmts.size() != 1 || stmts[0].kind != Stmt::Kind::assign || stmts[0].target.size() != 1 ||
            stmts[0].target[0] != "url") {
            fail(block.pos, std::format("{} holds only url = \"https://...\"", block.keyword));
        }
        Value v = eval(*stmts[0].value, ValueType::Of(ValueType::Kind::string));
        if (!v.IsPlainString()) fail(stmts[0].value->pos, "the url can't contain placeholders");
        std::string url = v.Plain();
        if (!url.starts_with("https://")) {
            fail(stmts[0].value->pos, std::format("the {} url \"{}\" must use https", block.keyword, url));
        }
        return url;
    }
};

}  // namespace

std::optional<Error> CheckNamespace(const std::string& file, const IncludeEntry& e) {
    if (!e.has_namespace) return std::nullopt;
    auto bad = BadNamePart(e.namespace_);
    if (!bad) return std::nullopt;
    std::string how = bad->empty() ? std::string("has an empty part") : std::format("breaks the naming rule in its part \"{}\"", *bad);
    return Error{file, e.namespace_pos,
                 std::format("the namespace \"{}\" {}: a namespace is parts joined by \".\", each starting with a letter or _ and holding only "
                             "letters, digits and _",
                             e.namespace_, how)};
}

std::string RemoteIncludeFilename(const std::string& url) {
    std::string path = url.substr(0, url.find_first_of("?#"));
    auto scheme = path.find("://");
    std::size_t start = scheme == std::string::npos ? 0 : scheme + 3;
    if (path.find('/', start) == std::string::npos) return {};
    return path.substr(path.rfind('/') + 1);
}

std::variant<WorkspaceSettings, Error> LoadWorkspaceSettings(const File& f) {
    try {
        return Loader(f).Load();
    } catch (const Fail& e) {
        return e.err;
    }
}

}  // namespace jolt::dsl
