// Zig toolchains (ZIG-001 rule 1): the program zig found on PATH, its
// version as zig version prints it, its library directory as zig env
// reports it, and its identity.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/index.hpp"
#include "ident/nix.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::ident {

struct ZigToolchain {
    std::string exe;      // zig, its symbolic links followed
    std::string lib_dir;  // as zig env reports it
    std::string version;  // as zig version prints it: 0.14.0, 0.15.0-dev.233+7c85dc460
    // For a zig in a Nix store path: the store closure of that path, whose
    // names are its identity; its files aren't hashed (IDENT-001 rule 12).
    std::vector<std::string> store_paths;
    // What a job may read of it (SANDBOX-001 rule 3): its library
    // directory, and the directories outside it that its links lead to.
    std::vector<std::string> dirs;
    Digest identity{};
};

// What zig version and zig env report, for exe (zig, found), run with this
// process's environment and env over it; an error says why it can't be run.
struct ZigEnv {
    std::string version;
    std::string lib_dir;
};
std::variant<ZigEnv, std::string> QueryZig(const std::string& exe, const EnvOverlay& env = {});

// The lib_dir that zig env printed: JSON ("lib_dir": "...", zig 0.14) or
// ZON (.lib_dir = "...", later versions); nothing if it names none.
std::optional<std::string> ZigLibDir(const std::string& zig_env);

// The identity of a zig toolchain whose files aren't in the Nix store: its
// kind zig, its version, the content hash of its executable and of every
// file below its library directory, each with its path relative to that
// directory and whether it is executable (ZIG-001 rule 1, IDENT-001 rule
// 4). index hashes each file only when its size or modification time
// changed (rule 13). dirs, if given, gets lib_dir and the directories
// outside it that its links lead to. An error names a file that can't be
// read.
std::variant<Digest, std::string> ZigIdentity(const std::string& version, const std::string& exe, const std::string& lib_dir, WorkspaceIndex& index,
                                              std::vector<std::string>* dirs = nullptr);

// The identity of a zig from the Nix store: its kind, version and the
// sorted names of its store paths (IDENT-001 rule 12).
Digest ZigNixIdentity(const std::string& version, const std::vector<std::string>& store_paths);

// The zig toolchain whose program is exe, as found on PATH: its links
// followed, asked for its version and library directory, and its identity.
// cache_dir keeps a Nix zig's store closure and, as for go (IDENT-003),
// what zig reported, under this program, exe and the variables zig reads,
// with exe's inode number, size and modification time for a zig outside
// the Nix store; probe ignores what is kept. nix_store_path is the PATH
// that finds nix-store, and env is set over this process's environment
// when zig runs (DIST-005). discovered, if given, is set to true when zig
// ran rather than what is kept being used (ENGINE-006 rule 23).
std::variant<ZigToolchain, std::string> DiscoverZig(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir,
                                                    const EnvOverlay& env = {}, const std::string& nix_store_path = {}, bool probe = false,
                                                    bool* discovered = nullptr);

}  // namespace jolt::ident
