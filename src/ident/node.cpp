#include "ident/node.hpp"
#include "files/paths.hpp"

#include "ident/hash.hpp"
#include "ident/run.hpp"
#include "ident/tree.hpp"

#include <gopp/os.hpp>

#include <algorithm>
#include <format>

namespace jolt::ident {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace os = gopp::os;

namespace {

constexpr std::string_view nodeHeader = "jolt node toolchain 1";

bool exists(const std::string& p) { return !os::Stat(p).second; }

std::vector<std::string> nodeVariables() {
    std::vector<std::string> out = {"NODE_OPTIONS", "NODE_PATH", "NODE_EXTRA_CA_CERTS"};
    for (const auto& kv : os::Environ()) {
        std::string s = kv.str();
        std::string name = s.substr(0, s.find('='));
        if (NodeEnvironmentVariable(name) && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    }
    return out;
}

std::variant<std::string, std::string> queryNode(const std::string& node, const EnvOverlay& env) {
    using R = std::variant<std::string, std::string>;
    CountToolchainDiscovery();
    OutputOptions o;
    o.env = env;
    o.unset = nodeVariables();
    o.with_stderr = true;
    std::string failed;
    o.failed_output = &failed;
    auto out = Output({node, "--version"}, o);
    if (!out) {
        std::string first = failed.substr(0, failed.find('\n'));
        return R(std::in_place_index<1>, std::format("{} --version failed{}", node, first.empty() ? std::string() : ": " + first));
    }
    auto v = NodeVersion(*out);
    if (!v) return R(std::in_place_index<1>, std::format("{} --version printed \"{}\", not a version", node, *out));
    return R(std::in_place_index<0>, *v);
}

// queryNode, kept in dir between runs (IDENT-003), as java's answer is.
std::variant<std::string, std::string> cachedQueryNode(const std::string& node, const EnvOverlay& env, const std::string& dir, bool probe, bool* ran) {
    auto query = [&] {
        if (ran) *ran = true;
        return queryNode(node, env);
    };
    const std::string program = ProgramStamp();
    if (dir.empty() || program.empty()) return query();
    const std::string key = std::format("{}\nnode\n{}\n", program, node) + DiscoveryEnvironmentKey(&env, NodeEnvironmentVariable);
    const std::string file = filepath::Join(dir, "toolchain-specs", Hex(HashBytes(key))).str();
    std::optional<std::string> stamps;
    if (!InNixStore(node) || !PathInStore(DiscoveryPath(&env))) stamps = DiscoveryFileStamp(node);
    auto encode = [&](const std::string& version) {
        std::string out;
        for (std::string_view f : {nodeHeader, std::string_view(Hex(HashBytes(key))), std::string_view(version)}) {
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
                std::string v(fields[2]);
                if (!v.empty() && encode(v) == text && (stamps || exists(node))) return std::variant<std::string, std::string>(std::in_place_index<0>, v);
            }
        }
    }
    auto q = query();
    if (q.index() == 0) WriteCacheFile(file, encode(std::get<0>(q)));
    return q;
}

}  // namespace

std::optional<std::string> NodeVersion(const std::string& output) {
    std::string line = output.substr(0, output.find('\n'));
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.size() < 2 || line[0] != 'v' || line[1] < '0' || line[1] > '9') return std::nullopt;
    std::string v = line.substr(1);
    if (v.find(' ') != std::string::npos) return std::nullopt;
    return v;
}

bool NodeEnvironmentVariable(std::string_view name) {
    if (name == "NODE_OPTIONS" || name == "NODE_PATH" || name == "NODE_EXTRA_CA_CERTS") return true;
    if (name.size() > 11 && (name.substr(0, 11) == "npm_config_" || name.substr(0, 11) == "NPM_CONFIG_")) return true;
    return false;
}

std::variant<Digest, std::string> NodeIdentity(const std::string& version, const std::string& node, const std::string& npm, const std::string& prefix,
                                               WorkspaceIndex& index, std::vector<std::string>* dirs) {
    auto nodeHash = index.Hash(node);
    if (!nodeHash) return std::format("the node toolchain's node {} can't be read", node);
    Hasher h;
    Encoder e(h);
    e.Field("node-toolchain");
    e.String("node");
    e.String(version);
    e.Bytes(*nodeHash);
    // npm's package directory, and include/node if there is one.
    auto npmId = TreeIdentity(npm, index, dirs, "the node toolchain", "npm's package directory", [](Encoder& x) { x.Field("npm"); });
    if (auto* err = std::get_if<std::string>(&npmId)) return *err;
    e.Bytes(std::get<Digest>(npmId));
    const std::string include = filepath::Join(prefix, "include", "node").str();
    if (exists(include)) {
        auto incId = TreeIdentity(include, index, dirs, "the node toolchain", "include/node", [](Encoder& x) { x.Field("node-headers"); });
        if (auto* err = std::get_if<std::string>(&incId)) return *err;
        e.Bytes(std::get<Digest>(incId));
    } else {
        e.String("");
    }
    if (dirs) dirs->push_back(node);
    return h.Final();
}

Digest NodeNixIdentity(const std::string& version, const std::vector<std::string>& store_paths) {
    std::vector<std::string> names;
    for (const auto& p : store_paths) names.push_back(filepath::Base(p).str());
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    Hasher h;
    Encoder e(h);
    e.Field("nix-node-toolchain");
    e.String("node");
    e.String(version);
    e.List(names.size());
    for (const auto& n : names) e.String(n);
    return h.Final();
}

std::variant<std::string, std::string> NpmPackageDir(const std::string& npm_exe, const std::string& prefix) {
    using R = std::variant<std::string, std::string>;
    auto isNpm = [](const std::string& dir) { return exists(filepath::Join(dir, "package.json").str()) && exists(filepath::Join(dir, "bin", "npm-cli.js").str()); };
    if (!npm_exe.empty()) {
        auto [real, err] = CanonicalPath(npm_exe);
        if (!err) {
            // bin/npm-cli.js of the package, or bin/npm.
            const std::string dir = filepath::Dir(filepath::Dir(real).str()).str();
            if (isNpm(dir)) return R(std::in_place_index<0>, dir);
        }
    }
    const std::string lib = filepath::Join(prefix, "lib", "node_modules", "npm").str();
    if (isNpm(lib)) {
        auto [real, err] = CanonicalPath(lib);
        return R(std::in_place_index<0>, err ? lib : real);
    }
    return R(std::in_place_index<1>, std::format("npm's package directory, with its package.json and bin/npm-cli.js, isn't where {} leads nor at {}",
                                                 npm_exe.empty() ? std::string("npm") : npm_exe, lib));
}

std::variant<NodeToolchain, std::string> DiscoverNode(const std::string& node_exe, const std::string& npm_exe, WorkspaceIndex& index,
                                                      const std::string& cache_dir, const EnvOverlay& env, const std::string& nix_store_path, bool probe,
                                                      bool* discovered) {
    NodeToolchain t;
    auto [real, err] = CanonicalPath(node_exe);
    if (err) return std::format("{} can't be resolved: {}", node_exe, ErrorMessage(err));
    t.node = real;
    t.prefix = filepath::Dir(filepath::Dir(t.node).str()).str();
    auto npm = NpmPackageDir(npm_exe, t.prefix);
    if (auto* e = std::get_if<1>(&npm)) return *e;
    t.npm = std::get<0>(npm);
    auto q = cachedQueryNode(t.node, env, cache_dir, probe, discovered);
    if (q.index() == 1) return std::get<1>(q);
    t.version = std::get<0>(q);
    const std::string include = filepath::Join(t.prefix, "include", "node").str();
    if (InNixStore(t.node) && InNixStore(t.npm)) {
        for (const auto& f : {t.node, filepath::Join(t.npm, "package.json").str()}) {
            auto closure = StoreClosureOf(f, "the node toolchain", cache_dir, nix_store_path);
            if (auto* e = std::get_if<std::string>(&closure)) return *e;
            for (const auto& p : std::get<std::vector<std::string>>(closure)) {
                if (std::find(t.store_paths.begin(), t.store_paths.end(), p) == t.store_paths.end()) t.store_paths.push_back(p);
            }
        }
        t.identity = NodeNixIdentity(t.version, t.store_paths);
        t.dirs = {t.node, t.npm};
        if (exists(include)) t.dirs.push_back(include);
        return t;
    }
    auto id = NodeIdentity(t.version, t.node, t.npm, t.prefix, index, &t.dirs);
    if (auto* e = std::get_if<std::string>(&id)) return *e;
    t.identity = std::get<Digest>(id);
    // The shared libraries node loads, which jobs read (SANDBOX-001 rule
    // 3): a distribution's node, such as Ubuntu's, is a small program that
    // loads libnode. Their content is part of the identity (rule 1).
    std::vector<std::string> libs;
    for (const auto& lib : SharedLibraries(t.node)) {
        auto [lreal, lerr] = CanonicalPath(lib);
        const std::string l = lerr ? lib : lreal;
        if (std::find(t.dirs.begin(), t.dirs.end(), lib) == t.dirs.end()) t.dirs.push_back(lib);
        if (l != lib && std::find(t.dirs.begin(), t.dirs.end(), l) == t.dirs.end()) t.dirs.push_back(l);
        if (std::find(libs.begin(), libs.end(), l) == libs.end()) libs.push_back(l);
    }
    if (!libs.empty()) {
        std::sort(libs.begin(), libs.end());
        Hasher h;
        Encoder e(h);
        e.Field("node-toolchain-libraries");
        e.Bytes(t.identity);
        e.List(libs.size());
        for (const auto& l : libs) {
            auto hash = index.Hash(l);
            if (!hash) return std::format("the node toolchain's library {} can't be read", l);
            e.String(l);
            e.Bytes(*hash);
        }
        t.identity = h.Final();
    }
    return t;
}

}  // namespace jolt::ident
