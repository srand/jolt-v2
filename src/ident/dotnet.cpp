#include "ident/dotnet.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"
#include "ident/tree.hpp"

#include <gopp/os.hpp>

#include <algorithm>
#include <cctype>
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

// What dotnet reads of the environment that changes what dotnet --version
// prints.
bool dotnetVariable(std::string_view n) { return DotnetMachineVariable(n) || n == "HOME"; }

constexpr std::string_view dotnetHeader = "jolt dotnet toolchain 1";

// The directories of dir, by name.
std::vector<std::string> subdirs(const std::string& dir) {
    std::vector<std::string> out;
    auto [entries, err] = os::ReadDir(dir);
    if (err) return out;
    for (const auto& e : entries) {
        if (e->IsDir()) out.push_back(e->Name().str());
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool isDir(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir();
}

// QueryDotnet, kept in dir between runs (IDENT-003), as zig's answer is.
std::variant<std::string, std::string> cachedQueryDotnet(const std::string& exe, const EnvOverlay& env, const std::string& dir, bool probe, bool* ran) {
    auto query = [&] {
        if (ran) *ran = true;
        return QueryDotnet(exe, env);
    };
    const std::string program = ProgramStamp();
    if (dir.empty() || program.empty()) return query();
    const std::string key = std::format("{}\ndotnet\n{}\n", program, exe) + DiscoveryEnvironmentKey(&env, dotnetVariable);
    const std::string file = filepath::Join(dir, "toolchain-specs", Hex(HashBytes(key))).str();
    std::optional<std::string> stamps;
    if (!InNixStore(exe) || !PathInStore(DiscoveryPath(&env))) stamps = DiscoveryFileStamp(exe);
    auto encode = [&](const std::string& version) {
        std::string out;
        for (std::string_view f : {dotnetHeader, std::string_view(Hex(HashBytes(key))), std::string_view(version)}) {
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
            if (fields.size() >= 3) {
                std::string version(fields[2]);
                if (!version.empty() && encode(version) == text && (stamps || !os::Stat(exe).second)) return std::variant<std::string, std::string>(std::in_place_index<0>, version);
            }
        }
    }
    auto q = query();
    if (auto* v = std::get_if<0>(&q)) WriteCacheFile(file, encode(*v));
    return q;
}

}  // namespace

bool DotnetMachineVariable(std::string_view name) {
    // MSBuild reads its variables without regard to case, as
    // MSBuildSDKsPath.
    auto upperStarts = [&](std::string_view prefix) {
        if (name.size() < prefix.size()) return false;
        for (std::size_t k = 0; k < prefix.size(); ++k) {
            if (std::toupper(static_cast<unsigned char>(name[k])) != prefix[k]) return false;
        }
        return true;
    };
    return name.starts_with("DOTNET_") || name.starts_with("NUGET_") || upperStarts("MSBUILD");
}

std::string DefaultTargetFramework(const std::string& sdk_version) {
    auto dot = sdk_version.find('.');
    if (dot == std::string::npos || dot == 0) return {};
    auto dot2 = sdk_version.find('.', dot + 1);
    std::string major = sdk_version.substr(0, dot);
    std::string minor = sdk_version.substr(dot + 1, dot2 == std::string::npos ? std::string::npos : dot2 - dot - 1);
    auto num = [](const std::string& s) { return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }); };
    if (!num(major) || !num(minor)) return {};
    return std::format("net{}.{}", major, minor);
}

std::optional<std::string> MissingFramework(const std::string& root, const std::string& target_framework) {
    // net8.0: the versions 8.0.* of the packs and the runtime.
    const std::string prefix = target_framework.substr(3) + ".";
    bool ref = false, runtime = false;
    const std::string packs = filepath::Join(root, "packs", "Microsoft.NETCore.App.Ref").str();
    for (const auto& v : subdirs(packs)) {
        if (v.starts_with(prefix) && isDir(filepath::Join(packs, v, "ref", target_framework).str())) ref = true;
    }
    for (const auto& v : subdirs(filepath::Join(root, "shared", "Microsoft.NETCore.App").str())) {
        if (v.starts_with(prefix)) runtime = true;
    }
    if (ref && runtime) return std::nullopt;
    std::vector<std::string> missing;
    if (!ref) missing.push_back(std::format("the reference assemblies of {}, the targeting pack Microsoft.NETCore.App.Ref {}x", target_framework, prefix));
    if (!runtime) missing.push_back(std::format("the shared runtime Microsoft.NETCore.App {}x", prefix));
    return std::format("the dotnet root {} has no {}", root, missing.size() == 1 ? missing[0] : missing[0] + " and no " + missing[1]);
}

std::variant<std::string, std::string> QueryDotnet(const std::string& exe, const EnvOverlay& env) {
    CountToolchainDiscovery();
    OutputOptions o;
    o.env = env;
    o.env.emplace_back("DOTNET_CLI_TELEMETRY_OPTOUT", "1");
    o.env.emplace_back("DOTNET_NOLOGO", "1");
    o.env.emplace_back("DOTNET_SKIP_FIRST_TIME_EXPERIENCE", "1");
    o.unset = {"DOTNET_ROOT", "DOTNET_ROOT_X64", "DOTNET_HOST_PATH", "MSBuildSDKsPath"};
    o.with_stderr = false;
    // Outside any workspace, so that no global.json chooses the SDK.
#if defined(_WIN32)
    o.dir = os::TempDir().str();
#else
    o.dir = "/";
#endif
    std::string failed;
    o.failed_output = &failed;
    auto version = Output({exe, "--version"}, o);
    if (!version) {
        std::string first = failed.substr(0, failed.find('\n'));
        return std::variant<std::string, std::string>(std::in_place_index<1>,
                                                      std::format("{} --version failed{}", exe, first.empty() ? std::string() : ": " + first));
    }
    std::string v = trimmed(*version);
    if (v.empty() || v.find_first_of(" \n") != std::string::npos) {
        return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("{} --version printed \"{}\", not a version", exe, *version));
    }
    return std::variant<std::string, std::string>(std::in_place_index<0>, v);
}

std::variant<Digest, std::string> DotnetIdentity(const std::string& version, const std::string& target_framework, const std::string& root,
                                                 WorkspaceIndex& index, std::vector<std::string>* dirs) {
    return TreeIdentity(root, index, dirs, "the dotnet toolchain", "its dotnet root", [&](Encoder& e) {
        e.Field("dotnet-toolchain");
        e.String("dotnet");
        e.String(version);
        e.String(target_framework);
    });
}

Digest DotnetNixIdentity(const std::string& version, const std::string& target_framework, const std::vector<std::string>& store_paths) {
    std::vector<std::string> names;
    for (const auto& p : store_paths) names.push_back(filepath::Base(p).str());
    std::sort(names.begin(), names.end());
    Hasher h;
    Encoder e(h);
    e.Field("nix-dotnet-toolchain");
    e.String("dotnet");
    e.String(version);
    e.String(target_framework);
    e.List(names.size());
    for (const auto& n : names) e.String(n);
    return h.Final();
}

Digest DotnetPackagesIdentity(const Digest& sdk, const std::string& lock) {
    Hasher h;
    Encoder e(h);
    e.Field("dotnet-toolchain-packages");
    e.Bytes(sdk);
    e.String(lock);
    return h.Final();
}

std::variant<DotnetToolchain, std::string> DiscoverDotnet(const std::string& exe, const std::string& target_framework, WorkspaceIndex& index,
                                                          const std::string& cache_dir, const EnvOverlay& env, const std::string& nix_store_path,
                                                          bool probe, bool* discovered) {
    DotnetToolchain t;
    auto [real, err] = CanonicalPath(exe);
    if (err) return std::format("{} can't be resolved: {}", exe, ErrorMessage(err));
    t.exe = real;
    t.root = filepath::Dir(t.exe).str();
    auto q = cachedQueryDotnet(t.exe, env, cache_dir, probe, discovered);
    if (auto* e = std::get_if<1>(&q)) return *e;
    t.version = std::get<0>(q);
    t.target_framework = target_framework.empty() ? DefaultTargetFramework(t.version) : target_framework;
    if (t.target_framework.empty()) return std::format("{} --version printed \"{}\", which names no target framework", t.exe, t.version);
    if (auto missing = MissingFramework(t.root, t.target_framework)) return *missing;
    if (InNixStore(t.exe)) {
        auto closure = StoreClosureOf(t.exe, "the dotnet toolchain", cache_dir, nix_store_path);
        if (auto* e = std::get_if<std::string>(&closure)) return *e;
        t.store_paths = std::get<std::vector<std::string>>(closure);
        t.identity = DotnetNixIdentity(t.version, t.target_framework, t.store_paths);
        t.dirs = {t.root};
        return t;
    }
    auto id = DotnetIdentity(t.version, t.target_framework, t.root, index, &t.dirs);
    if (auto* e = std::get_if<std::string>(&id)) return *e;
    t.identity = std::get<Digest>(id);
    return t;
}

}  // namespace jolt::ident
