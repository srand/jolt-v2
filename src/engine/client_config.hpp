// The user's client.conf (DSL-026): the shared cache, scheduler and CA of
// every workspace the user builds, next to the token file (SEC-001), in the
// block syntax of DSL-001:
//
//   ca = "certs/jolt-test-ca.pem"                      // relative to client.conf's directory
//   cache     { url = "https://10.200.0.100:9190" }
//   scheduler { url = "https://10.200.0.100:9191" }
//   mode = "remote"                                    // the default build mode (DIST-007)
//   email { server = "smtps://mail.example.com" from = "ci@example.com" to = [...] }  // ENGINE-015
//   credentials { "npm.example.com" { kind = "bearer" secret = "npm_token" } }      // DOWNLOAD-003
//   maven { repository = "https://maven.example.com/releases" }  // JAVA-001 rule 8
//
// Each setting it has replaces jolt.workspace's (DSL-011); it holds no token
// and changes no fingerprint.
#pragma once

#include "download/credentials.hpp"
#include "dsl/email.hpp"
#include "engine/build_mode.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <variant>

namespace jolt::engine {

struct ClientConfig {
    std::optional<std::string> ca;  // absolute; exists and holds a PEM certificate
    std::optional<std::string> cache_url;      // https only
    std::optional<std::string> scheduler_url;  // https only
    // mode = "...": the default build mode (DIST-007), and its line.
    std::optional<BuildMode> mode;
    int mode_line = 0;
    // running_interval = 2 min: how long a job writes nothing before a
    // "running" line says it still runs (ENGINE-006 rule 30); 0 s turns the
    // lines off.
    std::optional<std::chrono::seconds> running_interval;
    // email { server = ... from = ... to = [...] ... }: the email report of
    // every jolt build (ENGINE-015), with its server; checked.
    std::optional<dsl::EmailBlock> email;
    // nuget { source = "https://..." }: the source of every dotnet
    // toolchain's packages (DOTNET-001 rule 9), and its line.
    std::optional<std::string> nuget_source;
    int nuget_source_line = 0;
    // credentials { "<host>" { kind = ... secret = ... } }: the credentials
    // of the downloads Jolt performs on this machine (DOWNLOAD-003 rule 1).
    std::vector<download::Credential> credentials;
    // maven { repository = "https://..." }: the Maven repository of every
    // java toolchain (JAVA-001 rule 8), https only, and its line.
    std::optional<std::string> maven_repository;
    int maven_repository_line = 0;
};

// $XDG_CONFIG_HOME/jolt/client.conf, by default ~/.config/jolt/client.conf
// (%APPDATA%\jolt\client.conf on Windows): in the token file's directory.
std::string DefaultClientConfig();

// client.conf's settings; none if the file doesn't exist. Any statement but
// ca, cache { url }, scheduler { url }, mode, running_interval, email { ... }
// (ENGINE-015 rules 1 and 2), maven { repository } (JAVA-001 rule 8) and
// nuget { source } (DOTNET-001 rule 9) and credentials { ... } (DOWNLOAD-003
// rule 1, whose errors name the file, the line and the entry) at the top
// level is an error
// naming the file, its line and the statement; so is a url that isn't https,
// a ca file that doesn't exist or holds no PEM certificate, which names the
// file and the ca path, and a mode that isn't one of the four build modes,
// which names the file, its line and the value (DIST-007), and a maven
// repository that isn't https, likewise (SEC-INV-001). running_interval
// is a duration (DSL-014); anything else is an error naming the file, its
// line and the value.
std::variant<ClientConfig, std::string> LoadClientConfig(const std::string& file);

}  // namespace jolt::engine
