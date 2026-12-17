#include "ident/python.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"
#include "ident/nix.hpp"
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

// What the interpreter prints of itself, with only its standard library and
// without the site module: its version, stdlib and platstdlib.
constexpr const char* queryCode =
    "import platform, sysconfig\n"
    "print(platform.python_version())\n"
    "print(sysconfig.get_path('stdlib'))\n"
    "print(sysconfig.get_path('platstdlib'))\n";

std::vector<std::string> linesOf(const std::string& s) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k < s.size();) {
        std::size_t nl = s.find('\n', k);
        std::string l = s.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? s.size() : nl + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        out.push_back(l);
    }
    return out;
}

constexpr std::string_view pythonHeader = "jolt python toolchain 1";

// QueryPython, kept in dir between runs (IDENT-003), as cachedQueryGo keeps
// go env's answer: under this program, exe and the variables the
// interpreter reads, with exe's DiscoveryFileStamp for one outside the Nix
// store.
std::variant<PythonInfo, std::string> cachedQueryPython(const std::string& exe, const EnvOverlay& env, const std::string& dir, bool probe, bool* ran) {
    auto query = [&] {
        if (ran) *ran = true;
        return QueryPython(exe, env);
    };
    const std::string program = ProgramStamp();
    if (dir.empty() || program.empty()) return query();
    const std::string key = std::format("{}\npython\n{}\n", program, exe) + DiscoveryEnvironmentKey(&env, [](std::string_view n) { return n.starts_with("PYTHON"); });
    const std::string file = filepath::Join(dir, "toolchain-specs", Hex(HashBytes(key))).str();
    std::optional<std::string> stamps;
    if (!InNixStore(exe) || !PathInStore(DiscoveryPath(&env))) stamps = DiscoveryFileStamp(exe);
    auto encode = [&](const PythonInfo& p) {
        std::string out;
        for (std::string_view f : {pythonHeader, std::string_view(Hex(HashBytes(key))), std::string_view(p.version), std::string_view(p.stdlib),
                                   std::string_view(p.platstdlib)}) {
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
            if (fields.size() >= 5) {
                PythonInfo p{std::string(fields[2]), std::string(fields[3]), std::string(fields[4])};
                if (!p.version.empty() && encode(p) == text && (stamps || !os::Stat(exe).second)) return p;
            }
        }
    }
    auto q = query();
    if (auto* p = std::get_if<PythonInfo>(&q)) WriteCacheFile(file, encode(*p));
    return q;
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
    auto lines = linesOf(*out);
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
    if (err) return std::format("{} can't be resolved: {}", exe, ErrorMessage(err));
    t.exe = real;
    auto q = cachedQueryPython(t.exe, env, cache_dir, probe, discovered);
    if (auto* e = std::get_if<std::string>(&q)) return *e;
    const PythonInfo& info = std::get<PythonInfo>(q);
    t.version = info.version;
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
        if (filepath::Base(lib).str().starts_with("libpython")) {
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
