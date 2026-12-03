#include "ident/go.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"

#include <algorithm>
#include <filesystem>
#include <set>
#include <format>

namespace jolt::ident {

namespace fs = std::filesystem;

std::string GoVersion(const std::string& goversion) {
    std::string v = goversion.substr(0, goversion.find_first_of(" \t\r\n"));
    if (v.starts_with("go")) v = v.substr(2);
    return v;
}

std::variant<GoEnv, std::string> QueryGo(const fs::path& exe, const EnvOverlay& env) {
    OutputOptions o;
    o.env = env;
    o.with_stderr = true;
    // go env reads no other variables of its own that matter here; GOENV=off
    // keeps a user's go env -w settings out (GO-001).
    o.env.emplace_back("GOENV", "off");
    o.env.emplace_back("GOTOOLCHAIN", "local");
    std::string failed;
    o.failed_output = &failed;
    auto out = Output({exe.string(), "env", "GOROOT", "GOVERSION"}, o);
    if (!out) {
        std::string first = failed.substr(0, failed.find('\n'));
        return std::format("{} env GOROOT GOVERSION failed{}", exe.string(), first.empty() ? std::string() : ": " + first);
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
        return std::format("{} env GOROOT GOVERSION printed \"{}\", not a GOROOT and a version", exe.string(), *out);
    }
    g.goroot = fs::path(lines[0]);
    g.version = GoVersion(lines[1]);
    return g;
}

std::variant<Digest, std::string> GoIdentity(const std::string& version, const fs::path& goroot, WorkspaceIndex& index, std::vector<fs::path>* dirs) {
    struct File {
        std::string rel;
        Digest hash{};
        bool exec = false;
        std::optional<std::string> link;
    };
    std::vector<File> files;
    std::error_code ec;
    const fs::path real = fs::weakly_canonical(goroot, ec);
    auto inside = [&](const fs::path& p) {
        auto rel = p.lexically_relative(real);
        return !rel.empty() && *rel.begin() != "..";
    };
    std::set<fs::path> outside;
    for (auto it = fs::recursive_directory_iterator(goroot, fs::directory_options::follow_directory_symlink, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        auto st = it->symlink_status(ec);
        if (ec) break;
        const std::string rel = it->path().lexically_relative(goroot).generic_string();
        if (st.type() == fs::file_type::symlink) {
            File l;
            l.rel = rel;
            l.link = fs::read_symlink(it->path(), ec).generic_string();
            if (ec) return std::format("the go toolchain's file {} can't be read: {}", it->path().string(), ec.message());
            files.push_back(std::move(l));
            fs::path target = fs::canonical(it->path(), ec);
            if (ec) {
                ec.clear();
                continue;  // a dangling link: its target string counts
            }
            if (!inside(target)) outside.insert(fs::is_directory(target, ec) ? target : target);
            if (!fs::is_regular_file(target, ec)) continue;
            st = fs::status(target, ec);
        } else if (st.type() != fs::file_type::regular) {
            continue;
        }
        if (st.type() != fs::file_type::regular) continue;
        File f;
        f.rel = rel + (it->is_symlink() ? "\x01" : "");  // the content behind a link, after the link itself
        auto h = index.Hash(it->path());
        if (!h) return std::format("the go toolchain's file {} can't be read", it->path().string());
        f.hash = *h;
        f.exec = (st.permissions() & fs::perms::owner_exec) != fs::perms::none;
        files.push_back(std::move(f));
    }
    if (dirs) {
        dirs->clear();
        dirs->push_back(goroot);
        for (const auto& d : outside) {
            bool covered = std::any_of(outside.begin(), outside.end(), [&](const fs::path& o) {
                auto r = d.lexically_relative(o);
                return o != d && !r.empty() && *r.begin() != "..";
            });
            if (!covered) dirs->push_back(d);
        }
    }
    if (ec) return std::format("the go toolchain's GOROOT {} can't be read: {}", goroot.string(), ec.message());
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

Digest GoNixIdentity(const std::string& version, const std::vector<fs::path>& store_paths) {
    std::vector<std::string> names;
    for (const auto& p : store_paths) names.push_back(p.filename().string());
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

std::variant<GoToolchain, std::string> DiscoverGo(const fs::path& exe, WorkspaceIndex& index, const fs::path& cache_dir, const EnvOverlay& env,
                                                  const std::string& nix_store_path) {
    GoToolchain t;
    std::error_code ec;
    t.exe = fs::canonical(exe, ec);
    if (ec) return std::format("{} can't be resolved: {}", exe.string(), ec.message());
    auto q = QueryGo(t.exe, env);
    if (auto* e = std::get_if<std::string>(&q)) return *e;
    t.goroot = std::get<GoEnv>(q).goroot;
    t.version = std::get<GoEnv>(q).version;
    if (InNixStore(t.exe)) {
        auto closure = StoreClosureOf(t.exe, "the go toolchain", cache_dir, nix_store_path);
        if (auto* e = std::get_if<std::string>(&closure)) return *e;
        t.store_paths = std::get<std::vector<fs::path>>(closure);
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
