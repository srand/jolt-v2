#include "ident/zig.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"
#include "ident/tree.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>

namespace jolt::ident {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace os = gopp::os;

namespace {

std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    std::size_t k = 0;
    while (k < s.size() && (s[k] == ' ' || s[k] == '\t')) ++k;
    return s.substr(k);
}

// What zig reads of the environment that changes what zig env reports.
bool zigVariable(std::string_view n) { return n.starts_with("ZIG_") || n == "HOME" || n == "XDG_CACHE_HOME"; }

constexpr std::string_view zigHeader = "jolt zig toolchain 1";

// QueryZig, kept in dir between runs (IDENT-003), as cachedQueryGo keeps
// go env's answer: under this program, exe and the variables zig reads,
// with exe's DiscoveryFileStamp for a zig outside the Nix store.
std::variant<ZigEnv, std::string> cachedQueryZig(const std::string& exe, const EnvOverlay& env, const std::string& dir, bool probe, bool* ran) {
    auto query = [&] {
        if (ran) *ran = true;
        return QueryZig(exe, env);
    };
    const std::string program = ProgramStamp();
    if (dir.empty() || program.empty()) return query();
    const std::string key = std::format("{}\nzig\n{}\n", program, exe) + DiscoveryEnvironmentKey(&env, zigVariable);
    const std::string file = filepath::Join(dir, "toolchain-specs", Hex(HashBytes(key))).str();
    std::optional<std::string> stamps;
    if (!InNixStore(exe) || !PathInStore(DiscoveryPath(&env))) stamps = DiscoveryFileStamp(exe);
    auto encode = [&](const ZigEnv& z) {
        std::string out;
        for (std::string_view f : {zigHeader, std::string_view(Hex(HashBytes(key))), std::string_view(z.version), std::string_view(z.lib_dir)}) {
            out += f;
            out += '\0';
        }
        if (stamps) out += *stamps + '\0';
        return out;
    };
    if (!probe) {
        if (auto [data, err] = os::ReadFile(file); !err) {
            std::string_view text = gopp::asStringView(data);
            std::vector<std::string_view> fields;
            for (std::size_t k = 0; k < text.size();) {
                std::size_t end = text.find('\0', k);
                if (end == std::string_view::npos) break;
                fields.push_back(text.substr(k, end - k));
                k = end + 1;
            }
            if (fields.size() >= 4) {
                ZigEnv z{std::string(fields[2]), std::string(fields[3])};
                if (!z.version.empty() && !z.lib_dir.empty() && encode(z) == text && (stamps || !os::Stat(exe).second)) return z;
            }
        }
    }
    auto q = query();
    if (auto* z = std::get_if<ZigEnv>(&q)) WriteCacheFile(file, encode(*z));
    return q;
}

}  // namespace

std::optional<std::string> ZigLibDir(const std::string& text) {
    // "lib_dir": "..." (JSON) or .lib_dir = "..." (ZON).
    for (std::size_t at = text.find("lib_dir"); at != std::string::npos; at = text.find("lib_dir", at + 1)) {
        std::size_t k = at + 7;
        if (k < text.size() && text[k] == '"') ++k;
        while (k < text.size() && (text[k] == ' ' || text[k] == '\t')) ++k;
        if (k >= text.size() || (text[k] != ':' && text[k] != '=')) continue;
        ++k;
        while (k < text.size() && (text[k] == ' ' || text[k] == '\t')) ++k;
        if (k >= text.size() || text[k] != '"') continue;
        std::string value;
        for (++k; k < text.size() && text[k] != '"'; ++k) {
            if (text[k] == '\\' && k + 1 < text.size()) ++k;
            value += text[k];
        }
        if (k >= text.size() || value.empty()) return std::nullopt;
        return value;
    }
    return std::nullopt;
}

std::variant<ZigEnv, std::string> QueryZig(const std::string& exe, const EnvOverlay& env) {
    CountToolchainDiscovery();
    OutputOptions o;
    o.env = env;
    o.with_stderr = false;
    std::string failed;
    o.failed_output = &failed;
    auto version = Output({exe, "version"}, o);
    if (!version) {
        std::string first = failed.substr(0, failed.find('\n'));
        return std::format("{} version failed{}", exe, first.empty() ? std::string() : ": " + first);
    }
    ZigEnv z;
    z.version = trimmed(*version);
    if (z.version.empty() || z.version.find_first_of(" \n") != std::string::npos) return std::format("{} version printed \"{}\", not a version", exe, *version);
    failed.clear();
    auto envText = Output({exe, "env"}, o);
    if (!envText) {
        std::string first = failed.substr(0, failed.find('\n'));
        return std::format("{} env failed{}", exe, first.empty() ? std::string() : ": " + first);
    }
    auto lib = ZigLibDir(*envText);
    if (!lib) return std::format("{} env reports no lib_dir", exe);
    auto [real, err] = CanonicalPath(*lib);
    z.lib_dir = err ? *lib : real;
    return z;
}

std::variant<Digest, std::string> ZigIdentity(const std::string& version, const std::string& exe, const std::string& lib_dir, WorkspaceIndex& index,
                                              std::vector<std::string>* dirs) {
    auto exeHash = index.Hash(exe);
    if (!exeHash) return std::format("the zig toolchain's executable {} can't be read", exe);
    return TreeIdentity(lib_dir, index, dirs, "the zig toolchain", "its library directory", [&](Encoder& e) {
        e.Field("zig-toolchain");
        e.String("zig");
        e.String(version);
        e.Bytes(*exeHash);
    });
}

Digest ZigNixIdentity(const std::string& version, const std::vector<std::string>& store_paths) {
    std::vector<std::string> names;
    for (const auto& p : store_paths) names.push_back(filepath::Base(p).str());
    std::sort(names.begin(), names.end());
    Hasher h;
    Encoder e(h);
    e.Field("nix-zig-toolchain");
    e.String("zig");
    e.String(version);
    e.List(names.size());
    for (const auto& n : names) e.String(n);
    return h.Final();
}

std::variant<ZigToolchain, std::string> DiscoverZig(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir, const EnvOverlay& env,
                                                    const std::string& nix_store_path, bool probe, bool* discovered) {
    ZigToolchain t;
    auto [real, err] = CanonicalPath(exe);
    if (err) return std::format("{} can't be resolved: {}", exe, ErrorMessage(err));
    t.exe = real;
    auto q = cachedQueryZig(t.exe, env, cache_dir, probe, discovered);
    if (auto* e = std::get_if<std::string>(&q)) return *e;
    t.version = std::get<ZigEnv>(q).version;
    t.lib_dir = std::get<ZigEnv>(q).lib_dir;
    if (InNixStore(t.exe)) {
        auto closure = StoreClosureOf(t.exe, "the zig toolchain", cache_dir, nix_store_path);
        if (auto* e = std::get_if<std::string>(&closure)) return *e;
        t.store_paths = std::get<std::vector<std::string>>(closure);
        t.identity = ZigNixIdentity(t.version, t.store_paths);
        t.dirs = {t.lib_dir};
        return t;
    }
    auto id = ZigIdentity(t.version, t.exe, t.lib_dir, index, &t.dirs);
    if (auto* e = std::get_if<std::string>(&id)) return *e;
    t.identity = std::get<Digest>(id);
    return t;
}

}  // namespace jolt::ident
