#include "ident/python.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"
#include "ident/kept.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"
#include "ident/tree.hpp"
#include "util/errors.hpp"
#include "util/files.hpp"
#include "util/text.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <algorithm>
#include <format>

namespace jolt::ident {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace os = gopp::os;

namespace {

// What the interpreter prints of itself, with only its standard library and
// without the site module: its version, stdlib and platstdlib.
constexpr const char* queryCode =
    "import platform, sysconfig\n"
    "print(platform.python_version())\n"
    "print(sysconfig.get_path('stdlib'))\n"
    "print(sysconfig.get_path('platstdlib'))\n";

// QueryPython, kept in dir between runs (IDENT-003), as cachedQueryGo keeps
// go env's answer: under this program, exe and the variables the
// interpreter reads, with exe's DiscoveryFileStamp for one outside the Nix
// store.
std::variant<PythonInfo, std::string> cachedQueryPython(const std::string& exe, const EnvOverlay& env, const std::string& dir, bool probe, bool* ran) {
    return KeptQuery<PythonInfo>(
        KeptAnswer("python", {exe}, env, dir, [](std::string_view n) { return n.starts_with("PYTHON"); }), probe, ran, [&] { return QueryPython(exe, env); }, 3,
        [](const PythonInfo& a) { return std::vector<std::string>{a.version, a.stdlib, a.platstdlib}; },
        [](const std::vector<std::string>& f) -> std::optional<PythonInfo> {
            if (f[0].empty()) return std::nullopt;
            return PythonInfo{f[0], f[1], f[2]};
        });
}

}  // namespace

std::variant<PythonInfo, std::string> QueryPython(const std::string& exe, const EnvOverlay& env) {
    CountToolchainDiscovery();
    OutputOptions o;
    o.env = env;
    o.with_stderr = true;
    std::string failed;
    o.failed_output = &failed;
    auto out = Output({exe, "-I", "-S", "-c", queryCode}, o);
    if (!out) {
        std::string first = failed.substr(0, failed.find('\n'));
        return std::format("{} can't be asked for its version{}", exe, first.empty() ? std::string() : ": " + first);
    }
    auto lines = util::LinesTrimmed(*out);
    if (lines.size() < 3 || lines[0].empty() || lines[1].empty()) return std::format("{} printed \"{}\", not its version and standard library", exe, *out);
    return PythonInfo{lines[0], lines[1], lines[2]};
}

std::variant<Digest, std::string> PythonIdentity(const std::string& exe, const PythonInfo& info, const std::string& libpython, WorkspaceIndex& index,
                                                 std::vector<std::string>* dirs) {
    auto exeHash = index.Hash(exe);
    if (!exeHash) return std::format("the python toolchain's interpreter {} can't be read", exe);
    std::optional<Digest> libHash;
    if (!libpython.empty()) {
        libHash = index.Hash(libpython);
        if (!libHash) return std::format("the python toolchain's library {} can't be read", libpython);
    }
    auto skip = [](const std::string& name) { return name == "site-packages" || name == "dist-packages"; };
    std::vector<std::string> roots = {info.stdlib};
    if (!info.platstdlib.empty() && info.platstdlib != info.stdlib) roots.push_back(info.platstdlib);
    std::vector<Digest> trees;
    if (dirs) dirs->clear();
    for (const auto& root : roots) {
        std::vector<std::string> found;
        auto id = TreeIdentity(root, index, &found, "the python toolchain", "standard library", [](Encoder&) {}, skip);
        if (auto* e = std::get_if<std::string>(&id)) return *e;
        trees.push_back(std::get<Digest>(id));
        if (dirs) dirs->insert(dirs->end(), found.begin(), found.end());
    }
    Hasher h;
    Encoder e(h);
    e.Field("python-toolchain");
    e.String("python");
    e.String(info.version);
    e.Bytes(*exeHash);
    e.List(trees.size());
    for (const auto& t : trees) e.Bytes(t);
    e.Bool(libHash.has_value());
    if (libHash) e.Bytes(*libHash);
    return h.Final();
}

Digest PythonNixIdentity(const std::string& version, const std::vector<std::string>& store_paths) {
    std::vector<std::string> names;
    for (const auto& p : store_paths) names.push_back(filepath::Base(p).str());
    std::sort(names.begin(), names.end());
    Hasher h;
    Encoder e(h);
    e.Field("nix-python-toolchain");
    e.String("python");
    e.String(version);
    e.List(names.size());
    for (const auto& n : names) e.String(n);
    return h.Final();
}

std::variant<PythonToolchain, std::string> DiscoverPython(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir, const EnvOverlay& env,
                                                          const std::string& nix_store_path, bool probe, bool* discovered) {
    PythonToolchain t;
    auto [real, err] = CanonicalPath(exe);
    if (err) return std::format("{} can't be resolved: {}", exe, util::ErrnoText(err));
    t.exe = real;
    auto q = cachedQueryPython(t.exe, env, cache_dir, probe, discovered);
    if (auto* e = std::get_if<std::string>(&q)) return *e;
    PythonInfo info = std::get<PythonInfo>(q);
    t.version = info.version;
#if defined(_WIN32)
    // Its extension modules, which Windows' python keeps beside its
    // library, and the DLLs beside the interpreter.
    if (const std::string dlls = filepath::Join(filepath::Dir(t.exe), "DLLs").str(); util::IsDirectory(dlls)) info.platstdlib = dlls;
#endif
    if (InNixStore(t.exe)) {
        auto closure = StoreClosureOf(t.exe, "the python toolchain", cache_dir, nix_store_path);
        if (auto* e = std::get_if<std::string>(&closure)) return *e;
        t.store_paths = std::get<std::vector<std::string>>(closure);
        t.identity = PythonNixIdentity(t.version, t.store_paths);
        t.dirs = {info.stdlib};
        if (info.platstdlib != info.stdlib) t.dirs.push_back(info.platstdlib);
        return t;
    }
    // The libpython it loads, if it loads one.
    for (const auto& lib : SharedLibraries(t.exe)) {
#if defined(_WIN32)
        t.dirs.push_back(lib);
        if (filepath::Base(lib).str().starts_with("python")) {
#else
        if (filepath::Base(lib).str().starts_with("libpython")) {
#endif
            auto [lreal, lerr] = CanonicalPath(lib);
            t.libpython = lerr ? lib : lreal;
        }
    }
    auto id = PythonIdentity(t.exe, info, t.libpython, index, &t.dirs);
    if (auto* e = std::get_if<std::string>(&id)) return *e;
    t.identity = std::get<Digest>(id);
    if (!t.libpython.empty()) t.dirs.push_back(t.libpython);
    return t;
}

}  // namespace jolt::ident
