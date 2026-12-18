// dotnet toolchains (DOTNET-001 rules 1 to 3): the .NET SDK of the program
// dotnet found on PATH, its dotnet root (the directory that holds the
// program, its links followed), the SDK version dotnet --version prints,
// the target framework's targeting pack and shared runtime in that root,
// and its identity.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/index.hpp"
#include "ident/nix.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::ident {

struct DotnetToolchain {
    std::string exe;      // dotnet, its symbolic links followed
    std::string root;     // the directory that holds it
    std::string version;  // the SDK's, as dotnet --version prints it: 8.0.404
    std::string target_framework;  // net8.0
    // For a dotnet in a Nix store path: the store closure of that path,
    // whose names are its identity; its files aren't hashed (IDENT-001
    // rule 12).
    std::vector<std::string> store_paths;
    // What a job may read of it (SANDBOX-001 rule 3): its root, and the
    // directories outside it that its links lead to.
    std::vector<std::string> dirs;
    Digest identity{};
};

// The target framework of an SDK version without a definition's:
// net<major>.<minor> (net8.0 for 8.0.404); empty for a version that isn't
// one.
std::string DefaultTargetFramework(const std::string& sdk_version);

// What a dotnet root lacks for a target framework (DOTNET-001 rule 2): the
// reference assemblies of its targeting pack Microsoft.NETCore.App.Ref,
// and the shared runtime Microsoft.NETCore.App of its major and minor
// version; nothing if it has both.
std::optional<std::string> MissingFramework(const std::string& root, const std::string& target_framework);

// The SDK version dotnet --version prints for exe, run outside any
// workspace so that no global.json chooses it, with none of the machine's
// DOTNET_ROOT; an error says why it can't be run.
std::variant<std::string, std::string> QueryDotnet(const std::string& exe, const EnvOverlay& env = {});

// The identity of a dotnet toolchain outside the Nix store: its kind, its
// version, its target framework and the content hashes of the files below
// its root, with their paths relative to it (DOTNET-001 rule 3, IDENT-001
// rule 4).
std::variant<Digest, std::string> DotnetIdentity(const std::string& version, const std::string& target_framework, const std::string& root,
                                                 WorkspaceIndex& index, std::vector<std::string>* dirs = nullptr);

// The identity of a dotnet from the Nix store: its kind, version, target
// framework and the sorted names of its store paths (IDENT-001 rule 12).
Digest DotnetNixIdentity(const std::string& version, const std::string& target_framework, const std::vector<std::string>& store_paths);

// The identity of a dotnet toolchain that sets packages: its SDK's and the
// content of its lock file (DOTNET-001 rule 11).
Digest DotnetPackagesIdentity(const Digest& sdk, const std::string& lock);

// The dotnet toolchain whose program is exe, as found on PATH, for the
// target framework (the SDK's default if empty): its links followed, asked
// for its version (kept in cache_dir as for zig, IDENT-003), its root
// checked for the framework, and its identity. nix_store_path is the PATH
// that finds nix-store, and env is set over this process's environment
// when dotnet runs (DIST-005); probe ignores what is kept; discovered, if
// given, is set to true when dotnet ran.
std::variant<DotnetToolchain, std::string> DiscoverDotnet(const std::string& exe, const std::string& target_framework, WorkspaceIndex& index,
                                                          const std::string& cache_dir, const EnvOverlay& env = {},
                                                          const std::string& nix_store_path = {}, bool probe = false, bool* discovered = nullptr);

// The machine's variables that no job that uses a dotnet toolchain gets:
// those whose names start with DOTNET_, NUGET_ or MSBUILD (DOTNET-001
// rule 3).
bool DotnetMachineVariable(std::string_view name);

}  // namespace jolt::ident
