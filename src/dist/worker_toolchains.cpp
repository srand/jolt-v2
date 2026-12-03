#include "dist/worker_toolchains.hpp"

#include "ident/nix.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sys/unix.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <set>

namespace jolt::dist {

using namespace gopp;

namespace {

// "", or a version suffix: -13, -13.2, -18.1.8.
bool versionSuffix(std::string_view s) {
    if (s.empty()) return true;
    if (s.size() < 2 || s[0] != '-' || !std::isdigit(static_cast<unsigned char>(s[1]))) return false;
    return std::all_of(s.begin() + 1, s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '.'; });
}

bool executable(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->Mode().IsRegular() && !unix::Access(p, unix::X_OK_);
}

// dir/name, as written: a directory of PATH keeps its spelling ("." stays),
// so that the driver's path is the one PATH names.
std::string inDir(const std::string& dir, const std::string& name) { return dir.ends_with('/') ? dir + name : dir + "/" + name; }

}  // namespace

std::vector<ConfiguredToolchain> DetectToolchains(const std::string& path_env) {
    std::vector<ConfiguredToolchain> out;
    std::set<std::pair<std::string, std::string>> seen;  // name and the file it resolves to
    std::size_t start = 0;
    while (start <= path_env.size()) {
        std::size_t colon = path_env.find(':', start);
        if (colon == std::string::npos) colon = path_env.size();
        std::string dir = path_env.substr(start, colon - start);
        start = colon + 1;
        if (dir.empty()) continue;
        if (auto [fi, err] = os::Stat(dir); err || !fi->IsDir()) continue;
        std::vector<std::pair<std::string, std::string>> found;  // kind, name
        auto [entries, derr] = os::ReadDir(dir);
        for (const auto& e : entries) {
            std::string name = e->Name().str();
            for (const char* kind : {"gcc", "clang"}) {
                if (name.starts_with(kind) && versionSuffix(std::string_view(name).substr(std::strlen(kind)))) found.emplace_back(kind, name);
            }
        }
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
        for (const auto& [kind, name] : found) {
            ConfiguredToolchain t{kind, inDir(dir, name)};
            std::string cxx = CxxDriver(t);
            if (!executable(t.driver) || !executable(cxx)) continue;
            auto [abs, aerr] = filepath::Abs(t.driver);
            if (aerr) continue;
            auto [resolved, rerr] = filepath::EvalSymlinks(abs);
            if (rerr) continue;
            if (!seen.insert({name, resolved.str()}).second) continue;
            out.push_back(std::move(t));
        }
    }
    return out;
}

std::string CxxDriver(const ConfiguredToolchain& t) {
    // The driver's file name, replaced in its path as written.
    auto slash = t.driver.rfind('/');
    std::string name = slash == std::string::npos ? t.driver : t.driver.substr(slash + 1);
    if (name.find("++") != std::string::npos) return t.driver;
    for (auto [from, to] : {std::pair{"clang", "clang++"}, std::pair{"gcc", "g++"}}) {
        if (auto at = name.find(from); at != std::string::npos) {
            name.replace(at, std::strlen(from), to);
            break;
        }
    }
    return slash == std::string::npos ? name : t.driver.substr(0, slash + 1) + name;
}

std::variant<WorkerToolchain, std::string> IdentifyToolchain(const ConfiguredToolchain& t, const std::string& cache_dir) {
    if (t.kind == "msvc") return std::format("{}: msvc toolchains aren't supported on this machine yet", t.driver);
    auto spec = ident::DiscoverGnuToolchain(t.kind, CxxDriver(t));
    if (auto* e = std::get_if<std::string>(&spec)) return *e;
    WorkerToolchain w;
    w.kind = t.kind;
    w.path = t.driver;
    w.spec = std::get<ident::ToolchainSpec>(spec);
    w.version = w.spec.version;
    // As engine::Executor computes it for the same driver.
    if (ident::InNixStore(w.spec.cxx)) {
        auto nix = ident::DiscoverNixToolchain(w.spec);
        if (auto* e = std::get_if<std::string>(&nix)) return *e;
        w.identity = ident::NixToolchainIdentity(w.spec, std::get<ident::NixToolchain>(nix));
    } else {
        auto id = ident::CachedToolchainIdentity(w.spec, cache_dir);
        if (auto* e = std::get_if<std::string>(&id)) return *e;
        w.identity = std::get<ident::Digest>(id);
    }
    return w;
}

}  // namespace jolt::dist
