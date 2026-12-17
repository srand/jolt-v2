#include "download/git.hpp"
#include "files/paths.hpp"

#include "ident/run.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <set>
#include <system_error>

#include <gopp/chan.hpp>
#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

namespace jolt::git {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;
using cxx::FieldDecl;
using dsl::ValueType;

namespace {

// An error's text as std::error_code's message gives it for a system
// call's errno ("Permission denied"), or as the error gives it.
std::string errorText(const gopp::error& err) {
    if (const auto* n = gopp::errors::As<gopp::syscall::Errno>(err)) return std::generic_category().message(n->Code);
    return err.Error().str();
}

FieldDecl field(std::string name, ValueType type, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    return d;
}

ValueType str() { return ValueType::Of(ValueType::Kind::string); }

const std::vector<FieldDecl> fields = {
    field("url", str(), true),
    field("rev", str(), true),
    field("submodules", ValueType::Of(ValueType::Kind::boolean)),
    field("depth", ValueType::Of(ValueType::Kind::integer)),
    field("reference", str()),
    field("lfs", ValueType::Of(ValueType::Kind::boolean)),
    field("sparse", ValueType::ListOf(str())),
};

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool isCommitId(const std::string& s) {
    return (s.size() == 40 || s.size() == 64) && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// The parts of a path split at "/".
std::vector<std::string> parts(const std::string& p) {
    std::vector<std::string> out;
    std::size_t k = 0;
    for (;;) {
        std::size_t slash = p.find('/', k);
        out.push_back(p.substr(k, slash == std::string::npos ? std::string::npos : slash - k));
        if (slash == std::string::npos) break;
        k = slash + 1;
    }
    return out;
}

// A sparse entry as a relative directory without "." parts or a trailing
// "/": "./src/" is "src", "." is "".
std::string normalized(const std::string& entry) {
    std::string out;
    for (const auto& part : parts(entry)) {
        if (part.empty() || part == ".") continue;
        out += (out.empty() ? "" : "/") + part;
    }
    return out;
}

std::string trimmed(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    std::size_t k = 0;
    while (k < s.size() && std::isspace(static_cast<unsigned char>(s[k]))) ++k;
    return s.substr(k);
}

// A word for sh, in single quotes.
std::string shellQuoted(const std::string& s) {
    std::string out = "'";
    for (char c : s) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

// Runs git commands with the checkout's configuration and environment.
class Git {
public:
    // ctx, if not null, stops it (Options::ctx).
    Git(const Programs& p, std::vector<std::pair<std::string, std::string>> env, bool lfs, gopp::ptr<gopp::context::Context> ctx)
        : p_(p), env_(std::move(env)), cfg_(ConfigArgs(p, lfs)), ctx_(std::move(ctx)) {}

    // Its standard output, or what it printed to stderr when it failed.
    struct Result {
        std::optional<std::string> error;
        std::string out;
    };
    Result Run(const std::string& dir, const std::vector<std::string>& args) const {
        std::vector<std::string> argv = {p_.git};
        argv.insert(argv.end(), cfg_.begin(), cfg_.end());
        argv.insert(argv.end(), args.begin(), args.end());
        if (ctx_ && ctx_->Err()) return Result{"stopped", {}};
        ident::OutputOptions o;
        o.dir = dir;
        o.ctx = ctx_;
        o.own_group = true;
        o.env = env_;
        o.only_env = true;
        o.with_stderr = false;
        std::string err, failedOut;
        int status = 0;
        o.stderr_text = &err;
        o.failed_output = &failedOut;
        o.wait_status = &status;
        auto out = ident::Output(argv, o);
        if (out) return Result{std::nullopt, std::move(*out)};
        if (status == -1) return Result{std::format("can't run {}", p_.git), {}};
        std::string msg = trimmed(err);
        if (msg.empty()) msg = trimmed(failedOut);
        const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
        if (msg.empty()) msg = std::format("git {} exited with status {}", args.empty() ? std::string() : args.front(), ws.Exited() ? ws.ExitStatus() : -1);
        return Result{msg, {}};
    }

private:
    const Programs& p_;
    std::vector<std::pair<std::string, std::string>> env_;
    std::vector<std::string> cfg_;
    gopp::ptr<gopp::context::Context> ctx_;
};

}  // namespace

const std::vector<FieldDecl>& Fields() { return fields; }

std::optional<std::string> UrlProblem(const std::string& url) {
    std::string l = lower(url);
    if (!l.starts_with("https://")) return "isn't an absolute https:// URL";
    std::string rest = url.substr(8);
    std::string authority = rest.substr(0, rest.find_first_of("/?#"));
    if (authority.find('@') != std::string::npos) return "holds a user name or password, which jobs can't receive";
    std::string host = authority.starts_with("[") ? authority.substr(0, authority.find(']') + 1) : authority.substr(0, authority.rfind(':'));
    if (host.empty() || host == "[]") return "names no host";
    for (char c : url) {
        if (static_cast<unsigned char>(c) < 0x21 || c == 0x7f) return "holds a space or control character";
    }
    return std::nullopt;
}

std::string Redacted(const std::string& url) {
    std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) return url;  // a path, or scp-like user@host:path
    std::size_t start = scheme + 3;
    std::size_t end = url.find_first_of("/?#", start);
    std::size_t at = url.substr(0, end).rfind('@');
    if (at == std::string::npos || at < start) return url;
    return url.substr(0, start) + "***" + url.substr(at);
}

std::variant<Job, FieldError> Check(const cxx::FieldValues& f, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& field) { return names ? names(field) : field; };
    auto get = [&](const char* name) {
        auto it = f.find(name);
        return it == f.end() ? std::string() : it->second.Plain();
    };
    auto in = [&](std::string what) { return std::format("the task \"{}\": {}", task, what); };
    Job j;
    j.url = get("url");
    j.rev = get("rev");
    j.reference = get("reference");
    if (auto it = f.find("submodules"); it != f.end()) j.submodules = it->second.b;
    if (auto it = f.find("depth"); it != f.end()) j.depth = it->second.i;
    if (auto it = f.find("lfs"); it != f.end()) j.lfs = it->second.b;
    if (auto it = f.find("sparse"); it != f.end()) {
        for (const auto& v : it->second.items) j.sparse.push_back(v.Plain());
    }
    if (auto e = UrlProblem(j.url)) return FieldError{"url", in(std::format("{} \"{}\" {}", n("url"), Redacted(j.url), *e))};
    if (!isCommitId(j.rev)) {
        return FieldError{"rev", in(std::format("{} \"{}\" isn't a full commit id: 40 or 64 lower-case hexadecimal characters, not a branch, a tag "
                                                "or an abbreviated id",
                                                n("rev"), j.rev))};
    }
    if (j.depth < 0) return FieldError{"depth", in(std::format("{} can't be negative ({}); 0 fetches all of the history", n("depth"), j.depth))};
    for (const auto& s : j.sparse) {
        std::string why;
        if (s.empty()) why = "is empty";
        else if (s.starts_with("/") || s.starts_with("\\") || (s.size() > 1 && s[1] == ':')) why = "is absolute";
        else if (std::ranges::any_of(parts(s), [](const std::string& p) { return p == ".."; })) why = "has a .. part";
        if (!why.empty()) return FieldError{"sparse", in(std::format("the entry \"{}\" of {} {}: it names a directory of the repository", s, n("sparse"), why))};
    }
    return j;
}

std::vector<std::string> Outputs(const Job&) { return {"tree/"}; }

std::vector<std::vector<std::string>> Influences(const Job& j) {
    std::vector<std::vector<std::string>> out = {
        {"url", j.url},
        {"rev", j.rev},
        {"submodules", j.submodules ? "true" : "false"},
        {"lfs", j.lfs ? "true" : "false"},
    };
    std::vector<std::string> sparse = {"sparse"};
    sparse.insert(sparse.end(), j.sparse.begin(), j.sparse.end());
    out.push_back(std::move(sparse));
    return out;
}

std::variant<std::string, std::string> SubmoduleUrl(const std::string& base, const std::string& url) {
    if (!url.starts_with("./") && !url.starts_with("../")) return std::variant<std::string, std::string>(std::in_place_index<0>, url);
    // As git resolves it: each ../ drops the last part of the base URL's
    // path, ./ drops nothing.
    std::string b = base;
    while (b.ends_with("/")) b.pop_back();
    std::size_t pathStart = b.find('/', b.find("://") == std::string::npos ? 0 : b.find("://") + 3);
    std::string rel = url;
    for (;;) {
        if (rel.starts_with("./")) {
            rel = rel.substr(2);
        } else if (rel.starts_with("../")) {
            rel = rel.substr(3);
            std::size_t slash = b.rfind('/');
            if (pathStart == std::string::npos || slash == std::string::npos || slash < pathStart) {
                return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("the relative URL \"{}\" climbs above the host of \"{}\"", url, base));
            }
            b.resize(slash);
        } else {
            break;
        }
    }
    return std::variant<std::string, std::string>(std::in_place_index<0>, b + "/" + rel);
}

std::optional<std::string> SubmodulePathProblem(const std::string& path) {
    if (path.empty()) return "is empty";
    if (path.starts_with("/") || path.find('\\') != std::string::npos) return "is absolute or holds a backslash";
    for (const auto& p : parts(path)) {
        if (p.empty() || p == "." || p == "..") return "has an empty, . or .. part";
        if (lower(p) == ".git") return "has a .git part";
    }
    return std::nullopt;
}

std::string SparsePattern(const std::string& entry) {
    std::string n = normalized(entry);
    if (n.empty()) return "/*";
    std::string out = "/";
    for (char c : n) {
        if (c == '\\' || c == '*' || c == '?' || c == '[' || c == '!' || c == '#' || c == ' ') out += '\\';
        out += c;
    }
    return out + "/";
}

std::vector<std::pair<std::string, std::string>> Environment(const Programs& p, const std::string& home, const std::string& tmp, const std::vector<std::string>& inherited,
                                                             const Options& o) {
    // The proxies an http job also uses (DOWNLOAD-001) and where TLS finds
    // its trusted certificates; nothing else of this process's environment,
    // such as GIT_* variables or credentials.
    static const std::set<std::string> kept = {"http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY", "no_proxy",          "NO_PROXY",
                                               "all_proxy",  "ALL_PROXY",   "SSL_CERT_FILE", "SSL_CERT_DIR", "NIX_SSL_CERT_FILE", "CURL_CA_BUNDLE"};
    std::vector<std::pair<std::string, std::string>> env = {
        {"PATH", p.path},
        {"HOME", home},
        {"XDG_CONFIG_HOME", filepath::Join(home, ".config").str()},
        {"TMPDIR", tmp},
        {"LANG", "C"},
        {"LC_ALL", "C"},
        {"GIT_CONFIG_NOSYSTEM", "1"},
        {"GIT_CONFIG_SYSTEM", "/dev/null"},
        {"GIT_CONFIG_GLOBAL", "/dev/null"},
        {"GIT_TERMINAL_PROMPT", "0"},
        {"GIT_ASKPASS", ""},
        {"GCM_INTERACTIVE", "never"},
    };
    for (const auto& kv : inherited) {
        auto eq = kv.find('=');
        if (eq == std::string::npos || !kept.contains(kv.substr(0, eq))) continue;
        env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    for (const auto& [k, v] : o.env) {
        std::erase_if(env, [&](const auto& e) { return e.first == k; });
        env.emplace_back(k, v);
    }
    return env;
}

std::vector<std::string> ConfigArgs(const Programs& p, bool lfs) {
    std::vector<std::string> out;
    for (const char* c : {"core.hooksPath=/dev/null", "credential.helper=", "core.askPass=", "core.autocrlf=false", "core.symlinks=true",
                          "core.fsmonitor=false", "protocol.allow=never", "protocol.https.allow=always", "transfer.credentialsInUrl=die",
                          "advice.detachedHead=false", "init.defaultBranch=jolt", "gc.auto=0", "maintenance.auto=false", "fetch.recurseSubmodules=false",
                          "submodule.recurse=false"}) {
        out.push_back("-c");
        out.push_back(c);
    }
    if (lfs && p.lfs) {
        std::string exe = shellQuoted(*p.lfs);
        for (const std::string& c : {"filter.lfs.process=" + exe + " filter-process", "filter.lfs.smudge=" + exe + " smudge -- %f",
                                     "filter.lfs.clean=" + exe + " clean -- %f", std::string("filter.lfs.required=true")}) {
            out.push_back("-c");
            out.push_back(c);
        }
    }
    return out;
}

namespace {

// The bytes of the files below dir/.git/objects and dir/.git/lfs: what git
// and git-lfs received so far.
std::int64_t receivedBytes(const std::string& dir) {
    std::int64_t n = 0;
    for (const char* sub : {"objects", "lfs"}) {
        (void)filepath::WalkDir(filepath::Join(dir, ".git", sub).str(),
                                [&](std::string_view, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
                                    if (err || d->IsDir() || !d->Type().IsRegular()) return nullptr;
                                    auto [fi, ierr] = d->Info();
                                    if (!ierr) n += static_cast<std::int64_t>(fi->Size());
                                    return nullptr;
                                });
    }
    return n;
}

// Runs f, telling progress, if not null, the bytes git receives into dir
// meanwhile, every 200 ms: git reports no progress of its own when its
// output isn't a terminal (ENGINE-006 rule 26).
template <typename F>
auto watched(const std::string& dir, download::Progress* progress, F&& f) {
    if (!progress) return f();
    auto stop = gopp::make_chan<bool>();
    gopp::sync::WaitGroup wg;
    std::int64_t told = receivedBytes(dir);
    auto tell = [&] {
        std::int64_t n = receivedBytes(dir);
        if (n > told) progress->Add(n - told);
        told = std::max(told, n);
    };
    wg.Add(1);
    gopp::go([&] {
        for (bool done = false; !done;) {
            gopp::select(gopp::recv(stop, [&](bool) { done = true; }),
                         gopp::recv(gopp::time::After(gopp::time::Millisecond * 200), [&](gopp::time::Time) { tell(); }));
        }
        wg.Done();
    });
    auto r = f();
    stop.close();
    wg.Wait();
    tell();
    return r;
}

// A repository fetched and checked out at rev in dir, with its submodules.
struct Checkouter {
    const Job& job;
    const Git& git;
    download::Progress* progress = nullptr;

    // label: the submodule's path from the top, or "" for the repository itself.
    std::optional<std::string> repo(const std::string& dir, const std::string& url, const std::string& rev, const std::string& label, bool top) {
        auto where = [&] { return label.empty() ? std::format("{} at {}", url, rev) : std::format("the submodule \"{}\" ({} at {})", label, url, rev); };
        if (auto err = gos::MkdirAll(dir, 0777)) return std::format("{}: can't create {}: {}", where(), dir, errorText(err));
        std::vector<std::string> init = {"init", "-q", "--template="};
        if (rev.size() == 64) init.push_back("--object-format=sha256");
        init.push_back(dir);
        if (auto e = git.Run(filepath::Dir(dir).str(), init).error) return std::format("{}: git init failed: {}", where(), *e);
        if (auto e = git.Run(dir, {"remote", "add", "origin", url}).error) return std::format("{}: git remote failed: {}", where(), *e);
        // Objects borrowed from the reference repository, if it is one
        // (git's --reference-if-able); the tree is copied out, so nothing
        // keeps depending on it.
        if (top && !job.reference.empty()) {
            for (const std::string& objects : {filepath::Join(job.reference, ".git", "objects").str(), filepath::Join(job.reference, "objects").str()}) {
                if (auto [fi, err] = gos::Stat(objects); err || !fi->IsDir()) continue;
                const std::string info = filepath::Join(dir, ".git", "objects", "info").str();
                (void)gos::MkdirAll(info, 0777);
                auto [abs, aerr] = filepath::Abs(objects);
                (void)gos::WriteFile(filepath::Join(info, "alternates"), (aerr ? std::string() : abs.str()) + "\n", 0666);
                break;
            }
        }
        std::vector<std::string> fetch = {"fetch", "-q", "--no-tags", "--no-recurse-submodules"};
        if (job.depth > 0) fetch.push_back(std::format("--depth={}", job.depth));
        fetch.push_back("origin");
        fetch.push_back(rev);
        if (auto e = watched(dir, progress, [&] { return git.Run(dir, fetch).error; })) return std::format("{}: the fetch failed: {}", where(), *e);
        if (top && !job.sparse.empty()) {
            std::string patterns;
            for (const auto& s : job.sparse) patterns += SparsePattern(s) + "\n";
            (void)gos::MkdirAll(filepath::Join(dir, ".git", "info"), 0777);
            (void)gos::WriteFile(filepath::Join(dir, ".git", "info", "sparse-checkout"), patterns, 0666);
            for (const auto& [k, v] : {std::pair{"core.sparseCheckout", "true"}, std::pair{"core.sparseCheckoutCone", "false"}}) {
                if (auto e = git.Run(dir, {"config", k, v}).error) return std::format("{}: git config failed: {}", where(), *e);
            }
        }
        // With LFS, git-lfs downloads the LFS objects as it checks out.
        auto checkout = [&] { return git.Run(dir, {"checkout", "-q", "--detach", rev}).error; };
        if (auto e = job.lfs ? watched(dir, progress, checkout) : checkout()) return std::format("{}: the checkout failed: {}", where(), *e);
        auto head = git.Run(dir, {"rev-parse", "--verify", "HEAD"});
        if (head.error) return std::format("{}: git rev-parse failed: {}", where(), *head.error);
        if (std::string h = trimmed(head.out); h != rev) return std::format("{}: the checked-out commit is {}, not {}", where(), h, rev);
        if (job.submodules) return submodules(dir, url, rev, label, top);
        return std::nullopt;
    }

    std::optional<std::string> submodules(const std::string& dir, const std::string& url, const std::string& rev, const std::string& label, bool top) {
        auto where = [&] { return label.empty() ? std::format("{} at {}", url, rev) : std::format("the submodule \"{}\" ({} at {})", label, url, rev); };
        // The submodules rev's tree records: its gitlinks, and their commits.
        auto tree = git.Run(dir, {"ls-tree", "-r", "-z", "--full-tree", "HEAD"});
        if (tree.error) return std::format("{}: git ls-tree failed: {}", where(), *tree.error);
        std::vector<std::pair<std::string, std::string>> links;  // path, commit
        const std::string& t = tree.out;
        for (std::size_t k = 0; k < t.size();) {
            std::size_t end = t.find('\0', k);
            std::string entry = t.substr(k, end == std::string::npos ? std::string::npos : end - k);
            k = end == std::string::npos ? t.size() : end + 1;
            auto tab = entry.find('\t');
            if (tab == std::string::npos || !entry.starts_with("160000 commit ")) continue;
            std::string path = entry.substr(tab + 1);
            std::string commit = entry.substr(14, tab - 14);
            if (top && !job.sparse.empty()) {
                bool in = std::ranges::any_of(job.sparse, [&](const std::string& s) {
                    std::string n = normalized(s);
                    return n.empty() || path == n || path.starts_with(n + "/");
                });
                if (!in) continue;
            }
            links.emplace_back(path, commit);
        }
        if (links.empty()) return std::nullopt;
        // Their URLs, from the .gitmodules of rev.
        std::map<std::string, std::string> pathOf, urlOf;  // by name
        auto cfg = git.Run(dir, {"config", "-z", "--blob", "HEAD:.gitmodules", "--list"});
        if (!cfg.error) {
            const std::string* text = &cfg.out;
            for (std::size_t k = 0; k < text->size();) {
                std::size_t end = text->find('\0', k);
                std::string kv = text->substr(k, end == std::string::npos ? std::string::npos : end - k);
                k = end == std::string::npos ? text->size() : end + 1;
                auto nl = kv.find('\n');
                if (nl == std::string::npos) continue;
                std::string key = kv.substr(0, nl), value = kv.substr(nl + 1);
                if (!key.starts_with("submodule.")) continue;
                auto dot = key.rfind('.');
                std::string name = key.substr(10, dot - 10), var = key.substr(dot + 1);
                if (var == "path") pathOf[name] = value;
                if (var == "url") urlOf[name] = value;
            }
        }
        for (const auto& [path, commit] : links) {
            std::string sub = label.empty() ? path : label + "/" + path;
            if (auto e = SubmodulePathProblem(path)) return std::format("{}: the submodule \"{}\" can't be checked out: its path {}", where(), sub, *e);
            std::optional<std::string> given;
            for (const auto& [name, p] : pathOf) {
                if (p == path && urlOf.contains(name)) given = urlOf.at(name);
            }
            if (!given) return std::format("{}: the submodule \"{}\" has no URL in .gitmodules", where(), sub);
            auto resolved = SubmoduleUrl(url, *given);
            if (auto* e = std::get_if<1>(&resolved)) return std::format("{}: the submodule \"{}\": {}", where(), sub, *e);
            const std::string& subUrl = std::get<0>(resolved);
            if (auto e = UrlProblem(subUrl)) return std::format("{}: the submodule \"{}\" has the URL \"{}\", which {}", where(), sub, Redacted(*given), *e);
            // Checked out where git left its empty directory, never through
            // a symbolic link.
            std::string at = dir;
            for (const auto& part : parts(path)) {
                at = filepath::Join(at, part).str();
                if (auto [fi, err] = gos::Lstat(at); err || !fi->IsDir()) {
                    return std::format("{}: the submodule \"{}\" can't be checked out: \"{}\" isn't a directory of the checkout", where(), sub,
                                       filepath::Rel(dir, at).first.str());
                }
            }
            if (auto [entries, err] = gos::ReadDir(at); err || !entries.empty()) return std::format("{}: the submodule \"{}\" can't be checked out: its directory isn't empty", where(), sub);
            if (auto e = repo(at, subUrl, commit, sub, false)) return e;
        }
        return std::nullopt;
    }
};

}  // namespace

std::optional<std::string> Checkout(const Job& j, const Programs& p, const std::string& tmp, const std::string& tree, const Options& o) {
    std::vector<std::string> env;
    for (const auto& e : gos::Environ()) env.emplace_back(e.str());
    const std::string home = filepath::Join(tmp, "home").str(), work = filepath::Join(tmp, "tmp").str(), repo = filepath::Join(tmp, "repo").str();
    // As before, the last one's error is the one that counts.
    gopp::error err;
    for (const auto& d : {home, work}) err = gos::MkdirAll(d, 0777);
    if (err) return std::format("can't create {}: {}", tmp, errorText(err));
    if (j.lfs && !p.lfs) return "git-lfs isn't available";
    Git git(p, Environment(p, home, work, env, o), j.lfs, o.ctx);
    Checkouter c{j, git, o.progress.get()};
    if (auto e = c.repo(repo, j.url, j.rev, "", true)) return e;
    // Without .git directories or files, at any depth.
    std::vector<std::string> dotGit;
    bool root = true;
    err = filepath::WalkDir(repo, [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error werr) -> gopp::error {
        if (werr) return werr;
        if (root) {
            root = false;
            return nullptr;
        }
        if (d->Name() != ".git") return nullptr;
        if (j.keep_git && d->IsDir() && filepath::Dir(path) == filepath::Clean(repo)) return filepath::SkipDir;
        dotGit.emplace_back(path);
        return d->IsDir() ? filepath::SkipDir : nullptr;
    });
    if (err) return std::format("can't read the checkout: {}", errorText(err));
    for (const auto& d : dotGit) {
        if (auto rerr = gos::RemoveAll(d)) return std::format("can't remove {}: {}", d, errorText(rerr));
    }
    (void)gos::MkdirAll(filepath::Dir(tree), 0777);
    if (auto rerr = gos::Rename(repo, tree)) return std::format("can't keep the checkout: {}", errorText(rerr));
    return std::nullopt;
}

}  // namespace jolt::git
