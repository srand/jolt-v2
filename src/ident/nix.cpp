#include "ident/nix.hpp"

#include "ident/run.hpp"

#include <algorithm>
#include <format>
#include <set>

#include <unistd.h>

extern char** environ;

namespace jolt::ident {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view storeDir = "/nix/store/";

// The store path a path is in: /nix/store/<hash>-<name>.
std::optional<std::string> storePathOf(const fs::path& p) {
    std::string s = p.lexically_normal().string();
    if (!s.starts_with(storeDir)) return std::nullopt;
    auto end = s.find('/', storeDir.size());
    return s.substr(0, end);
}

bool hashChar(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'); }

}  // namespace

bool InNixStore(const fs::path& p) { return p.lexically_normal().string().starts_with(storeDir); }

std::vector<std::pair<std::string, std::string>> NixVariables(const std::vector<std::pair<std::string, std::string>>& env) {
    static const std::set<std::string> names = {"NIX_CFLAGS_COMPILE", "NIX_CFLAGS_LINK",       "NIX_LDFLAGS",
                                                "NIX_HARDENING_ENABLE", "NIX_ENFORCE_NO_NATIVE", "NIX_STORE"};
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& [k, v] : env) {
        if (names.contains(k) || k.starts_with("NIX_CC_WRAPPER_") || k.starts_with("NIX_BINTOOLS_WRAPPER_")) out.emplace_back(k, v);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> StorePathsIn(const std::string& text) {
    std::vector<std::string> out;
    for (std::size_t at = text.find(storeDir); at != std::string::npos; at = text.find(storeDir, at + 1)) {
        std::size_t k = at + storeDir.size();
        std::size_t h = 0;
        while (k + h < text.size() && hashChar(text[k + h])) ++h;
        if (h != 32 || k + h >= text.size() || text[k + h] != '-') continue;
        std::size_t end = k + h + 1;
        while (end < text.size() && text[end] != '/' && text[end] != ' ' && text[end] != ':' && text[end] != '"' && text[end] != '\'' &&
               text[end] != '\n' && text[end] != '\t') {
            ++end;
        }
        out.push_back(text.substr(at, end - at));
    }
    return out;
}

std::variant<NixToolchain, std::string> DiscoverNixToolchain(const ToolchainSpec& spec) {
    NixToolchain nix;
    std::vector<std::pair<std::string, std::string>> env;
    for (char** e = environ; e && *e; ++e) {
        std::string kv = *e;
        auto eq = kv.find('=');
        if (eq != std::string::npos) env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    nix.vars = NixVariables(env);

    std::set<std::string> roots;
    for (const auto& p : {spec.cc, spec.cxx, spec.ar}) {
        if (auto s = storePathOf(p)) roots.insert(*s);
    }
    for (const auto& [k, v] : nix.vars) {
        for (const auto& s : StorePathsIn(v)) roots.insert(s);
    }
    // A store path that isn't in the store, such as the nix-shell's own
    // output that its -rpath names, has nothing to read.
    std::vector<std::string> query = {"--query", "--requisites"};
    for (const auto& r : roots) {
        std::error_code ec;
        if (fs::exists(r, ec)) query.push_back(r);
    }
    OutputOptions quiet;
    quiet.with_stderr = false;
    std::vector<std::string> argv = {"nix-store"};
    argv.insert(argv.end(), query.begin(), query.end());
    auto out = Output(argv, quiet);
    if (!out) {
        // Where the Nix daemon can't be reached, such as in a sandboxed job,
        // the store's database read directly, read-only.
        std::vector<std::string> ro = {"nix-store", "--extra-experimental-features", "read-only-local-store"};
        ro.insert(ro.end(), query.begin(), query.end());
        OutputOptions local = quiet;
        local.env.emplace_back("NIX_REMOTE", "local?read-only=true");
        out = Output(ro, local);
    }
    if (!out) {
        return std::format("the Nix toolchain {} needs nix-store --query --requisites for its store paths, which failed or isn't on PATH",
                           spec.cxx.string());
    }
    std::set<fs::path> paths;
    std::size_t k = 0;
    while (k < out->size()) {
        std::size_t nl = out->find('\n', k);
        std::string line = out->substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? out->size() : nl + 1;
        if (line.starts_with(storeDir)) paths.insert(line);
    }
    nix.store_paths.assign(paths.begin(), paths.end());
    return nix;
}

Digest NixToolchainIdentity(const ToolchainSpec& spec, const NixToolchain& nix) {
    Hasher h;
    Encoder e(h);
    e.Field("nix-toolchain");
    e.String(spec.kind);
    e.String(spec.version);
    e.List(nix.store_paths.size());
    for (const auto& p : nix.store_paths) e.String(p.filename().string());
    e.List(nix.vars.size());
    for (const auto& [k, v] : nix.vars) {
        e.String(k);
        e.String(v);
    }
    return h.Final();
}

std::vector<fs::path> NixLibraryDirs(const NixToolchain& nix) {
    std::vector<fs::path> out;
    for (const auto& [k, v] : nix.vars) {
        if (k != "NIX_LDFLAGS") continue;
        std::size_t at = 0;
        while (at < v.size()) {
            std::size_t end = v.find_first_of(" \t\n", at);
            if (end == std::string::npos) end = v.size();
            std::string tok = v.substr(at, end - at);
            if (tok.starts_with("-L") && tok.size() > 2) out.emplace_back(tok.substr(2));
            at = end + 1;
        }
    }
    return out;
}

}  // namespace jolt::ident
