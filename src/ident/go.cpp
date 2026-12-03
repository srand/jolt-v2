#include "ident/go.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"
#include "ident/tree.hpp"

#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>

namespace jolt::ident {

namespace filepath = gopp::filepath;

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
    return TreeIdentity(goroot, index, dirs, "the go toolchain", "GOROOT", [&](Encoder& e) {
        e.Field("go-toolchain");
        e.String("go");
        e.String(version);
    });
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
    auto [real, err] = CanonicalPath(exe);
    if (err) return std::format("{} can't be resolved: {}", exe, ErrorMessage(err));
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
