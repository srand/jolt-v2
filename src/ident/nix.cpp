#include "ident/nix.hpp"
#include "files/paths.hpp"

#include "ident/run.hpp"

#include "ident/hash.hpp"
#if defined(__linux__)
#include "sandbox/record.hpp"
#endif

#include "files/sys.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <iterator>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <tuple>

namespace jolt::ident {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace syscall = gopp::syscall;

namespace {

constexpr std::string_view storeDir = "/nix/store/";

// p without "." and ".." elements and doubled slashes, as
// std::filesystem::path::lexically_normal gave it: with a trailing slash
// where p ends with one, or with a "." or ".." that leaves one.
std::string normal(std::string_view p) {
    if (p.empty()) return {};
    std::string s = filepath::Clean(p).str();
    const bool trailing = p.ends_with('/') || p.ends_with("/.") || (p.ends_with("/..") && !s.ends_with(".."));
    if (trailing && s != "/" && s != ".") s += '/';
    return s;
}

// b relative to a, or b if it is absolute (std::filesystem::path's /).
std::string under(const std::string& a, const std::string& b) {
    if (filepath::IsAbs(b) || a.empty()) return b;
    return a.ends_with('/') ? a + b : a + "/" + b;
}

// Whether the file exists, following links (std::filesystem::exists).
bool exists(const std::string& p) { return !os::Stat(p).second; }

// The store path a path is in: /nix/store/<hash>-<name>.
std::optional<std::string> storePathOf(const std::string& p) {
    std::string s = normal(p);
    if (!s.starts_with(storeDir)) return std::nullopt;
    auto end = s.find('/', storeDir.size());
    return s.substr(0, end);
}

bool hashChar(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'); }

}  // namespace

bool InNixStore(const std::string& p) { return normal(p).starts_with(storeDir); }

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
        if (exists(r)) query.push_back(r);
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
    const gopp::syscall::WaitStatus ws(static_cast<gopp::uint32>(wait_status));
    std::string how = ws.Exited()     ? std::format("exited with status {}", ws.ExitStatus())
                      : ws.Signaled() ? std::format("was killed by signal {}", ws.Signal().value)
                                      : std::string("failed");
    return first.empty() ? how + " without output" : how + ": " + first;
}

EnvVars ProcessEnvironment() {
    EnvVars env;
    for (const auto& e : os::Environ()) {
        std::string kv = e.str();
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
    // The names to try in each directory: name itself, and on Windows name
    // with each extension of PATHEXT (an extension it has already is tried
    // as it is first, as exec.LookPath does).
    std::vector<std::string> names{name};
#if defined(_WIN32)
    {
        const auto slash = name.find_last_of("/\\");
        const bool hasExt = name.find('.', slash == std::string::npos ? 0 : slash + 1) != std::string::npos;
        if (!hasExt) names.clear();
        std::string exts(os::Getenv("PATHEXT").view());
        if (exts.empty()) exts = ".com;.exe;.bat;.cmd";
        for (std::size_t k = 0; k <= exts.size();) {
            std::size_t semi = exts.find(';', k);
            if (semi == std::string::npos) semi = exts.size();
            std::string e = exts.substr(k, semi - k);
            k = semi + 1;
            if (e.empty()) continue;
            if (e.front() != '.') e.insert(e.begin(), '.');
            for (auto& ch : e) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            names.push_back(name + e);
        }
    }
#endif
    for (std::size_t k = 0; k <= path.size();) {
        std::size_t sep = path.find(gopp::filepath::ListSeparator, k);
        if (sep == std::string::npos) sep = path.size();
        const std::string dir = filepath::FromOS(path.substr(k, sep - k)).str();
        if (sep > k) {
            for (const auto& n : names) {
                std::string cand = under(dir, n);
                if (auto [fi, err] = os::Stat(cand); !err && fi->Mode().IsRegular()) return cand;
            }
        }
        k = sep + 1;
    }
    return std::nullopt;
}

bool NixEnvironment::Holds(std::string_view name) const {
    auto it = std::lower_bound(closure.begin(), closure.end(), name, [](const StorePath& p, std::string_view n) { return p.name < n; });
    return it != closure.end() && it->name == name;
}

std::optional<StorePathFile> NixEnvironment::Identify(const std::string& file) const {
    auto [abs, aerr] = filepath::Abs(file);
    if (aerr) return std::nullopt;
    auto [real, err] = filepath::EvalSymlinks(abs);
    if (err) return std::nullopt;
    std::string s = real.str();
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
        if (exists(r)) out.insert(r);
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
    const std::string file = filepath::Join(cache_dir, "nix-closures", Hex(HashBytes(key))).str();
    if (auto [data, err] = os::ReadFile(file); !err) {
        std::string text(gopp::asStringView(data));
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
    static gopp::sync::Mutex mu;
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
        p.name = filepath::Base(closure.paths[k]).str();
        p.nar_size = closure.sizes[k];
        n.closure.push_back(std::move(p));
    }
    std::sort(n.closure.begin(), n.closure.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    n.identity = NixEnvironmentIdentity(n);
    std::lock_guard g(mu);
    known.emplace(key, n);
    return n;
}

std::string NixShellDumpFile(const std::string& cache_dir, const std::string& derivation) {
    return filepath::Join(cache_dir, "nix-shells", Hex(HashBytes(derivation))).str();
}

namespace {

// A Nix program of the client, run in the workspace root with the client's
// environment: its stdout, or why it failed (ExitReason, from its stderr,
// or its stdout if it printed nothing there).
StoreResult runNix(const std::string& exe, std::vector<std::string> args, const NixShell& shell) {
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
    args.insert(args.begin(), exe);
    StoreResult r;
    r.out = Output(args, o);
    if (!r.out) r.reason = ExitReason(status, err.find_first_not_of(" \t\r\n") != std::string::npos ? err : failed);
    return r;
}

constexpr std::string_view dumpHeader = "jolt nix-shell dump 1\n";

// The variables kept for a derivation path, if the file holds them.
std::optional<EnvVars> readDump(const std::string& file, const std::string& derivation) {
    auto [data, err] = os::ReadFile(file);
    if (err) return std::nullopt;
    std::string_view text = gopp::asStringView(data);
    std::string head = std::string(dumpHeader) + derivation + '\0';
    if (!text.starts_with(head)) return std::nullopt;
    return ParseNulEnvironment(text.substr(head.size()));
}

// Keeps the variables for a derivation path: written to a file of its own
// and renamed, so that a build never reads half of one. A failure to write
// it only means that the next build dumps the shell again.
void writeDump(const std::string& file, const std::string& derivation, const EnvVars& vars) {
    (void)os::MkdirAll(filepath::Dir(file), 0777);
    static std::atomic<unsigned> serial{0};
    const std::string tmp = file + std::format(".tmp-{}-{}", os::Getpid(), serial++);
    std::string content = std::string(dumpHeader) + derivation + '\0' + FormatNulEnvironment(vars);
    if (os::WriteFile(tmp, content, 0666)) {
        (void)os::Remove(tmp);
        return;
    }
    if (os::Rename(tmp, file)) (void)os::Remove(tmp);
}

}  // namespace

bool NixSessionVariable(std::string_view name) {
    static const std::set<std::string, std::less<>> names = {
        "PWD",     "OLDPWD",          "SHLVL", "_",      "DISPLAY", "WAYLAND_DISPLAY", "WINDOWID", "GPG_TTY", "DBUS_SESSION_BUS_ADDRESS",
        "XDG_RUNTIME_DIR",
        // Set by nix-shell for each session.
        "NIX_BUILD_TOP", "TMPDIR", "TEMPDIR", "TMP", "TEMP",
        // Set by systemd for each unit or scope (S34).
        "INVOCATION_ID", "JOURNAL_STREAM"};
    return names.contains(name) || name.starts_with("TERM") || name.starts_with("SSH_") || name.starts_with("XDG_SESSION_");
}

namespace {

// The client's environment as it is compared: without the variables that
// change with the terminal, login or nix-shell session, sorted.
EnvVars comparedEnvironment(const EnvVars& client) {
    EnvVars out;
    for (const auto& kv : client) {
        if (!NixSessionVariable(kv.first)) out.push_back(kv);
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

std::string NixDerivationDir(const std::string& cache_dir, const std::string& file) {
    return filepath::Join(cache_dir, "nix-derivations", Hex(HashBytes(file))).str();
}

std::string NixDerivationFile(const std::string& cache_dir, const std::string& file, const EnvVars& client) {
    return filepath::Join(NixDerivationDir(cache_dir, file), Hex(HashBytes(FormatNulEnvironment(comparedEnvironment(client))))).str();
}

namespace {

#if defined(__linux__)
// ---- DIST-005 rule 2: the derivation path, kept with what its evaluation
// depended on (Linux)

constexpr std::string_view keptHeader = "jolt nix-instantiate 2\n";

std::string escapeField(std::string_view s) {
    std::string o;
    for (char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '\t') o += "\\t";
        else if (c == '\n') o += "\\n";
        else o += c;
    }
    return o;
}

std::optional<std::string> unescapeField(std::string_view s) {
    std::string o;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\') {
            o += s[i];
            continue;
        }
        if (++i == s.size()) return std::nullopt;
        if (s[i] == '\\') o += '\\';
        else if (s[i] == 't') o += '\t';
        else if (s[i] == 'n') o += '\n';
        else return std::nullopt;
    }
    return o;
}

// What a path is now, following a final symbolic link if follow, as it is
// kept and compared (DIST-005 rule 2): a file's, or a listed directory's,
// is "<inode> <size> <modification time in ns>"; that of a directory that
// was only passed through or examined, whose entries weren't listed, is
// "dir <inode>", so that creating or removing an entry in it, which
// changes its size and modification time, doesn't count; and "absent" if
// it isn't there, or "error <errno>" if it can't be examined.
struct PathState {
    std::string full;  // as a file's or a listed directory's
    std::string dir;   // as a directory's that wasn't listed; full if it isn't a directory
    const std::string& as(bool listed) const { return listed ? full : dir; }
};

PathState examine(const std::string& p, bool follow) {
    files::Stat_t st;
    gopp::error err = follow ? files::Stat(p, &st) : files::Lstat(p, &st);
    PathState s;
    if (!err) {
        s.full = std::format("{} {} {}", st.Ino, st.Size, st.Mtim.Nano());
        s.dir = (st.Mode & syscall::S_IFMT_) == syscall::S_IFDIR_ ? std::format("dir {}", st.Ino) : s.full;
        return s;
    }
    if (gopp::errors::Is(err, syscall::ENOENT_) || gopp::errors::Is(err, syscall::ENOTDIR_)) {
        s.full = "absent";
    } else {
        const auto* e = gopp::errors::As<syscall::Errno>(err);
        s.full = std::format("error {}", e ? e->Code : -1);
    }
    s.dir = s.full;
    return s;
}

// A path's state as a kept one is: a directory that wasn't listed as
// one ("dir <inode>"), anything else in full.
std::string pathState(const std::string& p, bool follow, const std::string& kept) {
    return examine(p, follow).as(!kept.starts_with("dir "));
}

std::string describeState(const std::string& state) {
    if (state == "absent") return "absent";
    if (state.starts_with("error ")) return "can't be examined";
    if (state.starts_with("dir ")) return "a directory";
    return "there";
}

// Whether a path the evaluation used is recorded: not those in /nix/store,
// which never change, nor those of /proc, /sys and /dev, whose inode
// numbers and times are those of the process or boot that looks.
bool recordedPath(std::string_view p) {
    for (std::string_view d : {"/nix/store", "/proc", "/sys", "/dev"}) {
        if (p == d || (p.starts_with(d) && p.size() > d.size() && p[d.size()] == '/')) return false;
    }
    return true;
}

struct KeptDerivation {
    struct Path {
        std::string path;
        bool follow = true;
        std::string state;
    };
    std::string file;        // the shell file, absolute
    std::string derivation;  // what nix-instantiate printed
    std::string program;     // the nix-instantiate of PATH, links followed
    std::string program_state;
    EnvVars env;             // comparedEnvironment
    std::vector<Path> paths;
};

// nix-instantiate as PATH finds it (exe), with its links followed, and its
// state.
std::pair<std::string, std::string> programOf(const std::string& exe) {
    auto [real, err] = filepath::EvalSymlinks(exe);
    std::string p = err ? exe : real.str();
    return {p, examine(p, true).full};
}

std::string formatKept(const KeptDerivation& k) {
    std::string out(keptHeader);
    out += "file\t" + escapeField(k.file) + "\n";
    out += "derivation\t" + escapeField(k.derivation) + "\n";
    out += "program\t" + escapeField(k.program) + "\t" + k.program_state + "\n";
    for (const auto& [name, v] : k.env) out += "env\t" + escapeField(name) + "\t" + escapeField(v) + "\n";
    for (const auto& p : k.paths) out += std::string("path\t") + (p.follow ? "1" : "0") + "\t" + escapeField(p.path) + "\t" + p.state + "\n";
    out += "end\n";
    return out;
}

std::optional<KeptDerivation> parseKept(std::string_view text) {
    if (!text.starts_with(keptHeader)) return std::nullopt;
    text.remove_prefix(keptHeader.size());
    KeptDerivation k;
    bool ended = false, hasFile = false, hasDrv = false, hasProgram = false;
    while (!text.empty()) {
        if (ended) return std::nullopt;
        std::size_t nl = text.find('\n');
        if (nl == std::string_view::npos) return std::nullopt;  // cut short
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl + 1);
        std::vector<std::string_view> f;
        for (std::size_t a = 0;;) {
            std::size_t t = line.find('\t', a);
            f.push_back(line.substr(a, t == std::string_view::npos ? std::string_view::npos : t - a));
            if (t == std::string_view::npos) break;
            a = t + 1;
        }
        if (f[0] == "end" && f.size() == 1) {
            ended = true;
        } else if (f[0] == "file" && f.size() == 2) {
            auto v = unescapeField(f[1]);
            if (!v) return std::nullopt;
            k.file = *v;
            hasFile = true;
        } else if (f[0] == "derivation" && f.size() == 2) {
            auto v = unescapeField(f[1]);
            if (!v || v->empty()) return std::nullopt;
            k.derivation = *v;
            hasDrv = true;
        } else if (f[0] == "program" && f.size() == 3) {
            auto v = unescapeField(f[1]);
            if (!v) return std::nullopt;
            k.program = *v;
            k.program_state = std::string(f[2]);
            hasProgram = true;
        } else if (f[0] == "env" && f.size() == 3) {
            auto name = unescapeField(f[1]);
            auto v = unescapeField(f[2]);
            if (!name || !v) return std::nullopt;
            k.env.emplace_back(*name, *v);
        } else if (f[0] == "path" && f.size() == 4 && (f[1] == "0" || f[1] == "1")) {
            auto v = unescapeField(f[2]);
            if (!v) return std::nullopt;
            k.paths.push_back({*v, f[1] == "1", std::string(f[3])});
        } else {
            return std::nullopt;
        }
    }
    if (!ended || !hasFile || !hasDrv || !hasProgram) return std::nullopt;
    return k;
}

// Why the kept derivation path can't be used for file, with the
// nix-instantiate of PATH exe and the client's environment; nothing if it
// can (DIST-005 rule 2).
std::optional<std::string> staleness(const KeptDerivation& k, const std::string& file, const std::string& exe, const EnvVars& client) {
    if (k.file != file) return std::format("it was kept for {}", k.file);
    EnvVars env = comparedEnvironment(client);
    if (env != k.env) {
        // The first variable that differs, by name.
        std::map<std::string, std::string> was(k.env.begin(), k.env.end()), now(env.begin(), env.end());
        for (const auto& [name, v] : now) {
            auto it = was.find(name);
            if (it == was.end()) return std::format("the environment variable {} was set", name);
            if (it->second != v) return std::format("the environment variable {} changed", name);
        }
        for (const auto& [name, v] : was) {
            if (!now.contains(name)) return std::format("the environment variable {} was unset", name);
        }
        return std::string("the environment changed");
    }
    auto [program, state] = programOf(exe);
    if (program != k.program) return std::format("nix-instantiate is now {}, was {}", program, k.program);
    if (state != k.program_state) return std::format("{} changed", program);
    if (examine(k.derivation, true).full == "absent") return std::format("the derivation {} no longer exists", k.derivation);
    for (const auto& p : k.paths) {
        std::string now = pathState(p.path, p.follow, p.state);
        if (now == p.state) continue;
        if (p.state == "absent" || now == "absent" || now.starts_with("error ") || p.state.starts_with("error ") ||
            p.state.starts_with("dir ") != now.starts_with("dir ")) {
            return std::format("{} was {} and is now {}", p.path, describeState(p.state), describeState(now));
        }
        return std::format("{} changed", p.path);
    }
    return std::nullopt;
}

// The paths an evaluation used, as the recorder reports them: each one's
// state when it was first used, while its call waited.
//
// A directory counts as listed when a process of the evaluation read its
// entries: a getdents64 (or getdents) call on a descriptor of it, which
// the recorder names by the directory's path with its symbolic links
// resolved (seccomp::PathUse::lists). Opening a directory, even with
// O_DIRECTORY, isn't listing it: a program may open one only to resolve
// paths from it. Every other directory the evaluation named in a call
// (stat, lstat, access, open, chdir...) it only passed through or
// examined, and is kept by its inode number and as a directory; the
// directories a path it named passes through are examined again as that
// path is resolved again when the kept entry is checked.
class Reads {
public:
    void Add(const jolt::sandbox::seccomp::PathUse& u) {
        if (!recordedPath(u.path)) return;
        auto [it, fresh] = seen_.try_emplace(std::pair{u.path, u.follow});
        if (fresh) {
            it->second.state = examine(u.path, u.follow);
            order_.push_back(it->first);
        }
        if (u.changes) it->second.changes = true;
        if (u.lists) it->second.listed = true;
    }

    // The paths with their states, once the evaluation has ended; or why
    // they can't be kept: a path that it read that changed meanwhile, which
    // it may have seen either way. What it created, wrote, removed or
    // renamed itself (a cache of Nix's, a temporary file), and a directory
    // whose entries it created, removed or renamed, are its own outputs
    // rather than what it depended on, and other Nix commands write them
    // too: they aren't kept.
    std::variant<std::vector<KeptDerivation::Path>, std::string> Finish() const {
        std::set<std::string> changed, changedDirs;
        for (const auto& [key, e] : seen_) {
            if (!e.changes) continue;
            changed.insert(key.first);
            changedDirs.insert(filepath::Dir(key.first).str());
        }
        std::vector<KeptDerivation::Path> out;
        for (const auto& key : order_) {
            if (changed.contains(key.first) || changedDirs.contains(key.first)) continue;
            const auto& e = seen_.at(key);
            const std::string& was = e.state.as(e.listed);
            std::string now = examine(key.first, key.second).as(e.listed);
            if (now != was) return std::format("{} changed while nix-instantiate ran", key.first);
            out.push_back({key.first, key.second, now});
        }
        return out;
    }

private:
    struct Entry {
        PathState state;
        bool changes = false;
        bool listed = false;
    };
    std::map<std::pair<std::string, bool>, Entry> seen_;
    std::vector<std::pair<std::string, bool>> order_;
};

// The kept entries of a shell file, one per environment (DIST-005 rule 2):
// an entry's modification time is when it was last used, which this sets
// to now when it is used or written, through the clock rather than the
// file system's coarser timestamps.
void markUsed(const std::string& entry) {
    const auto now = gopp::time::Now();
    (void)os::Chtimes(entry, now, now);
}

// Keeps content as entry, written to a file of its own and renamed over
// it (WriteCacheFile), so that concurrent builds never read half of one;
// then, beyond NixDerivationsPerShell entries for the shell file, removes
// the least recently used. Two builds that do this at once may remove one
// more than needed, which only means that a build runs nix-instantiate
// again. A failure to write it only means that the next build runs
// nix-instantiate again.
void keepEntry(const std::string& entry, const std::string& content) {
    const std::string dir = filepath::Dir(entry).str();
    if (os::MkdirAll(dir, 0777)) {
        // An entry of an earlier Jolt, which kept one file per shell file
        // where its entries' directory is now.
        if (auto [fi, err] = os::Lstat(dir); !err && !fi->IsDir()) (void)os::Remove(dir);
        if (os::MkdirAll(dir, 0777)) return;
    }
    if (!WriteCacheFile(entry, content)) return;
    markUsed(entry);
    auto [entries, err] = os::ReadDir(dir);
    if (err) return;
    std::vector<std::pair<gopp::int64, std::string>> kept;  // last use, name
    for (const auto& e : entries) {
        std::string name = e->Name().str();
        if (name.find(".tmp-") != std::string::npos || e->IsDir()) continue;  // another build's, being written
        auto [fi, ierr] = e->Info();
        if (ierr) continue;
        kept.emplace_back(fi->ModTime().UnixNano(), filepath::Join(dir, name).str());
    }
    if (kept.size() <= NixDerivationsPerShell) return;
    std::sort(kept.begin(), kept.end());
    for (std::size_t k = 0; k < kept.size() - NixDerivationsPerShell; ++k) {
        if (kept[k].second != entry) (void)os::Remove(kept[k].second);
    }
}

#endif  // __linux__

// nix-instantiate <file>: the derivation path it prints, or why it failed.
// On Linux, the derivation path kept for file is used instead while what
// its evaluation depended on is as it was (DIST-005 rule 2); otherwise
// nix-instantiate runs, recorded, and what it gives is kept.
std::variant<std::string, StoreResult> instantiate(const NixShell& shell, const std::string& file, const std::string& exe) {
    [[maybe_unused]] auto debug = [&](const std::string& line) {
        if (shell.debug) shell.debug(line);
    };
    auto derivationOf = [](std::string out) {
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
        return out;
    };
#if defined(__linux__)
    // The entry kept for this environment.
    const std::string kept = shell.cache_dir.empty() ? std::string() : NixDerivationFile(shell.cache_dir, file, shell.client);
    if (!kept.empty() && !shell.reevaluate) {
        std::optional<KeptDerivation> k;
        if (auto [data, err] = os::ReadFile(kept); !err) k = parseKept(gopp::asStringView(data));
        if (!k) {
            debug(std::format("nix-instantiate {}: no derivation path is kept for it in this environment", file));
        } else if (auto why = staleness(*k, file, exe, shell.client)) {
            debug(std::format("nix-instantiate {} runs again: {}", file, *why));
        } else {
            markUsed(kept);
            debug(std::format("nix-instantiate {}: the kept derivation path {} is used ({} paths unchanged)", file, k->derivation,
                              k->paths.size()));
            return k->derivation;
        }
    } else if (shell.reevaluate) {
        debug(std::format("nix-instantiate {} runs again: --probe-toolchains", file));
    }
    if (shell.ran) shell.ran();
    Reads reads;
    auto run = jolt::sandbox::RunRecording(exe, {file}, shell.root, shell.client,
                                           [&](const jolt::sandbox::seccomp::PathUse& u) { reads.Add(u); });
    if (!run.recorded && run.status == -1 && !run.out) {
        // It couldn't be started that way: as on other systems.
        debug(std::format("nix-instantiate {} couldn't be recorded ({}): it runs unrecorded", file, run.why));
        if (!kept.empty()) (void)os::Remove(kept);
        auto drv = runNix(exe, {file}, shell);
        if (!drv.out) return drv;
        return derivationOf(*drv.out);
    }
    if (!run.out) {
        StoreResult r;
        r.reason = ExitReason(run.status, run.err.find_first_not_of(" \t\r\n") != std::string::npos ? run.err : run.failed);
        return r;
    }
    std::string derivation = derivationOf(*run.out);
    if (!run.recorded) {
        debug(std::format("nix-instantiate {}: its reads couldn't be recorded ({}): it runs again on every build", file, run.why));
        if (!kept.empty()) (void)os::Remove(kept);
    } else if (!kept.empty() && !derivation.empty()) {
        auto paths = reads.Finish();
        if (auto* why = std::get_if<std::string>(&paths)) {
            debug(std::format("nix-instantiate {}: {} is not kept: {}", file, derivation, *why));
            (void)os::Remove(kept);
        } else {
            KeptDerivation k;
            k.file = file;
            k.derivation = derivation;
            std::tie(k.program, k.program_state) = programOf(exe);
            k.env = comparedEnvironment(shell.client);
            k.paths = std::move(std::get<std::vector<KeptDerivation::Path>>(paths));
            keepEntry(kept, formatKept(k));
            debug(std::format("nix-instantiate {}: {} is kept with {} paths its evaluation used", file, derivation, k.paths.size()));
        }
    }
    return derivation;
#else
    // On macOS and Windows nix-instantiate runs on every build.
    if (shell.ran) shell.ran();
    auto drv = runNix(exe, {file}, shell);
    if (!drv.out) return drv;
    return derivationOf(*drv.out);
#endif
}

}  // namespace

std::variant<NixEnvironment, std::string> DiscoverNixEnvironment(const NixShell& shell) {
    std::string what = std::format("the Nix shell \"{}\" of jolt.workspace", shell.file);
    const std::string file = normal(under(shell.root, shell.file));
    if (auto [fi, err] = os::Stat(file); err || !fi->Mode().IsRegular()) return std::format("{} doesn't exist: there is no file {}", what, file);
    // The client's Nix programs, all of them before any runs.
    std::string path = EnvValue(shell.client, "PATH").value_or("");
    std::map<std::string, std::string> exe;
    for (const char* p : {"nix-instantiate", "nix-shell", "nix-store"}) {
        auto found = FindOnPath(p, path);
        if (!found) return std::format("{} needs {}, which wasn't found on PATH", what, p);
        exe[p] = *found;
    }
    // The shell's derivation path names the dump.
    auto drv = instantiate(shell, file, exe["nix-instantiate"]);
    if (auto* failed = std::get_if<StoreResult>(&drv)) return std::format("{}: nix-instantiate {}", what, failed->reason);
    std::string derivation = std::get<std::string>(drv);
    if (derivation.empty()) return std::format("{}: nix-instantiate printed no derivation path", what);
    const std::string dump = NixShellDumpFile(shell.cache_dir, derivation);
    auto vars = readDump(dump, derivation);
    if (!vars) {
        if (shell.ran) shell.ran();
        auto out = runNix(exe["nix-shell"], {"--pure", file, "--run", "env -0"}, shell);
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
    for (const auto& p : nix.store_paths) e.String(filepath::Base(p).str());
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
    auto [in, err] = os::Open(file);
    if (err) return std::nullopt;
    NarHasher h;
    std::uint64_t size = 0;
    std::vector<gopp::byte> buf(std::size_t(1) << 16);
    for (;;) {
        auto [n, rerr] = in->Read(buf);
        if (n > 0) {
            h.Write(std::string_view(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n)));
            size += static_cast<std::uint64_t>(n);
        }
        if (rerr == gopp::io::EOF_) break;
        if (rerr) return std::nullopt;
    }
    return std::pair{h.Final(), size};
}

}  // namespace jolt::ident
