#include "dist/worker_toolchains.hpp"
#include "files/paths.hpp"

#include "ident/index.hpp"
#include "ident/nix.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <set>

namespace jolt::dist {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// "", or a version suffix: -13, -13.2, -18.1.8.
bool versionSuffix(std::string_view s) {
    if (s.empty()) return true;
    if (s.size() < 2 || s[0] != '-' || !std::isdigit(static_cast<unsigned char>(s[1]))) return false;
    return std::all_of(s.begin() + 1, s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '.'; });
}

bool executable(const std::string& p) {
    auto [fi, err] = os::Stat(p);
#if defined(_WIN32)
    return !err && fi->Mode().IsRegular();  // Windows has no execute permission to check
#else
    return !err && fi->Mode().IsRegular() && !unix::Access(p, unix::X_OK_);
#endif
}

// dir/name, as written: a directory of PATH keeps its spelling ("." stays),
// so that the driver's path is the one PATH names.
std::string inDir(const std::string& dir, const std::string& name) { return dir.ends_with('/') ? dir + name : dir + "/" + name; }

}  // namespace

std::vector<ConfiguredToolchain> DetectToolchains(const std::string& path_env) {
    std::vector<ConfiguredToolchain> out;
    std::set<std::pair<std::string, std::string>> seen;  // name and the file it resolves to
    std::size_t start = 0;
    // gcc and clang pairs on Linux and macOS; Windows's C/C++ toolchains
    // are its msvc installations (DIST-002 rule 5, CXX-009 rule 7).
#if defined(_WIN32)
    start = path_env.size() + 1;
    out = DetectMsvcToolchains(ident::ThisMachineMsvc());
#endif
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
    // The go on PATH (GO-001), rustc with cargo (RUST-001), and python3
    // (PYTHON-001 rule 1).
    if (auto go = ident::FindOnPath("go", path_env); go && executable(*go)) out.push_back(ConfiguredToolchain{"go", *go});
    if (auto rustc = ident::FindOnPath("rustc", path_env); rustc && executable(*rustc) && CargoOf(*rustc, path_env)) {
        out.push_back(ConfiguredToolchain{"rust", *rustc});
    }
    if (auto zig = ident::FindOnPath("zig", path_env); zig && executable(*zig)) out.push_back(ConfiguredToolchain{"zig", *zig});  // ZIG-001
    if (auto py = ident::FindOnPath("python3", path_env); py && executable(*py)) out.push_back(ConfiguredToolchain{"python", *py});
    if (auto pl = ident::FindOnPath("perl", path_env); pl && executable(*pl)) out.push_back(ConfiguredToolchain{"perl", *pl});  // PERL-001
    if (auto jc = ident::FindOnPath("javac", path_env); jc && executable(*jc)) out.push_back(ConfiguredToolchain{"java", *jc});  // JAVA-001
    if (auto d = ident::FindOnPath("dotnet", path_env); d && executable(*d)) out.push_back(ConfiguredToolchain{"dotnet", *d});  // DOTNET-001
    if (auto n = ident::FindOnPath("node", path_env); n && executable(*n)) out.push_back(ConfiguredToolchain{"node", *n});  // NODE-001
    return out;
}

std::vector<ConfiguredToolchain> DetectMsvcToolchains(const ident::MsvcMachine& m) {
    std::vector<ConfiguredToolchain> out;
    for (const auto& cl : ident::MsvcInstallationCls(m)) out.push_back(ConfiguredToolchain{"msvc", cl});
    return out;
}

std::variant<WorkerToolchain, std::string> IdentifyMsvcToolchain(const std::string& cl, const ident::MsvcMachine& m, const std::string& cache_dir) {
    // Its target: the name of the bin/Host<host>/<target> directory that
    // holds it, or else the machine's own architecture (CXX-009 rule 7).
    std::string arch = ident::MsvcArchOf(filepath::Base(filepath::Dir(cl).str()).str());
    if (arch.empty()) arch = m.host_arch;
    // Kept in its cache directory between runs (CXX-009 rule 8, IDENT-003).
    auto spec = ident::CachedDiscoverMsvc(m, ident::MsvcRequest{"msvc", arch, {}, cl}, cache_dir);
    if (auto* e = std::get_if<std::string>(&spec)) return std::format("{}: {}", cl, *e);
    WorkerToolchain w;
    w.kind = "msvc";
    w.path = cl;
    w.spec = std::get<ident::ToolchainSpec>(std::move(spec));
    w.version = w.spec.version;
    // As engine::Executor computes it for the same installation.
    auto id = ident::CachedToolchainIdentity(w.spec, cache_dir);
    if (auto* e = std::get_if<std::string>(&id)) return std::format("{}: {}", cl, *e);
    w.identity = std::get<ident::Digest>(id);
    return w;
}

std::optional<std::string> CargoOf(const std::string& rustc, const std::string& path_env) {
    auto slash = rustc.rfind('/');
    if (slash != std::string::npos) {
        // cargo, or on Windows cargo.exe (ident::FindOnPath), beside it.
        auto beside = ident::FindOnPath("cargo", rustc.substr(0, slash + 1));
        if (beside && executable(*beside)) return beside;
    }
    auto found = ident::FindOnPath("cargo", path_env);
    if (found && executable(*found)) return found;
    return std::nullopt;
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

namespace {

// The worker's index of toolchain files, used by one at a time.
gopp::sync::Mutex& indexMu() {
    static gopp::sync::Mutex mu;
    return mu;
}

// A go, rust or python toolchain of a worker, identified as the client's
// executor identifies one (GO-001, RUST-001, PYTHON-001), the hashes of
// its files kept in an
// index of the worker's own, so that only files whose size or modification
// time changed are hashed again (IDENT-001 rule 13); one at a time.
std::variant<WorkerToolchain, std::string> identifyGoOrRust(const ConfiguredToolchain& t, const std::string& cache_dir, const std::string& path_env) {
    std::lock_guard g(indexMu());
    auto [abs, aerr] = filepath::Abs(t.driver);
    if (aerr) return std::format("{}: can't be found", t.driver);
    const std::string exe = filepath::Clean(abs).str();
    const std::string root = filepath::Join(cache_dir, "worker", "toolchains").str();
    ident::WorkspaceIndex index(root, ident::IndexFileOf(cache_dir, root));
    WorkerToolchain w;
    w.kind = t.kind;
    w.path = t.driver;
    if (t.kind == "go") {
        auto found = ident::DiscoverGo(exe, index, cache_dir);
        if (auto* e = std::get_if<std::string>(&found)) return std::format("{}: {}", t.driver, *e);
        w.go = std::get<ident::GoToolchain>(std::move(found));
        w.version = w.go->version;
        w.identity = w.go->identity;
    } else if (t.kind == "zig") {
        auto found = ident::DiscoverZig(exe, index, cache_dir);
        if (auto* e = std::get_if<std::string>(&found)) return std::format("{}: {}", t.driver, *e);
        w.zig = std::get<ident::ZigToolchain>(std::move(found));
        w.version = w.zig->version;
        w.identity = w.zig->identity;
    } else if (t.kind == "python") {
        // Its links followed, as the client's executor finds python3
        // (PYTHON-001 rules 1 and 8).
        auto found = ident::DiscoverPython(exe, index, cache_dir);
        if (auto* e = std::get_if<std::string>(&found)) return std::format("{}: {}", t.driver, *e);
        w.python = std::get<ident::PythonToolchain>(std::move(found));
        w.version = w.python->version;
        w.identity = w.python->identity;
    } else if (t.kind == "java") {
        // Its links followed, as the client's executor finds javac
        // (JAVA-001 rules 1 and 2).
        auto found = ident::DiscoverJava(exe, index, cache_dir);
        if (auto* e = std::get_if<std::string>(&found)) return std::format("{}: {}", t.driver, *e);
        w.java = std::get<ident::JavaToolchain>(std::move(found));
        w.version = w.java->version;
        w.identity = w.java->identity;
    } else if (t.kind == "perl") {
        // Its links followed, as the client's executor finds perl
        // (PERL-001 rules 1 and 9).
        auto found = ident::DiscoverPerl(exe, index, cache_dir);
        if (auto* e = std::get_if<std::string>(&found)) return std::format("{}: {}", t.driver, *e);
        w.perl = std::get<ident::PerlToolchain>(std::move(found));
        w.version = w.perl->version;
        w.identity = w.perl->identity;
    } else if (t.kind == "node") {
        // Its links followed, with the npm on PATH, as the client's executor
        // finds them (NODE-001 rule 1).
        auto npm = ident::FindOnPath("npm", path_env);
        auto found = ident::DiscoverNode(exe, npm ? *npm : std::string(), index, cache_dir);
        if (auto* e = std::get_if<std::string>(&found)) return std::format("{}: {}", t.driver, *e);
        w.node = std::get<ident::NodeToolchain>(std::move(found));
        w.version = w.node->version;
        w.identity = w.node->identity;
    } else if (t.kind == "dotnet") {
        // Its links followed, its SDK with the SDK's own target framework
        // (DOTNET-001 rules 1 and 2).
        auto found = ident::DiscoverDotnet(exe, "", index, cache_dir, {});
        if (auto* e = std::get_if<std::string>(&found)) return std::format("{}: {}", t.driver, *e);
        w.dotnet = std::get<ident::DotnetToolchain>(std::move(found));
        w.version = w.dotnet->version;
        w.identity = w.dotnet->identity;
    } else {
        auto cargo = CargoOf(t.driver, path_env.empty() ? std::string(gopp::os::Getenv("PATH").view()) : path_env);
        if (!cargo) return std::format("{}: there is no cargo beside it or on PATH", t.driver);
        auto [cabs, cerr] = filepath::Abs(*cargo);
        if (cerr) return std::format("{}: its cargo {} can't be found", t.driver, *cargo);
        auto found = ident::DiscoverRust(exe, filepath::Clean(cabs).str(), index, cache_dir);
        if (auto* e = std::get_if<std::string>(&found)) return std::format("{}: {}", t.driver, *e);
        w.rust = std::get<ident::RustToolchain>(std::move(found));
        w.version = w.rust->version;
        w.identity = w.rust->identity;
    }
    index.Save();
    return w;
}

}  // namespace

std::variant<WorkerToolchain, std::string> IdentifyToolchain(const ConfiguredToolchain& t, const std::string& cache_dir, const std::string& path_env) {
    if (t.kind == "msvc") {
#if defined(_WIN32)
        return IdentifyMsvcToolchain(t.driver, ident::ThisMachineMsvc(), cache_dir);
#else
        return std::format("{}: an msvc toolchain is an installed msvc, which Jolt finds only on Windows (CXX-009)", t.driver);
#endif
    }
    if (t.kind == "go" || t.kind == "rust" || t.kind == "zig" || t.kind == "python" || t.kind == "perl" || t.kind == "java" || t.kind == "dotnet" || t.kind == "node") {
        return identifyGoOrRust(t, cache_dir, path_env);
    }
    // Kept in its cache directory between runs (IDENT-003).
    auto spec = ident::CachedDiscoverGnuToolchain(t.kind, CxxDriver(t), nullptr, {}, cache_dir);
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
    w.clang_tidy = FindClangTidy(t.driver, w.spec, cache_dir, path_env);  // CXX-010 rule 12
    return w;
}

std::optional<WorkerToolchain::ClangTidy> FindClangTidy(const std::string& driver, const ident::ToolchainSpec& spec, const std::string& cache_dir,
                                                        const std::string& path_env) {
    auto resolved = [](const std::string& p) -> std::string {
        auto [abs, aerr] = filepath::Abs(p);
        if (aerr) return {};
        auto [real, rerr] = filepath::EvalSymlinks(abs);
        return rerr ? std::string() : real.str();
    };
    // Beside the C driver, as named or as the file it resolves to.
    std::vector<std::string> dirs;
    for (const std::string& c : {driver, spec.cc}) {
        if (c.find('/') == std::string::npos) continue;
        for (const std::string& d : {filepath::Dir(c).str(), filepath::Dir(resolved(c)).str()}) {
            if (!d.empty() && d != "." && std::find(dirs.begin(), dirs.end(), d) == dirs.end()) dirs.push_back(d);
        }
    }
    std::string exe;
    for (const auto& d : dirs) {
        if (exe.empty() && executable(inDir(d, "clang-tidy"))) exe = inDir(d, "clang-tidy");
    }
    // On PATH, as the C driver is found on it.
    if (exe.empty()) {
        auto found = ident::FindOnPath("clang-tidy", path_env.empty() ? std::string(gopp::os::Getenv("PATH").view()) : path_env);
        if (found && executable(*found)) exe = *found;
    }
    if (exe.empty()) return std::nullopt;
    if (auto [abs, aerr] = filepath::Abs(exe); !aerr) exe = filepath::Clean(abs).str();
    const std::string real = resolved(exe);
    std::lock_guard g(indexMu());
    const std::string root = filepath::Join(cache_dir, "worker", "toolchains").str();
    ident::WorkspaceIndex index(root, ident::IndexFileOf(cache_dir, root));
    auto hash = index.Hash(real.empty() ? exe : real);
    if (!hash) return std::nullopt;
    index.Save();
    return WorkerToolchain::ClangTidy{exe, *hash};
}

}  // namespace jolt::dist
