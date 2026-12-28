#include "dist/worker_config.hpp"
#include "dsl/config_file.hpp"
#include "files/paths.hpp"

#include "download/credentials.hpp"

#include <gopp/os.hpp>

#include <charconv>
#include <climits>
#include <cstring>
#include <format>

namespace jolt::dist {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

constexpr std::string_view Settings =
    "scheduler, cache, ca, token_file, cache_dir, cache_size, cpus, memory_threshold, id, toolchain { kind, driver }, nix_caches, "
    "nix_store_size, devices { <name> = \"<path>\" }, secrets_dir and credentials { ... }";

class Loader : dsl::ConfigFile {
public:
    using ConfigFile::ConfigFile;

    WorkerFileConfig Load() {
        WorkerFileConfig c;
        int credentialsLine = 0;
        for (const auto& s : block("worker").body->stmts) {
            if (s.kind == dsl::Stmt::Kind::block && s.keyword == "toolchain" && !s.label) {
                if (!c.toolchains) c.toolchains.emplace();
                c.toolchains->push_back(toolchain(s));
                continue;
            }
            // The credentials of the downloads it performs (DOWNLOAD-003 rule 1).
            if (s.kind == dsl::Stmt::Kind::block && s.keyword == "credentials") {
                if (credentialsLine) fail(s.pos, std::format("the worker block has more than one credentials block; the first is on line {}", credentialsLine));
                credentialsLine = s.pos.line;
                auto cr = download::LoadCredentials(f_.path, s);
                if (auto* err = std::get_if<dsl::Error>(&cr)) throw Fail{*err};
                c.credentials = std::get<std::vector<download::Credential>>(std::move(cr));
                continue;
            }
            // The devices it offers its jobs (SANDBOX-006).
            if (s.kind == dsl::Stmt::Kind::block && s.keyword == "devices" && !s.label) {
#if defined(_WIN32)
                // No devices on Windows (SANDBOX-006 rule 7).
                fail(s.pos, "the devices block: Windows machines offer no devices");
#endif
                for (const auto& d : s.body->stmts) {
                    if (d.kind != dsl::Stmt::Kind::assign || d.target.size() != 1 || d.op != "=") {
                        fail(d.pos, "a devices block holds <name> = \"<path>\" lines, as board1 = \"/dev/ttyUSB0\"");
                    }
                    if (c.devices.contains(d.target[0])) fail(d.pos, std::format("the device {} is declared twice", d.target[0]));
                    c.devices[d.target[0]] = path(d);
                }
                continue;
            }
            const std::string& key = setting(s, "worker", Settings);
            if (key == "scheduler") {
                c.scheduler = url(s);
            } else if (key == "cache") {
                c.cache = url(s);
            } else if (key == "ca") {
                c.ca = path(s);
            } else if (key == "token_file") {
                c.token_file = path(s);
            } else if (key == "cache_dir") {
                c.cache_dir = path(s);
            } else if (key == "cache_size") {
                c.cache_size = size(s);
            } else if (key == "cpus") {
                dsl::Value v = eval(*s.value, dsl::ValueType::Of(dsl::ValueType::Kind::integer));
                if (v.i < 1 || v.i > INT_MAX) fail(s.value->pos, "cpus must be 1 or more");
                c.cpus = static_cast<int>(v.i);
            } else if (key == "memory_threshold") {
                c.memory_threshold = size(s);
            } else if (key == "id") {
                c.id = string(s);
            } else if (key == "nix_caches") {
                dsl::Value v = eval(*s.value, dsl::ValueType::ListOf(dsl::ValueType::Of(dsl::ValueType::Kind::string)));
                for (const auto& item : v.items) {
                    // A Nix binary cache url (DIST-002): https, or a
                    // file:// cache on the worker's own file system,
                    // which crosses no network.
                    bool file = item.IsPlainString() && item.Plain().starts_with("file:///");
                    if (!item.IsPlainString() || (!IsHttpsUrl(item.Plain()) && !file)) {
                        fail(s.value->pos,
                             std::format("nix_caches: \"{}\" isn't an https url (https://<host>[:<port>]) or a file:// url (file:///<dir>)", item.String()));
                    }
                    c.nix_caches.push_back(item.Plain());
                }
            } else if (key == "nix_store_size") {
                c.nix_store_size = size(s);
            } else if (key == "secrets_dir") {
                c.secrets_dir = path(s);  // SANDBOX-007
            } else {
                unknown(s, "worker", Settings);
            }
        }
        return c;
    }

private:
    std::string url(const dsl::Stmt& s) const {
        std::string u = string(s);
        if (!IsHttpsUrl(u)) {
            fail(s.value->pos, std::format("{}: the url \"{}\" isn't https: https is required (https://<host>[:<port>])", s.target[0], u));
        }
        return u;
    }

    ConfiguredToolchain toolchain(const dsl::Stmt& b) const {
        ConfiguredToolchain t;
        for (const auto& s : b.body->stmts) {
            if (s.kind != dsl::Stmt::Kind::assign || s.target.size() != 1 || s.op != "=") {
                fail(s.pos, "a toolchain block holds kind and driver");
            }
            if (s.target[0] == "kind") {
                t.kind = string(s);
                if (t.kind != "gcc" && t.kind != "clang" && t.kind != "msvc" && t.kind != "go" && t.kind != "rust" && t.kind != "zig" &&
                    t.kind != "python" && t.kind != "perl" && t.kind != "java" && t.kind != "dotnet" && t.kind != "node") {
                    fail(s.value->pos, std::format("toolchain kind \"{}\" isn't gcc, clang, msvc, go, rust, zig, python, perl, java, dotnet or node", t.kind));
                }
            } else if (s.target[0] == "driver") {
                t.driver = path(s);
            } else {
                fail(s.pos, std::format("unknown setting \"{}\"; a toolchain block holds kind and driver", s.target[0]));
            }
        }
        if (t.kind.empty()) fail(b.pos, "the toolchain block has no kind");
        if (t.driver.empty()) fail(b.pos, "the toolchain block has no driver");
        return t;
    }
};

}  // namespace

bool IsHttpsUrl(std::string_view url) {
    if (!url.starts_with("https://")) return false;
    std::string_view rest = url.substr(8);
    while (rest.ends_with('/')) rest.remove_suffix(1);
    return !rest.empty() && rest.find('/') == std::string_view::npos;
}

std::string DefaultWorkerConfig() {
#ifdef _WIN32
    auto [pd, ok] = os::LookupEnv("ProgramData");
    return filepath::Join(filepath::FromOS(ok && !pd.empty() ? pd.view() : "C:\\ProgramData"), "jolt", "worker.conf").str();
#else
    return "/etc/jolt/worker.conf";
#endif
}

std::variant<WorkerFileConfig, std::string> LoadWorkerConfig(const std::string& file) {
    return dsl::LoadConfigFile<Loader>(file);
}

std::optional<std::string> CheckWorkerConfig(const WorkerFileConfig& c, const std::string& file, bool have_env_token) {
    for (const auto& [name, url] : {std::pair<std::string_view, const std::string&>{"scheduler", c.scheduler}, {"cache", c.cache}}) {
        if (url.empty()) return std::format("{}: {} is missing: set {} to the {}'s https url", file, name, name, name == "cache" ? "shared cache" : "scheduler");
        if (!IsHttpsUrl(url)) {
            return std::format("{}: {}: the url \"{}\" isn't https: https is required (https://<host>[:<port>])", file, name, url);
        }
    }
    if (!have_env_token && !c.token_file) {
        return std::format("{}: token_file is missing: set token_file to the file that holds the worker token, or set JOLT_TOKEN", file);
    }
    return std::nullopt;
}

}  // namespace jolt::dist
