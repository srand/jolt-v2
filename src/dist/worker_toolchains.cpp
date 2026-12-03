#include "dist/worker_toolchains.hpp"

#include "ident/nix.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <format>
#include <set>

#include <unistd.h>

namespace jolt::dist {

namespace fs = std::filesystem;

namespace {

// "", or a version suffix: -13, -13.2, -18.1.8.
bool versionSuffix(std::string_view s) {
    if (s.empty()) return true;
    if (s.size() < 2 || s[0] != '-' || !std::isdigit(static_cast<unsigned char>(s[1]))) return false;
    return std::all_of(s.begin() + 1, s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '.'; });
}

bool executable(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0;
}

}  // namespace

std::vector<ConfiguredToolchain> DetectToolchains(const std::string& path_env) {
    std::vector<ConfiguredToolchain> out;
    std::set<std::pair<std::string, fs::path>> seen;  // name and the file it resolves to
    std::size_t start = 0;
    while (start <= path_env.size()) {
        std::size_t colon = path_env.find(':', start);
        if (colon == std::string::npos) colon = path_env.size();
        fs::path dir = path_env.substr(start, colon - start);
        start = colon + 1;
        std::error_code ec;
        if (dir.empty() || !fs::is_directory(dir, ec)) continue;
        std::vector<std::pair<std::string, std::string>> found;  // kind, name
        for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::string name = it->path().filename().string();
            for (const char* kind : {"gcc", "clang"}) {
                if (name.starts_with(kind) && versionSuffix(std::string_view(name).substr(std::strlen(kind)))) found.emplace_back(kind, name);
            }
        }
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
        for (const auto& [kind, name] : found) {
            ConfiguredToolchain t{kind, dir / name};
            fs::path cxx = CxxDriver(t);
            if (!executable(t.driver) || !executable(cxx)) continue;
            fs::path resolved = fs::canonical(t.driver, ec);
            if (ec) continue;
            if (!seen.insert({name, resolved}).second) continue;
            out.push_back(std::move(t));
        }
    }
    return out;
}

std::string CxxDriver(const ConfiguredToolchain& t) {
    std::string name = fs::path(t.driver).filename().string();
    if (name.find("++") != std::string::npos) return t.driver;
    for (auto [from, to] : {std::pair{"clang", "clang++"}, std::pair{"gcc", "g++"}}) {
        if (auto at = name.find(from); at != std::string::npos) {
            name.replace(at, std::strlen(from), to);
            break;
        }
    }
    return fs::path(t.driver).parent_path() / name;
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
