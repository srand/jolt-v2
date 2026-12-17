// The shared cache server's configuration file (CACHE-003), by default
// /etc/jolt/cache.conf, in the block syntax of jolt.workspace (DSL-001):
//
//   cache {
//     listen      = ":9090"
//     storage     = "/var/lib/jolt/cache"
//     certificate = "/etc/jolt/tls/cache.pem"
//     key         = "/etc/jolt/tls/cache.key"
//     token_store = "/var/lib/jolt/cache/token-store"
//     size_limit  = 2 TiB
//     min_free    = 50 GiB
//   }
//
// Only certificate and key are required (SEC-001). Relative paths are
// relative to the file's directory.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>

namespace jolt::cache {

inline constexpr std::string_view DefaultCacheConfig = "/etc/jolt/cache.conf";
inline constexpr std::string_view DefaultListen = ":9090";
inline constexpr std::string_view DefaultStorage = "/var/lib/jolt/cache";

struct ServerConfig {
    std::string listen{DefaultListen};
    std::string storage{DefaultStorage};
    std::optional<std::string> certificate;
    std::optional<std::string> key;
    std::optional<std::string> token_store;            // token-store in storage if unset
    std::optional<std::uint64_t> size_limit;           // 80% of storage's file system if unset
    std::optional<std::uint64_t> min_free;             // 10% of storage's file system if unset
    // Not settings: the storage's free bytes and its file system's size,
    // for tests of a full disk; statvfs if empty. And how often the server
    // checks its size limit and free space between uploads (CACHE-002
    // rule 15: at least once a minute).
    std::function<std::optional<std::uint64_t>()> free_space;
    std::function<std::optional<std::uint64_t>()> fs_size;
    std::chrono::milliseconds check_interval{std::chrono::minutes(1)};

    std::string TokenStore() const;
};

// The settings of the file; an error names the file, and the setting if
// one is at fault.
std::variant<ServerConfig, std::string> LoadServerConfig(const std::string& file);

// The configuration's errors that stop the server before it listens, after
// command-line options were applied: a missing certificate or key.
std::optional<std::string> CheckServerConfig(const ServerConfig& c, const std::string& file);

// A minimum free space equal to or larger than the file system that holds
// the storage directory (c.fs_size, or FileSystemSize of the storage) is an
// invalid value of min_free (CACHE-003 rule 3): the error names source (the
// file, or the option --min-free), min_free, its value and the file
// system's size. Nothing if min_free is unset or the size can't be queried.
std::optional<std::string> CheckMinFree(const ServerConfig& c, std::string_view source);

// A size as the configuration writes it: in the largest of B, KiB, MiB, GiB
// and TiB that divides it, as 100 GiB; otherwise in bytes too, as
// 1.5 GiB (1610612736 B).
std::string FormatSize(std::uint64_t bytes);

// A size as a command-line option gives it: bytes, or a number with B, KiB,
// MiB, GiB or TiB, as in recipes (DSL-001); more than 0 unless zero is
// allowed.
std::optional<std::uint64_t> ParseSize(std::string_view s, bool zero = false);

}  // namespace jolt::cache
