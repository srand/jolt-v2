// Jolt's .NET helper (DOTNET-003): this executable started as jolt-dotnet
// in a dotnet.compile or dotnet.bin job's sandbox.
//
//   jolt-dotnet csc --dotnet=<dotnet> --root=<dotnet root> --sdk=<version>
//               --tfm=<target framework> --packages=<dir> --list=<file>
//               --args=<file> --tmp=<dir>
//
// finds the targeting pack's reference assemblies and analyzers in the
// dotnet root, and the compile assets and analyzers of the packages the
// list names in the packages directory, writes them with the job's
// arguments into a response file and runs csc.dll with dotnet.
//
//   jolt-dotnet bin --name=<name> --tfm=<target framework> --os=<os>
//               --out=<dir> --packages=<dir> --list=<file>
//               --assembly=<dll> --pdb=<pdb> [--ref=<task>=<dll>...]
//
// lays out a framework-dependent program in <out>: lib/<name>/ with the
// assemblies, the packages' runtime assets and the runtime configuration,
// and the launcher <name> (<name>.cmd for windows), which finds them in
// ../lib/<name>/ relative to itself once its task's bin and lib artifacts
// are placed side by side (DOTNET-003 rule 6, DSL-037 rule 10).
#include "dotnet/nuget.hpp"
#include "dotnet/primitives.hpp"
#include "files/paths.hpp"

#include "ident/run.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace jolt::dotnet {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

int exitCode(int status) {
    if (status == -1) return 127;
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(status));
    if (ws.Exited()) return ws.ExitStatus();
    return 128 + (ws.Signaled() ? static_cast<int>(ws.Signal().value) : 0);
}

int fail(const std::string& message) {
    (void)gos::Stderr.WriteString(message + "\n");
    return 1;
}

std::optional<std::string> readFile(const std::string& p) {
    auto [data, err] = gos::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(data));
}

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k < text.size();) {
        std::size_t nl = text.find('\n', k);
        std::string l = text.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? text.size() : nl + 1;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (!l.empty()) out.push_back(l);
    }
    return out;
}

std::vector<std::string> dirsIn(const std::string& dir) {
    std::vector<std::string> out;
    auto [entries, err] = gos::ReadDir(dir);
    if (err) return out;
    for (const auto& e : entries) {
        if (e->IsDir()) out.push_back(e->Name().str());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The .dll files directly in dir, sorted, as absolute paths.
std::vector<std::string> dllsIn(const std::string& dir) {
    std::vector<std::string> out;
    auto [entries, err] = gos::ReadDir(dir);
    if (err) return out;
    for (const auto& e : entries) {
        std::string n = e->Name().str();
        if (!e->IsDir() && Lower(n).ends_with(".dll")) out.push_back(filepath::Join(dir, n).str());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The files below dir, relative to it.
void walk(const std::string& dir, const std::string& rel, std::vector<std::string>& out) {
    auto [entries, err] = gos::ReadDir(rel.empty() ? dir : filepath::Join(dir, rel).str());
    if (err) return;
    for (const auto& e : entries) {
        std::string n = rel.empty() ? e->Name().str() : rel + "/" + e->Name().str();
        if (e->IsDir()) walk(dir, n, out);
        else out.push_back(n);
    }
}

// Versions of directory names, highest first: 8.0.11 after 8.0.2.
bool versionLess(const std::string& a, const std::string& b) {
    auto va = ParseVersion(a), vb = ParseVersion(b);
    if (va && vb) return Compare(*va, *vb) < 0;
    return a < b;
}

// The targeting pack's directory for the target framework: the highest
// version of Microsoft.NETCore.App.Ref of its major and minor that has
// ref/<tfm>.
std::optional<std::string> targetingPack(const std::string& root, const std::string& tfm) {
    const std::string packs = filepath::Join(root, "packs", "Microsoft.NETCore.App.Ref").str();
    const std::string prefix = tfm.substr(3) + ".";
    std::optional<std::string> best;
    for (const auto& v : dirsIn(packs)) {
        if (!v.starts_with(prefix) || dirsIn(filepath::Join(packs, v, "ref").str()).empty()) continue;
        if (!best || versionLess(*best, v)) best = v;
    }
    if (!best) return std::nullopt;
    return filepath::Join(packs, *best).str();
}

struct Package {
    std::string key;  // <id>/<version>, lower case
    std::string dir;
    std::vector<std::string> entries;
};

std::vector<Package> packagesOf(const std::string& packages, const std::string& list) {
    std::vector<Package> out;
    if (packages.empty()) return out;
    auto text = readFile(list);
    if (!text) return out;
    for (const auto& l : lines(*text)) {
        // <id>/<version> and the package's sha512, which only the job's
        // fingerprint needs.
        Package p;
        p.key = l.substr(0, l.find(' '));
        p.dir = filepath::Join(packages, p.key).str();
        walk(p.dir, "", p.entries);
        std::sort(p.entries.begin(), p.entries.end());
        out.push_back(std::move(p));
    }
    return out;
}

struct Options {
    std::string mode;
    std::map<std::string, std::string> values;
    std::vector<std::pair<std::string, std::string>> refs;  // task, dll
};

int csc(const Options& o) {
    auto value = [&](const char* k) {
        auto it = o.values.find(k);
        return it == o.values.end() ? std::string() : it->second;
    };
    const std::string root = value("root"), tfm = value("tfm"), tmp = value("tmp");
    // csc.dll of the SDK, or of the one SDK of a root that a task provides.
    std::string sdk = value("sdk");
    if (sdk.empty() || gos::Stat(filepath::Join(root, "sdk", sdk, "Roslyn", "bincore", "csc.dll").str()).second) {
        auto sdks = dirsIn(filepath::Join(root, "sdk").str());
        if (sdks.empty()) return fail(std::format("the dotnet root {} holds no SDK", root));
        std::sort(sdks.begin(), sdks.end(), versionLess);
        sdk = sdks.back();
    }
    const std::string cscDll = filepath::Join(root, "sdk", sdk, "Roslyn", "bincore", "csc.dll").str();
    auto pack = targetingPack(root, tfm);
    if (!pack) return fail(std::format("the dotnet root {} has no targeting pack Microsoft.NETCore.App.Ref for {}", root, tfm));
    std::vector<std::string> args;
    std::set<std::string> seen;
    auto add = [&](const std::string& prefix, const std::string& file) {
        if (seen.insert(prefix + file).second) args.push_back(prefix + file);
    };
    // The reference assemblies of the target framework, and the targeting
    // pack's analyzers and source generators (rules 4 and 5).
    for (const auto& d : dllsIn(filepath::Join(*pack, "ref", tfm).str())) add("-reference:", d);
    for (const auto& d : dllsIn(filepath::Join(*pack, "analyzers", "dotnet", "cs").str())) add("-analyzer:", d);
    // The packages' compile assets (ref/ for the nearest framework, or lib/
    // without a ref/ folder) and analyzers.
    const Framework target = ParseFramework(tfm);
    for (const auto& p : packagesOf(value("packages"), value("list"))) {
        const bool hasRef = std::any_of(p.entries.begin(), p.entries.end(), [](const std::string& e) { return Lower(e).starts_with("ref/"); });
        if (auto assets = AssetsFor(p.entries, hasRef ? "ref" : "lib", target)) {
            for (const auto& a : *assets) add("-reference:", filepath::Join(p.dir, a).str());
        }
        const bool cs = std::any_of(p.entries.begin(), p.entries.end(), [](const std::string& e) { return Lower(e).starts_with("analyzers/dotnet/cs/"); });
        const std::string prefix = cs ? "analyzers/dotnet/cs/" : "analyzers/dotnet/";
        for (const auto& e : p.entries) {
            const std::string l = Lower(e);
            if (l.starts_with(prefix) && l.ends_with(".dll") && e.substr(prefix.size()).find('/') == std::string::npos) {
                add("-analyzer:", filepath::Join(p.dir, e).str());
            }
        }
    }
    auto own = readFile(value("args"));
    if (!own) return fail(std::format("can't read {}", value("args")));
    for (const auto& l : lines(*own)) args.push_back(l);
    const std::string rsp = filepath::Join(tmp, "jolt-dotnet-csc.rsp").str();
    if (gos::WriteFile(rsp, ResponseFile(args), 0666)) return fail(std::format("can't write {}", rsp));
    ident::OutputOptions opts;
    opts.env = {{"DOTNET_CLI_TELEMETRY_OPTOUT", "1"}, {"DOTNET_NOLOGO", "1"}};
    // What csc prints goes to the helper's stdout and stderr, each to the
    // stream it printed it to, directly (ENGINE-006 rules 7 and 28).
    opts.pass_stdout = true;
    opts.pass_stderr = true;
    opts.pass_only = true;
    int status = -1;
    opts.wait_status = &status;
    (void)ident::Output({value("dotnet"), cscDll, "-noconfig", "-nologo", "@" + rsp}, opts);
    return exitCode(status);
}

int bin(const Options& o) {
    auto value = [&](const char* k) {
        auto it = o.values.find(k);
        return it == o.values.end() ? std::string() : it->second;
    };
    const std::string name = value("name"), out = value("out"), tfm = value("tfm");
    const std::string lib = filepath::Join(out, "lib", name).str();
    const std::string libDir = "lib/" + name + "/";
    if (gos::MkdirAll(lib, 0777)) return fail(std::format("can't make {}", lib));
    std::map<std::string, std::string> owner;  // lower-case file name -> who put it there
    auto copy = [&](const std::string& from, const std::string& who) -> std::optional<std::string> {
        const std::string file = filepath::Base(from).str();
        auto [it, added] = owner.emplace(Lower(file), who);
        if (!added) return std::format("{} and {} both have {} for {}", it->second, who, file, libDir);
        auto data = readFile(from);
        if (!data) return std::format("can't read {}", from);
        if (gos::WriteFile(filepath::Join(lib, file).str(), *data, 0666)) return std::format("can't write {}{}", libDir, file);
        return std::nullopt;
    };
    if (auto e = copy(value("assembly"), std::format("the task's assembly"))) return fail(*e);
    if (auto e = copy(value("pdb"), std::format("the task's assembly"))) return fail(*e);
    for (const auto& [task, dll] : o.refs) {
        if (auto e = copy(dll, std::format("the task \"{}\"", task))) return fail(*e);
    }
    // The runtime assets of the packages: lib/ for the nearest framework.
    const Framework target = ParseFramework(tfm);
    for (const auto& p : packagesOf(value("packages"), value("list"))) {
        auto assets = AssetsFor(p.entries, "lib", target);
        if (!assets) continue;
        for (const auto& a : *assets) {
            if (auto e = copy(filepath::Join(p.dir, a).str(), std::format("the package {}", p.key))) return fail(*e);
        }
    }
    const std::string config = filepath::Join(lib, name + ".runtimeconfig.json").str();
    if (gos::WriteFile(config, RuntimeConfig(tfm), 0666)) return fail(std::format("can't write {}", config));
    const bool windows = value("os") == "windows";
    const std::string launcher = filepath::Join(out, windows ? name + ".cmd" : name).str();
    if (gos::WriteFile(launcher, Launcher(name, windows), 0777)) return fail(std::format("can't write {}", launcher));
    (void)gos::Chmod(launcher, 0755);
    return 0;
}

}  // namespace

std::optional<int> ProgramMain(int argc, char** argv) {
    if (argc < 2 || filepath::Base(argv[0]) != "jolt-dotnet") return std::nullopt;
    Options o;
    o.mode = argv[1];
    for (int k = 2; k < argc; ++k) {
        std::string a = argv[k];
        if (!a.starts_with("--")) return fail(std::format("jolt-dotnet: unexpected argument {}", a));
        auto eq = a.find('=');
        std::string key = a.substr(2, eq == std::string::npos ? std::string::npos : eq - 2);
        std::string v = eq == std::string::npos ? std::string() : a.substr(eq + 1);
        if (key == "ref") {
            auto at = v.find('=');
            if (at == std::string::npos) return fail(std::format("jolt-dotnet: --ref takes <task>=<dll>, not {}", v));
            o.refs.emplace_back(v.substr(0, at), v.substr(at + 1));
            continue;
        }
        o.values[key] = v;
    }
    if (o.mode == "csc") return csc(o);
    if (o.mode == "bin") return bin(o);
    return fail(std::format("jolt-dotnet: unknown mode \"{}\"", o.mode));
}

}  // namespace jolt::dotnet
