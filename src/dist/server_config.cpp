#include "dist/server_config.hpp"

#include "dsl/config_file.hpp"

#include <gopp/path/filepath.hpp>

#include <charconv>
#include <climits>
#include <cstring>
#include <format>

namespace jolt::dist {

namespace {

constexpr std::string_view Settings =
    "listen, certificate, key, token_store, retention, worker_timeout, no_worker_wait, max_returns and heartbeat";

class Loader : dsl::ConfigFile {
public:
    using ConfigFile::ConfigFile;

    SchedulerFileConfig Load() {
        SchedulerFileConfig c;
        for (const auto& s : block("scheduler").body->stmts) {
            const std::string& key = setting(s, "scheduler", Settings);
            if (key == "listen") {
                c.listen = string(s);
            } else if (key == "certificate") {
                c.certificate = path(s);
            } else if (key == "key") {
                c.key = path(s);
            } else if (key == "token_store") {
                c.token_store = path(s);
            } else if (key == "retention") {
                c.cluster.retention = duration(s);
            } else if (key == "worker_timeout") {
                c.cluster.worker_timeout = duration(s);
            } else if (key == "no_worker_wait") {
                c.cluster.no_worker_wait = duration(s);
            } else if (key == "heartbeat") {
                c.cluster.heartbeat_interval = duration(s);
            } else if (key == "max_returns") {
                dsl::Value v = eval(*s.value, dsl::ValueType::Of(dsl::ValueType::Kind::integer));
                if (v.i < 0 || v.i > INT_MAX) fail(s.value->pos, "max_returns must be 0 or more");
                c.cluster.max_returns = static_cast<int>(v.i);
            } else {
                unknown(s, "scheduler", Settings);
            }
        }
        return c;
    }
};

}  // namespace

std::variant<SchedulerFileConfig, std::string> LoadSchedulerConfig(const std::string& file) {
    return dsl::LoadConfigFile<Loader>(file);
}

std::optional<std::string> CheckSchedulerConfig(const SchedulerFileConfig& c, const std::string& file) {
    if (!c.certificate && !c.key) {
        return std::format("{}: the certificate and key are missing: set certificate and key to the PEM files of the "
                           "scheduler's certificate chain and private key",
                           file);
    }
    if (!c.certificate) {
        return std::format("{}: the certificate is missing: set certificate to the PEM file of the scheduler's certificate chain",
                           file);
    }
    if (!c.key) return std::format("{}: the key is missing: set key to the PEM file of the scheduler's private key", file);
    return std::nullopt;
}

std::optional<std::chrono::seconds> ParseDuration(std::string_view s) {
    std::int64_t n = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc() || p == s.data() || n <= 0) return std::nullopt;
    std::string_view unit = s.substr(static_cast<std::size_t>(p - s.data()));
    while (unit.starts_with(' ')) unit.remove_prefix(1);
    std::int64_t factor = 0;
    if (unit == "s") factor = 1;
    else if (unit == "min") factor = 60;
    else if (unit == "h") factor = 3600;
    else return std::nullopt;
    if (n > INT64_MAX / factor) return std::nullopt;
    return std::chrono::seconds(n * factor);
}

}  // namespace jolt::dist
