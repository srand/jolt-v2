#include "ident/nix.hpp"

#include "ident/run.hpp"

#include "ident/hash.hpp"

#include <gopp/crypto/sha256.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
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

bool InNixStore(const std::string& p) { return fs::path(p).lexically_normal().string().starts_with(storeDir); }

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

std::optional<std::string> FindOnPath(const std::string& name, const std::string& path) {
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

std::optional<StorePathFile> NixEnvironment::Identify(const std::string& file) const {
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

bool PureShellVariable(std::string_view name) {
    static const std::set<std::string, std::less<>> names = {"HOME", "USER",  "LOGNAME",         "DISPLAY", "TERM", "IN_NIX_SHELL", "NIX_SHELL_PRESERVE_PROMPT",
                                                             "TZ",   "PAGER", "NIX_BUILD_SHELL", "SHLVL"};
    return names.contains(name);
}

namespace {

// Whether text starts with a variable's name, as a shell writes one, and =.
bool validName(std::string_view text) {
    std::size_t k = 0;
    while (k < text.size() && (text[k] == '_' || std::isalpha(static_cast<unsigned char>(text[k])) ||
                               (k > 0 && std::isdigit(static_cast<unsigned char>(text[k]))))) {
        ++k;
    }
    return k > 0 && k < text.size() && text[k] == '=';
}

}  // namespace

EnvVars ParseNulEnvironment(std::string_view text) {
    EnvVars out;
    bool first = true;
    for (std::size_t k = 0; k < text.size();) {
        std::size_t end = text.find('\0', k);
        if (end == std::string_view::npos) end = text.size();
        std::string_view entry = text.substr(k, end - k);
        k = end + 1;
        auto eq = entry.find('=');
        if (eq == std::string_view::npos) continue;
        if (first) {
            // What was printed before env ran, such as a shellHook's output:
            // the entry starts at its last line that starts with a name and
            // =, or else after the last newline ahead of its first =.
            std::size_t start = std::string_view::npos;
            for (std::size_t at = 0; at < entry.size();) {
                if (validName(entry.substr(at))) start = at;
                auto nl = entry.find('\n', at);
                if (nl == std::string_view::npos) break;
                at = nl + 1;
            }
            if (start == std::string_view::npos) {
                auto nl = entry.substr(0, eq).rfind('\n');
                start = nl == std::string_view::npos ? 0 : nl + 1;
            }
            entry.remove_prefix(start);
            eq = entry.find('=');
            if (eq == std::string_view::npos) continue;
        }
        if (eq == 0) continue;
        first = false;
        out.emplace_back(std::string(entry.substr(0, eq)), std::string(entry.substr(eq + 1)));
    }
    return out;
}

std::string FormatNulEnvironment(const EnvVars& env) {
    std::string out;
    for (const auto& [k, v] : env) {
        out += k;
        out += '=';
        out += v;
        out += '\0';
    }
    return out;
}

EnvVars NixShellVariables(const EnvVars& dumped) {
    std::map<std::string, std::string> kept;
    for (const auto& [k, v] : dumped) {
        if (PureShellVariable(k) || SandboxVariable(k)) continue;
        kept[k] = v;  // the last of a name, as a process's getenv sees it
    }
    return EnvVars(kept.begin(), kept.end());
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

namespace {

constexpr std::string_view closureHeader = "jolt store closure 1\n";

// The roots of a closure that exist: one that doesn't has nothing to read
// (requisites).
std::set<std::string> existingRoots(const std::set<std::string>& roots) {
    std::set<std::string> out;
    for (const auto& r : roots) {
        std::error_code ec;
        if (fs::exists(r, ec)) out.insert(r);
    }
    return out;
}

// A kept closure: the key, a line --, a line per store path with its size
// (or -), and a line end.
std::optional<StoreClosure> parseClosure(std::string_view text, std::string_view key, bool sizes) {
    if (!text.starts_with(key)) return std::nullopt;
    text.remove_prefix(key.size());
    if (!text.starts_with("--\n") || !text.ends_with("end\n")) return std::nullopt;
    text = text.substr(3, text.size() - 3 - 4);
    StoreClosure c;
    while (!text.empty()) {
        auto nl = text.find('\n');
        if (nl == std::string_view::npos) return std::nullopt;
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl + 1);
        auto sp = line.find(' ');
        if (sp == std::string_view::npos) return std::nullopt;
        std::string_view path = line.substr(0, sp), size = line.substr(sp + 1);
        if (!path.starts_with(storeDir) || path.size() == storeDir.size()) return std::nullopt;
        if (!c.paths.empty() && !(c.paths.back() < path)) return std::nullopt;  // sorted, each once
        c.paths.emplace_back(path);
        if (!sizes) {
            if (size != "-") return std::nullopt;
            continue;
        }
        std::uint64_t n = 0;
        if (size.empty() || size.size() > 20) return std::nullopt;
        for (char ch : size) {
            if (ch < '0' || ch > '9') return std::nullopt;
            n = n * 10 + static_cast<std::uint64_t>(ch - '0');
        }
        c.sizes.push_back(n);
    }
    return c;
}

}  // namespace

std::variant<StoreClosure, std::string> CachedStoreClosure(const std::string& cache_dir, const std::set<std::string>& roots, bool sizes,
                                                           const std::function<std::variant<StoreClosure, std::string>()>& query) {
    std::string stamp = ProgramStamp();
    if (cache_dir.empty() || roots.empty() || stamp.empty()) return query();
    std::string key = std::string(closureHeader) + stamp + "\n" + (sizes ? "sizes\n" : "paths\n");
    for (const auto& r : roots) key += r + "\n";
    fs::path file = fs::path(cache_dir) / "nix-closures" / Hex(HashBytes(key));
    if (std::ifstream f(file, std::ios::binary); f) {
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (auto c = parseClosure(text, key, sizes)) return *c;
    }
    auto got = query();
    auto* c = std::get_if<StoreClosure>(&got);
    if (!c || (sizes && c->sizes.size() != c->paths.size()) || (!sizes && !c->sizes.empty())) return got;
    std::string text = key + "--\n";
    for (std::size_t k = 0; k < c->paths.size(); ++k) text += c->paths[k] + " " + (sizes ? std::to_string(c->sizes[k]) : "-") + "\n";
    text += "end\n";
    // Only a closure as parseClosure reads it back: sorted, each once.
    if (parseClosure(text, key, sizes) == *c) WriteCacheFile(file, text);
    return got;
}

std::variant<NixEnvironment, std::string> NixEnvironmentOf(EnvVars variables, const EnvVars& client, const std::string& os, const std::string& arch,
                                                           const std::string& what, const std::string& cache_dir) {
    NixEnvironment n;
    n.variables = std::move(variables);
    std::sort(n.variables.begin(), n.variables.end());
    n.os = os;
    n.arch = arch;
    // nix-store, on the client's PATH: without it, or if it fails, the
    // build fails before it starts, and never runs without its Nix
    // environment (DIST-005).
    auto exe = FindOnPath("nix-store", EnvValue(client, "PATH").value_or(""));
    if (!exe) return std::format("{} needs nix-store, which wasn't found on PATH", what);
    // Once per process for the same variables: every build of a test
    // program, or of jolt lsp, has the same environment.
    std::string key = os + "/" + arch + "\n" + *exe + "\n";
    for (const auto& [k, v] : n.variables) key += k + "=" + v + '\0';
    static std::mutex mu;
    static std::map<std::string, NixEnvironment> known;
    {
        std::lock_guard g(mu);
        if (auto it = known.find(key); it != known.end()) return it->second;
    }
    std::set<std::string> roots;
    for (const auto& [k, v] : n.variables) {
        for (const auto& p : StorePathsIn(v)) roots.insert(p);
    }
    roots = existingRoots(roots);
    auto got = CachedStoreClosure(cache_dir, roots, true, [&]() -> std::variant<StoreClosure, std::string> {
        auto found = requisites(*exe, roots);
        if (auto* why = std::get_if<std::string>(&found)) return std::format("{} needs nix-store --query --requisites, which {}", what, *why);
        StoreClosure c;
        c.paths = std::move(std::get<std::vector<std::string>>(found));
        if (c.paths.empty()) return c;
        std::vector<std::string> query = {"--query", "--size"};
        query.insert(query.end(), c.paths.begin(), c.paths.end());
        auto sizes = nixStore(*exe, query);
        if (!sizes.out) return std::format("{} needs nix-store --query --size, which {}", what, sizes.reason);
        auto ls = lines(*sizes.out);
        if (ls.size() != c.paths.size()) {
            return std::format("nix-store --query --size gave {} sizes for the {} store paths of {}", ls.size(), c.paths.size(), what);
        }
        for (std::size_t k = 0; k < c.paths.size(); ++k) {
            try {
                c.sizes.push_back(std::stoull(ls[k]));
            } catch (...) {
                return std::format("nix-store --query --size gave \"{}\" for {}", ls[k], c.paths[k]);
            }
        }
        return c;
    });
    if (auto* e = std::get_if<std::string>(&got)) return *e;
    const auto& closure = std::get<StoreClosure>(got);
    for (std::size_t k = 0; k < closure.paths.size() && k < closure.sizes.size(); ++k) {
        NixEnvironment::StorePath p;
        p.name = fs::path(closure.paths[k]).filename().string();
        p.nar_size = closure.sizes[k];
        n.closure.push_back(std::move(p));
    }
    std::sort(n.closure.begin(), n.closure.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    n.identity = NixEnvironmentIdentity(n);
    std::lock_guard g(mu);
    known.emplace(key, n);
    return n;
}

std::string NixShellDumpFile(const std::string& cache_dir, const std::string& derivation) { return fs::path(cache_dir) / "nix-shells" / Hex(HashBytes(derivation)); }

namespace {

// A Nix program of the client, run in the workspace root with the client's
// environment: its stdout, or why it failed (ExitReason, from its stderr,
// or its stdout if it printed nothing there).
StoreResult runNix(const fs::path& exe, std::vector<std::string> args, const NixShell& shell) {
    OutputOptions o;
    o.dir = shell.root;
    o.env = shell.client;
    o.only_env = true;
    o.with_stderr = false;
    std::string err, failed;
    int status = -1;
    o.stderr_text = &err;
    o.failed_output = &failed;
    o.wait_status = &status;
    args.insert(args.begin(), exe.string());
    StoreResult r;
    r.out = Output(args, o);
    if (!r.out) r.reason = ExitReason(status, err.find_first_not_of(" \t\r\n") != std::string::npos ? err : failed);
    return r;
}

constexpr std::string_view dumpHeader = "jolt nix-shell dump 1\n";

// The variables kept for a derivation path, if the file holds them.
std::optional<EnvVars> readDump(const fs::path& file, const std::string& derivation) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return std::nullopt;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::string head = std::string(dumpHeader) + derivation + '\0';
    if (!text.starts_with(head)) return std::nullopt;
    return ParseNulEnvironment(std::string_view(text).substr(head.size()));
}

// Keeps the variables for a derivation path: written to a file of its own
// and renamed, so that a build never reads half of one. A failure to write
// it only means that the next build dumps the shell again.
void writeDump(const fs::path& file, const std::string& derivation, const EnvVars& vars) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    static std::atomic<unsigned> serial{0};
    fs::path tmp = file;
    tmp += std::format(".tmp-{}-{}", ::getpid(), serial++);
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << dumpHeader << derivation << '\0' << FormatNulEnvironment(vars);
        f.close();
        if (!f) {
            fs::remove(tmp, ec);
            return;
        }
    }
    fs::rename(tmp, file, ec);
    if (ec) fs::remove(tmp, ec);
}

}  // namespace

std::variant<NixEnvironment, std::string> DiscoverNixEnvironment(const NixShell& shell) {
    std::string what = std::format("the Nix shell \"{}\" of jolt.workspace", shell.file);
    fs::path file = (fs::path(shell.root) / shell.file).lexically_normal();
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) return std::format("{} doesn't exist: there is no file {}", what, file.string());
    // The client's Nix programs, all of them before any runs.
    std::string path = EnvValue(shell.client, "PATH").value_or("");
    std::map<std::string, fs::path> exe;
    for (const char* p : {"nix-instantiate", "nix-shell", "nix-store"}) {
        auto found = FindOnPath(p, path);
        if (!found) return std::format("{} needs {}, which wasn't found on PATH", what, p);
        exe[p] = *found;
    }
    // The shell's derivation path names the dump.
    auto drv = runNix(exe["nix-instantiate"], {file.string()}, shell);
    if (!drv.out) return std::format("{}: nix-instantiate {}", what, drv.reason);
    std::string derivation = *drv.out;
    while (!derivation.empty() && (derivation.back() == '\n' || derivation.back() == '\r' || derivation.back() == ' ')) derivation.pop_back();
    if (derivation.empty()) return std::format("{}: nix-instantiate printed no derivation path", what);
    fs::path dump = NixShellDumpFile(shell.cache_dir, derivation);
    auto vars = readDump(dump, derivation);
    if (!vars) {
        auto out = runNix(exe["nix-shell"], {"--pure", file.string(), "--run", "env -0"}, shell);
        if (!out.out) return std::format("{}: nix-shell {}", what, out.reason);
        vars = NixShellVariables(ParseNulEnvironment(*out.out));
        writeDump(dump, derivation, *vars);
    }
    return NixEnvironmentOf(std::move(*vars), shell.client, shell.os, shell.arch, what, shell.cache_dir);
}

std::variant<NixToolchain, std::string> DiscoverNixToolchain(const ToolchainSpec& spec, const std::string& cache_dir) {
    return DiscoverNixToolchain(spec, ProcessEnvironment(), cache_dir);
}

std::variant<NixToolchain, std::string> DiscoverNixToolchain(const ToolchainSpec& spec, const EnvVars& env, const std::string& cache_dir) {
    NixToolchain nix;
    nix.vars = NixVariables(env);
    std::set<std::string> roots;
    for (const auto& p : {spec.cc, spec.cxx, spec.ar}) {
        if (auto s = storePathOf(p)) roots.insert(*s);
    }
    for (const auto& [k, v] : nix.vars) {
        for (const auto& s : StorePathsIn(v)) roots.insert(s);
    }
    roots = existingRoots(roots);
    auto paths = CachedStoreClosure(cache_dir, roots, false, [&]() -> std::variant<StoreClosure, std::string> {
        auto found = requisites("nix-store", roots);
        if (auto* why = std::get_if<std::string>(&found)) {
            return std::format("the Nix toolchain {} needs nix-store --query --requisites for its store paths, which {}", spec.cxx, *why);
        }
        return StoreClosure{std::move(std::get<std::vector<std::string>>(found)), {}};
    });
    if (auto* e = std::get_if<std::string>(&paths)) return *e;
    const auto& got = std::get<StoreClosure>(paths).paths;
    nix.store_paths.assign(got.begin(), got.end());
    return nix;
}

std::variant<std::vector<std::string>, std::string> StoreClosureOf(const std::string& file, const std::string& what, const std::string& cache_dir,
                                                                 const std::string& nix_store_path) {
    std::set<std::string> roots;
    if (auto s = storePathOf(file)) roots.insert(*s);
    roots = existingRoots(roots);
    std::string exe = "nix-store";
    if (!nix_store_path.empty()) {
        if (auto found = FindOnPath("nix-store", nix_store_path)) exe = *found;
    }
    auto paths = CachedStoreClosure(cache_dir, roots, false, [&]() -> std::variant<StoreClosure, std::string> {
        auto found = requisites(exe, roots);
        if (auto* why = std::get_if<std::string>(&found)) {
            return std::format("{} {} needs nix-store --query --requisites for its store paths, which {}", what, file, *why);
        }
        return StoreClosure{std::move(std::get<std::vector<std::string>>(found)), {}};
    });
    if (auto* e = std::get_if<std::string>(&paths)) return *e;
    const auto& got = std::get<StoreClosure>(paths).paths;
    return std::vector<std::string>(got.begin(), got.end());
}

Digest NixToolchainIdentity(const ToolchainSpec& spec, const NixToolchain& nix) {
    Hasher h;
    Encoder e(h);
    e.Field("nix-toolchain");
    e.String(spec.kind);
    e.String(spec.version);
    e.List(nix.store_paths.size());
    for (const auto& p : nix.store_paths) e.String(fs::path(p).filename().string());
    e.List(nix.vars.size());
    for (const auto& [k, v] : nix.vars) {
        e.String(k);
        e.String(v);
    }
    return h.Final();
}

std::vector<std::string> NixLibraryDirs(const NixToolchain& nix) {
    std::vector<std::string> out;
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

std::string NixBase32(std::string_view bytes) {
    static constexpr std::string_view chars = "0123456789abcdfghijklmnpqrsvwxyz";
    if (bytes.empty()) return {};
    const std::size_t len = (bytes.size() * 8 - 1) / 5 + 1;
    std::string out;
    out.reserve(len);
    for (std::size_t n = len; n-- > 0;) {
        std::size_t b = n * 5, i = b / 8, j = b % 8;
        unsigned c = static_cast<unsigned char>(bytes[i]) >> j;
        if (i + 1 < bytes.size()) c |= static_cast<unsigned>(static_cast<unsigned char>(bytes[i + 1])) << (8 - j);
        out += chars[c & 0x1f];
    }
    return out;
}

struct NarHasher::Impl {
    gopp::ptr<gopp::hash::Hash> h = gopp::sha256::New();
};

NarHasher::NarHasher() : impl_(std::make_unique<Impl>()) {}
NarHasher::~NarHasher() = default;

void NarHasher::Write(std::string_view data) {
    (void)impl_->h->Write(std::span<const gopp::byte>(reinterpret_cast<const gopp::byte*>(data.data()), data.size()));
}

std::string NarHasher::Final() {
    auto sum = impl_->h->Sum(gopp::slice<gopp::byte>());
    return "sha256:" + NixBase32(std::string_view(reinterpret_cast<const char*>(sum.data()), sum.size()));
}

std::optional<std::pair<std::string, std::uint64_t>> NarHashOfFile(const std::string& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    NarHasher h;
    std::uint64_t size = 0;
    std::string buf(std::size_t(1) << 16, '\0');
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        auto n = static_cast<std::size_t>(in.gcount());
        if (n == 0) break;
        h.Write(std::string_view(buf.data(), n));
        size += n;
    }
    if (in.bad()) return std::nullopt;
    return std::pair{h.Final(), size};
}

}  // namespace jolt::ident
