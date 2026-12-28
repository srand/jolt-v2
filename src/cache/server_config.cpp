#include "cache/server_config.hpp"

#include "cache/shared_store.hpp"

#include "dsl/config_file.hpp"

#include <gopp/path/filepath.hpp>

#include <charconv>
#include <format>

namespace jolt::cache {

namespace {

constexpr std::string_view Settings = "listen, storage, certificate, key, token_store, size_limit and min_free";

class Loader : dsl::ConfigFile {
public:
    using ConfigFile::ConfigFile;

    ServerConfig Load() {
        ServerConfig c;
        for (const auto& s : block("cache").body->stmts) {
            const std::string& key = setting(s, "cache", Settings);
            if (key == "listen") {
                c.listen = string(s);
            } else if (key == "storage") {
                c.storage = path(s);
            } else if (key == "certificate") {
                c.certificate = path(s);
            } else if (key == "key") {
                c.key = path(s);
            } else if (key == "token_store") {
                c.token_store = path(s);
            } else if (key == "size_limit") {
                dsl::Value v = eval(*s.value, dsl::ValueType::Of(dsl::ValueType::Kind::size));
                if (v.i <= 0) fail(s.value->pos, "size_limit must be more than 0 B");
                c.size_limit = static_cast<std::uint64_t>(v.i);
            } else if (key == "min_free") {
                // 0 B keeps no minimum of free space (CACHE-002 rule 15).
                dsl::Value v = eval(*s.value, dsl::ValueType::Of(dsl::ValueType::Kind::size));
                if (v.i < 0) fail(s.value->pos, "min_free can't be negative");
                c.min_free = static_cast<std::uint64_t>(v.i);
            } else {
                unknown(s, "cache", Settings);
            }
        }
        return c;
    }
};

}  // namespace

std::string ServerConfig::TokenStore() const { return token_store ? *token_store : gopp::filepath::Join(storage, "token-store").str(); }

std::variant<ServerConfig, std::string> LoadServerConfig(const std::string& file) {
    return dsl::LoadConfigFile<Loader>(file);
}

std::optional<std::string> CheckServerConfig(const ServerConfig& c, const std::string& file) {
    if (!c.certificate && !c.key) {
        return std::format("{}: the certificate and key are missing: set certificate and key to the PEM files of the "
                           "server's certificate chain and private key",
                           file);
    }
    if (!c.certificate) return std::format("{}: the certificate is missing: set certificate to the PEM file of the server's certificate chain", file);
    if (!c.key) return std::format("{}: the key is missing: set key to the PEM file of the server's private key", file);
    return std::nullopt;
}

std::optional<std::string> CheckMinFree(const ServerConfig& c, std::string_view source) {
    if (!c.min_free) return std::nullopt;
    std::optional<std::uint64_t> size = c.fs_size ? c.fs_size() : FileSystemSize(c.storage);
    if (!size || *c.min_free < *size) return std::nullopt;
    return std::format("{}: min_free {} is not less than the size of the file system that holds the storage directory {}, {}: "
                       "set min_free to less than {}, or to 0 B to keep no minimum free space",
                       source, FormatSize(*c.min_free), c.storage, FormatSize(*size), FormatSize(*size));
}

std::string FormatSize(std::uint64_t bytes) {
    constexpr std::string_view units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    int u = 0;
    while (u < 4 && bytes != 0 && bytes % (1ull << (10 * (u + 1))) == 0) ++u;
    if (u > 0 || bytes < 1024) return std::format("{} {}", bytes >> (10 * u), units[u]);
    double v = static_cast<double>(bytes);
    while (v >= 1024 && u < 4) {
        v /= 1024;
        ++u;
    }
    return std::format("{:.1f} {} ({} B)", v, units[u], bytes);
}

std::optional<std::uint64_t> ParseSize(std::string_view s, bool zero) {
    std::uint64_t n = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc() || p == s.data()) return std::nullopt;
    std::string_view unit = s.substr(static_cast<std::size_t>(p - s.data()));
    while (unit.starts_with(' ')) unit.remove_prefix(1);
    std::uint64_t factor = 0;
    if (unit.empty() || unit == "B") factor = 1;
    else if (unit == "KiB") factor = 1ull << 10;
    else if (unit == "MiB") factor = 1ull << 20;
    else if (unit == "GiB") factor = 1ull << 30;
    else if (unit == "TiB") factor = 1ull << 40;
    else return std::nullopt;
    if ((n == 0 && !zero) || n > UINT64_MAX / factor) return std::nullopt;
    return n * factor;
}

}  // namespace jolt::cache
