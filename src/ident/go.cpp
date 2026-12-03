#include "ident/go.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <optional>
#include <set>
#include <format>
#include <system_error>

namespace jolt::ident {

namespace os = gopp::os;
namespace filepath = gopp::filepath;

namespace {

// strerror's message for a system call's error, as std::error_code gave it.
std::string message(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<gopp::syscall::Errno>(err)) return std::generic_category().message(e->Code);
    return std::string(err->Error().view());
}

// Absolute, with every link resolved (std::filesystem::canonical).
std::pair<std::string, gopp::error> canonical(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return {{}, err};
    auto [real, rerr] = filepath::EvalSymlinks(abs);
    return {real.str(), rerr};
}

// As canonical, for the part of p that exists, with the rest joined to it
// (std::filesystem::weakly_canonical).
std::string weaklyCanonical(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return p;
    std::string head = abs.str(), tail;
    for (;;) {
        if (auto [real, rerr] = filepath::EvalSymlinks(head); !rerr) return tail.empty() ? real.str() : filepath::Join(real, tail).str();
        std::string parent = filepath::Dir(head).str();
        if (parent == head) return abs.str();
        tail = tail.empty() ? filepath::Base(head).str() : filepath::Join(filepath::Base(head), tail).str();
        head = std::move(parent);
    }
}

// Whether the relative path rel climbs out of where it is relative to.
bool climbs(std::string_view rel) { return rel == ".." || rel.starts_with("../"); }

// Paths in std::filesystem::path's order: element by element.
struct PathLess {
    bool operator()(std::string_view a, std::string_view b) const {
        for (;;) {
            if (a.empty() || b.empty()) return a.empty() && !b.empty();
            const std::size_t i = a.find('/'), j = b.find('/');
            const std::string_view x = a.substr(0, i), y = b.substr(0, j);
            if (x != y) return x < y;
            a = i == std::string_view::npos ? std::string_view() : a.substr(i + 1);
            b = j == std::string_view::npos ? std::string_view() : b.substr(j + 1);
            if (a.empty() != b.empty()) return a.empty();
        }
    }
};

}  // namespace

std::string GoVersion(const std::string& goversion) {
    std::string v = goversion.substr(0, goversion.find_first_of(" \t\r\n"));
    if (v.starts_with("go")) v = v.substr(2);
    return v;
}

std::variant<GoEnv, std::string> QueryGo(const std::string& exe, const EnvOverlay& env) {
    OutputOptions o;
    o.env = env;
    o.with_stderr = true;
    // go env reads no other variables of its own that matter here; GOENV=off
    // keeps a user's go env -w settings out (GO-001).
    o.env.emplace_back("GOENV", "off");
    o.env.emplace_back("GOTOOLCHAIN", "local");
    std::string failed;
    o.failed_output = &failed;
    auto out = Output({exe, "env", "GOROOT", "GOVERSION"}, o);
    if (!out) {
        std::string first = failed.substr(0, failed.find('\n'));
        return std::format("{} env GOROOT GOVERSION failed{}", exe, first.empty() ? std::string() : ": " + first);
    }
    GoEnv g;
    std::vector<std::string> lines;
    for (std::size_t k = 0; k < out->size();) {
        std::size_t nl = out->find('\n', k);
        std::string l = out->substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? out->size() : nl + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        lines.push_back(l);
    }
    if (lines.size() < 2 || lines[0].empty() || !lines[1].starts_with("go")) {
        return std::format("{} env GOROOT GOVERSION printed \"{}\", not a GOROOT and a version", exe, *out);
    }
    g.goroot = lines[0];
    g.version = GoVersion(lines[1]);
    return g;
}

std::variant<Digest, std::string> GoIdentity(const std::string& version, const std::string& goroot, WorkspaceIndex& index, std::vector<std::string>* dirs) {
    struct File {
        std::string rel;
        Digest hash{};
        bool exec = false;
        std::optional<std::string> link;
    };
    std::vector<File> files;
    const std::string real = weaklyCanonical(goroot);
    auto inside = [&](const std::string& p) {
        auto [rel, err] = filepath::Rel(real, p);
        return !err && !climbs(rel);
    };
    std::set<std::string, PathLess> outside;
    // Every file below goroot, through links to directories too, as a
    // recursive_directory_iterator with follow_directory_symlink walked it;
    // the first error ends the walk.
    std::optional<std::string> failed;
    std::optional<std::string> readError;
    // Directories still to read, (path, path relative to goroot): a stack,
    // not recursion, as a link cycle nests until the path is too long.
    std::vector<std::pair<std::string, std::string>> pending;
    auto walk = [&](const std::string& dir, const std::string& prefix) {
        auto [entries, err] = os::ReadDir(dir);
        for (const auto& entry : entries) {
            if (failed || readError) return;
            const std::string name = entry->Name().str();
            const std::string path = dir + "/" + name;
            const std::string rel = prefix.empty() ? name : prefix + "/" + name;
            auto [st, serr] = entry->Info();
            if (serr) {
                readError = message(serr);
                return;
            }
            os::FileMode mode = st->Mode();
            const bool link = (mode & os::ModeSymlink) != 0;
            if (link) {
                File l;
                l.rel = rel;
                auto [target, lerr] = os::Readlink(path);
                if (lerr) {
                    failed = std::format("the go toolchain's file {} can't be read: {}", path, message(lerr));
                    return;
                }
                l.link = target.str();
                files.push_back(std::move(l));
                auto [resolved, cerr] = canonical(path);
                if (cerr) continue;  // a dangling link: its target string counts
                if (!inside(resolved)) outside.insert(resolved);
                auto [tst, terr] = os::Stat(resolved);
                if (terr) continue;
                mode = tst->Mode();
            }
            if (mode.IsDir()) {
                pending.emplace_back(path, rel);
                continue;
            }
            if (!mode.IsRegular()) continue;
            File f;
            f.rel = rel + (link ? "\x01" : "");  // the content behind a link, after the link itself
            auto h = index.Hash(path);
            if (!h) {
                failed = std::format("the go toolchain's file {} can't be read", path);
                return;
            }
            f.hash = *h;
            f.exec = (mode & 0100) != 0;
            files.push_back(std::move(f));
        }
        if (err && !failed && !readError) readError = message(err);
    };
    pending.emplace_back(goroot.ends_with("/") && goroot.size() > 1 ? goroot.substr(0, goroot.size() - 1) : goroot, "");
    while (!pending.empty() && !failed && !readError) {
        auto [dir, prefix] = std::move(pending.back());
        pending.pop_back();
        walk(dir, prefix);
    }
    if (failed) return *failed;
    if (dirs) {
        dirs->clear();
        dirs->push_back(goroot);
        for (const auto& d : outside) {
            bool covered = std::any_of(outside.begin(), outside.end(), [&](const std::string& o) {
                auto [r, err] = filepath::Rel(o, d);
                return o != d && !err && !climbs(r);
            });
            if (!covered) dirs->push_back(d);
        }
    }
    if (readError) return std::format("the go toolchain's GOROOT {} can't be read: {}", goroot, *readError);
    std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.rel < b.rel; });
    Hasher h;
    Encoder e(h);
    e.Field("go-toolchain");
    e.String("go");
    e.String(version);
    e.List(files.size());
    for (const auto& f : files) {
        e.String(f.rel);
        e.Bool(f.link.has_value());
        if (f.link) {
            e.String(*f.link);
        } else {
            e.Bytes(f.hash);
            e.Bool(f.exec);
        }
    }
    return h.Final();
}

Digest GoNixIdentity(const std::string& version, const std::vector<std::string>& store_paths) {
    std::vector<std::string> names;
    for (const auto& p : store_paths) names.push_back(filepath::Base(p).str());
    std::sort(names.begin(), names.end());
    Hasher h;
    Encoder e(h);
    e.Field("nix-go-toolchain");
    e.String("go");
    e.String(version);
    e.List(names.size());
    for (const auto& n : names) e.String(n);
    return h.Final();
}

std::variant<GoToolchain, std::string> DiscoverGo(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir, const EnvOverlay& env,
                                                  const std::string& nix_store_path) {
    GoToolchain t;
    auto [real, err] = canonical(exe);
    if (err) return std::format("{} can't be resolved: {}", exe, message(err));
    t.exe = real;
    auto q = QueryGo(t.exe, env);
    if (auto* e = std::get_if<std::string>(&q)) return *e;
    t.goroot = std::get<GoEnv>(q).goroot;
    t.version = std::get<GoEnv>(q).version;
    if (InNixStore(t.exe)) {
        auto closure = StoreClosureOf(t.exe, "the go toolchain", cache_dir, nix_store_path);
        if (auto* e = std::get_if<std::string>(&closure)) return *e;
        t.store_paths = std::get<std::vector<std::string>>(closure);
        t.identity = GoNixIdentity(t.version, t.store_paths);
        t.dirs = {t.goroot};
        return t;
    }
    auto id = GoIdentity(t.version, t.goroot, index, &t.dirs);
    if (auto* e = std::get_if<std::string>(&id)) return *e;
    t.identity = std::get<Digest>(id);
    return t;
}

}  // namespace jolt::ident
