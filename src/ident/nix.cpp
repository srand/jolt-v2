#include "ident/nix.hpp"

#include "ident/run.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <mutex>
#include <set>

#include <sys/wait.h>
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

namespace {

// nix-store (exe) with args: its output, or why it failed (ExitReason).
struct StoreResult {
    std::optional<std::string> out;
    std::string reason;
};

// nix-store with args, and where the Nix daemon can't be reached, such as
// in a sandboxed job, with the store's database read directly, read-only.
// If both fail, the reason is the first one's.
StoreResult nixStore(const std::string& exe, const std::vector<std::string>& args) {
    auto attempt = [&](const std::vector<std::string>& extra, const std::vector<std::pair<std::string, std::string>>& env) {
        OutputOptions o;
        o.with_stderr = false;
        o.env = env;
        std::string err, failed;
        int status = -1;
        o.stderr_text = &err;
        o.failed_output = &failed;
        o.wait_status = &status;
        std::vector<std::string> argv = {exe};
        argv.insert(argv.end(), extra.begin(), extra.end());
        argv.insert(argv.end(), args.begin(), args.end());
        StoreResult r;
        r.out = Output(argv, o);
        if (!r.out) r.reason = ExitReason(status, err.find_first_not_of(" \t\r\n") != std::string::npos ? err : failed);
        return r;
    };
    auto first = attempt({}, {});
    if (first.out) return first;
    auto ro = attempt({"--extra-experimental-features", "read-only-local-store"}, {{"NIX_REMOTE", "local?read-only=true"}});
    if (ro.out) return ro;
    return first;
}

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    std::size_t k = 0;
    while (k < text.size()) {
        std::size_t nl = text.find('\n', k);
        out.push_back(text.substr(k, nl == std::string::npos ? std::string::npos : nl - k));
        k = nl == std::string::npos ? text.size() : nl + 1;
    }
    return out;
}

// The closure of roots, sorted, with nix-store exe; why nix-store failed
// if it does. A store path that isn't in the store, such as the
// nix-shell's own output that its -rpath names, has nothing to read and is
// left out.
std::variant<std::vector<std::string>, std::string> requisites(const std::string& exe, const std::set<std::string>& roots) {
    std::vector<std::string> query = {"--query", "--requisites"};
    for (const auto& r : roots) {
        std::error_code ec;
        if (fs::exists(r, ec)) query.push_back(r);
    }
    if (query.size() == 2) return std::vector<std::string>{};
    auto r = nixStore(exe, query);
    if (!r.out) return r.reason;
    std::set<std::string> paths;
    for (const auto& line : lines(*r.out)) {
        if (line.starts_with(storeDir)) paths.insert(line);
    }
    return std::vector<std::string>(paths.begin(), paths.end());
}

}  // namespace

std::string ExitReason(int wait_status, std::string_view output) {
    if (wait_status == -1) return "couldn't be started";
    std::string first;
    for (std::size_t k = 0; k < output.size();) {
        std::size_t nl = output.find('\n', k);
        std::string_view line = output.substr(k, nl == std::string_view::npos ? std::string_view::npos : nl - k);
        k = nl == std::string_view::npos ? output.size() : nl + 1;
        auto a = line.find_first_not_of(" \t\r");
        if (a == std::string_view::npos) continue;
        auto b = line.find_last_not_of(" \t\r");
        first = std::string(line.substr(a, b - a + 1));
        break;
    }
    std::string how = WIFEXITED(wait_status)     ? std::format("exited with status {}", WEXITSTATUS(wait_status))
                      : WIFSIGNALED(wait_status) ? std::format("was killed by signal {}", WTERMSIG(wait_status))
                                                 : std::string("failed");
    return first.empty() ? how + " without output" : how + ": " + first;
}

EnvVars ProcessEnvironment() {
    EnvVars env;
    for (char** e = environ; e && *e; ++e) {
        std::string kv = *e;
        auto eq = kv.find('=');
        if (eq != std::string::npos) env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    return env;
}

std::optional<std::string> EnvValue(const EnvVars& env, std::string_view name) {
    for (const auto& [k, v] : env) {
        if (k == name) return v;
    }
    return std::nullopt;
}

std::optional<fs::path> FindOnPath(const std::string& name, const std::string& path) {
    for (std::size_t k = 0; k <= path.size();) {
        std::size_t colon = path.find(':', k);
        if (colon == std::string::npos) colon = path.size();
        fs::path cand = fs::path(path.substr(k, colon - k)) / name;
        std::error_code ec;
        if (colon > k && fs::is_regular_file(cand, ec)) return cand;
        k = colon + 1;
    }
    return std::nullopt;
}

bool NixEnvironment::Holds(std::string_view name) const {
    auto it = std::lower_bound(closure.begin(), closure.end(), name, [](const StorePath& p, std::string_view n) { return p.name < n; });
    return it != closure.end() && it->name == name;
}

std::optional<StorePathFile> NixEnvironment::Identify(const fs::path& file) const {
    std::error_code ec;
    fs::path real = fs::canonical(file, ec);
    if (ec) return std::nullopt;
    std::string s = real.string();
    if (!s.starts_with(storeDir)) return std::nullopt;
    auto slash = s.find('/', storeDir.size());
    std::string name = s.substr(storeDir.size(), slash == std::string::npos ? std::string::npos : slash - storeDir.size());
    if (!Holds(name)) return std::nullopt;
    return StorePathFile{name, slash == std::string::npos ? std::string() : s.substr(slash + 1)};
}

bool SandboxVariable(std::string_view name) {
    static const std::set<std::string, std::less<>> names = {"HOME", "USERPROFILE", "TMPDIR", "TEMP",       "TMP",
                                                             "LANG", "TZ",          "USER",   "LOGNAME", "SystemRoot", "NUMBER_OF_PROCESSORS"};
    return names.contains(name);
}

EnvVars NixShellVariables(const EnvVars& env) {
    EnvVars out;
    for (const auto& [k, v] : env) {
        if (SandboxVariable(k)) continue;
        if (k.starts_with("NIX_") || k == "IN_NIX_SHELL" || k == "PATH" || k == "PKG_CONFIG_PATH" || !StorePathsIn(v).empty()) out.emplace_back(k, v);
    }
    std::sort(out.begin(), out.end());
    return out;
}

Digest NixEnvironmentIdentity(const NixEnvironment& n) {
    Hasher h;
    Encoder e(h);
    e.Field("nix-environment");
    e.List(n.closure.size());
    for (const auto& p : n.closure) e.String(p.name);
    e.List(n.variables.size());
    for (const auto& [k, v] : n.variables) {
        e.String(k);
        e.String(v);
    }
    return h.Final();
}

std::variant<std::optional<NixEnvironment>, std::string> DiscoverNixEnvironment(const EnvVars& env, const std::string& os, const std::string& arch) {
    if (!EnvValue(env, "IN_NIX_SHELL")) return std::optional<NixEnvironment>{};
    NixEnvironment n;
    n.variables = NixShellVariables(env);
    n.os = os;
    n.arch = arch;
    // Once per process for the same variables: every build of a test
    // program, or of jolt lsp, runs in the same shell.
    std::string key = os + "/" + arch + "\n";
    for (const auto& [k, v] : n.variables) key += k + "=" + v + "\n";
    static std::mutex mu;
    static std::map<std::string, NixEnvironment> known;
    {
        std::lock_guard g(mu);
        if (auto it = known.find(key); it != known.end()) return std::optional<NixEnvironment>(it->second);
    }
    // nix-store, on the client's PATH: without it, or if it fails, the
    // build fails before it starts, and never runs without its Nix
    // environment (DIST-005).
    auto exe = FindOnPath("nix-store", EnvValue(env, "PATH").value_or(""));
    if (!exe) return std::string("the build's Nix environment (IN_NIX_SHELL is set) needs nix-store, which wasn't found on PATH");
    std::set<std::string> roots;
    for (const auto& [k, v] : n.variables) {
        for (const auto& p : StorePathsIn(v)) roots.insert(p);
    }
    auto found = requisites(exe->string(), roots);
    if (auto* why = std::get_if<std::string>(&found)) {
        return std::format("the build's Nix environment (IN_NIX_SHELL is set) needs nix-store --query --requisites, which {}", *why);
    }
    auto* closure = &std::get<std::vector<std::string>>(found);
    if (!closure->empty()) {
        std::vector<std::string> query = {"--query", "--size"};
        query.insert(query.end(), closure->begin(), closure->end());
        auto sizes = nixStore(exe->string(), query);
        if (!sizes.out) return std::format("the build's Nix environment (IN_NIX_SHELL is set) needs nix-store --query --size, which {}", sizes.reason);
        auto ls = lines(*sizes.out);
        if (ls.size() != closure->size()) {
            return std::format("nix-store --query --size gave {} sizes for the {} store paths of the build's Nix environment", ls.size(), closure->size());
        }
        for (std::size_t k = 0; k < closure->size(); ++k) {
            NixEnvironment::StorePath p;
            p.name = fs::path((*closure)[k]).filename().string();
            try {
                p.nar_size = std::stoull(ls[k]);
            } catch (...) {
                return std::format("nix-store --query --size gave \"{}\" for {}", ls[k], (*closure)[k]);
            }
            n.closure.push_back(std::move(p));
        }
        std::sort(n.closure.begin(), n.closure.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    }
    n.identity = NixEnvironmentIdentity(n);
    std::lock_guard g(mu);
    known.emplace(key, n);
    return std::optional<NixEnvironment>(std::move(n));
}

std::variant<NixToolchain, std::string> DiscoverNixToolchain(const ToolchainSpec& spec) { return DiscoverNixToolchain(spec, ProcessEnvironment()); }

std::variant<NixToolchain, std::string> DiscoverNixToolchain(const ToolchainSpec& spec, const EnvVars& env) {
    NixToolchain nix;
    nix.vars = NixVariables(env);
    std::set<std::string> roots;
    for (const auto& p : {spec.cc, spec.cxx, spec.ar}) {
        if (auto s = storePathOf(p)) roots.insert(*s);
    }
    for (const auto& [k, v] : nix.vars) {
        for (const auto& s : StorePathsIn(v)) roots.insert(s);
    }
    auto paths = requisites("nix-store", roots);
    if (auto* why = std::get_if<std::string>(&paths)) {
        return std::format("the Nix toolchain {} needs nix-store --query --requisites for its store paths, which {}", spec.cxx.string(), *why);
    }
    const auto& got = std::get<std::vector<std::string>>(paths);
    nix.store_paths.assign(got.begin(), got.end());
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
