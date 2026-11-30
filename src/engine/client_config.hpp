// The user's client.conf (DSL-026): the shared cache, scheduler and CA of
// every workspace the user builds, next to the token file (SEC-001), in the
// block syntax of DSL-001:
//
//   ca = "certs/jolt-test-ca.pem"                      // relative to client.conf's directory
//   cache     { url = "https://10.200.0.100:9190" }
//   scheduler { url = "https://10.200.0.100:9191" }
//
// Each setting it has replaces jolt.workspace's (DSL-011); it holds no token
// and changes no fingerprint.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <variant>

namespace jolt::engine {

struct ClientConfig {
    std::optional<std::filesystem::path> ca;  // absolute; exists and holds a PEM certificate
    std::optional<std::string> cache_url;      // https only
    std::optional<std::string> scheduler_url;  // https only
};

// $XDG_CONFIG_HOME/jolt/client.conf, by default ~/.config/jolt/client.conf
// (%APPDATA%\jolt\client.conf on Windows): in the token file's directory.
std::filesystem::path DefaultClientConfig();

// client.conf's settings; none if the file doesn't exist. Any statement but
// ca, cache { url } and scheduler { url } at the top level is an error naming
// the file, its line and the statement; so is a url that isn't https, and a
// ca file that doesn't exist or holds no PEM certificate, which names the
// file and the ca path.
std::variant<ClientConfig, std::string> LoadClientConfig(const std::filesystem::path& file);

}  // namespace jolt::engine
