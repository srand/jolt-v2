// node toolchains (NODE-001 rules 1 and 2): node and npm found on PATH,
// their links followed; node's prefix, the parent of the directory that
// holds that node; npm's package directory, the directory that holds npm's
// package.json; the version as node --version prints it, without its "v";
// and the identity.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/index.hpp"
#include "ident/nix.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::ident {

struct NodeToolchain {
    std::string node;     // its links followed
    std::string prefix;   // the parent of node's directory, which may hold include/node
    std::string npm;      // npm's package directory: npm's package.json and bin/npm-cli.js
    std::string version;  // what node --version prints, without the "v": 22.11.0
    // For a node in a Nix store path: the store closures of node and npm,
    // whose names are its identity; their files aren't hashed (IDENT-001
    // rule 12).
    std::vector<std::string> store_paths;
    // What a job may read of it (SANDBOX-001 rule 3): node, npm's package
    // directory, include/node, the directories their links lead to and
    // the shared libraries node loads.
    std::vector<std::string> dirs;
    Digest identity{};
};

// The version in what node --version printed: v22.11.0 gives 22.11.0;
// nothing for anything else.
std::optional<std::string> NodeVersion(const std::string& output);

// The variables of the machine that change what node and npm do, which no
// job gets: NODE_OPTIONS, NODE_PATH and npm's own configuration
// (npm_config_*, which a job's npm gets from its command line).
bool NodeEnvironmentVariable(std::string_view name);

// The identity of a node toolchain whose files aren't in the Nix store:
// its kind node, its version and the content hashes of the node
// executable, of every file below npm's package directory and of every
// file below include/node of its prefix, if it has one (NODE-001 rule 1).
// dirs, if given, gets those directories and the directories outside them
// that their links lead to.
std::variant<Digest, std::string> NodeIdentity(const std::string& version, const std::string& node, const std::string& npm, const std::string& prefix,
                                               WorkspaceIndex& index, std::vector<std::string>* dirs = nullptr);

// The identity of a node toolchain from the Nix store: its kind, version
// and the sorted names of its store paths (IDENT-001 rule 12).
Digest NodeNixIdentity(const std::string& version, const std::vector<std::string>& store_paths);

// npm's package directory for npm as found on PATH, with node's prefix: the
// package that holds the file npm's links lead to (bin/npm-cli.js, whose
// package.json is one directory up), or else lib/node_modules/npm of the
// prefix; an error if neither holds npm's package.json.
std::variant<std::string, std::string> NpmPackageDir(const std::string& npm_exe, const std::string& prefix);

// The node toolchain whose node is node_exe and whose npm is npm_exe, as
// found on PATH: their links followed, node asked for its version, and its
// identity. cache_dir keeps a Nix toolchain's store closures and what node
// reported, as for java; probe ignores what is kept. nix_store_path is the
// PATH that finds nix-store, and env is set over this process's environment
// when node runs (DIST-005). discovered, if given, is set to true when node
// ran (ENGINE-006 rule 23).
std::variant<NodeToolchain, std::string> DiscoverNode(const std::string& node_exe, const std::string& npm_exe, WorkspaceIndex& index,
                                                      const std::string& cache_dir, const EnvOverlay& env = {}, const std::string& nix_store_path = {},
                                                      bool probe = false, bool* discovered = nullptr);

}  // namespace jolt::ident
