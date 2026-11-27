// Toolchains from a Nix shell (CXX-005): a compiler driver in /nix/store,
// such as Nix's cc-wrapper, with the store paths and the NIX_* variables it
// needs.
#pragma once

#include "ident/fingerprint.hpp"

#include <filesystem>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::ident {

struct NixToolchain {
    // The variables of the client's environment that Nix's cc-wrapper and
    // bintools-wrapper read, sorted by name.
    std::vector<std::pair<std::string, std::string>> vars;
    // The store closures of its drivers, its archiver and the store paths
    // its variables name, sorted.
    std::vector<std::filesystem::path> store_paths;
};

// Whether a path is in /nix/store.
bool InNixStore(const std::filesystem::path& p);

// The Nix variables of an environment: NIX_CFLAGS_COMPILE, NIX_CFLAGS_LINK,
// NIX_LDFLAGS, NIX_HARDENING_ENABLE, NIX_ENFORCE_NO_NATIVE, NIX_STORE, and
// those whose names start with NIX_CC_WRAPPER_ or NIX_BINTOOLS_WRAPPER_.
std::vector<std::pair<std::string, std::string>> NixVariables(const std::vector<std::pair<std::string, std::string>>& env);

// The store paths that text names, as /nix/store/<hash>-<name>.
std::vector<std::string> StorePathsIn(const std::string& text);

// A Nix toolchain's variables and store paths, from the client's
// environment, with nix-store --query --requisites; an error naming
// nix-store if that fails.
std::variant<NixToolchain, std::string> DiscoverNixToolchain(const ToolchainSpec& spec);

// Its identity: kind, version, the names of its store paths and its
// variables (CXX-005, IDENT-001).
Digest NixToolchainIdentity(const ToolchainSpec& spec, const NixToolchain& nix);

// The -L directories of NIX_LDFLAGS, in order (DSL-018, CXX-005).
std::vector<std::filesystem::path> NixLibraryDirs(const NixToolchain& nix);

}  // namespace jolt::ident
