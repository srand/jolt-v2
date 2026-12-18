// jolt generate nuget.lock (DOTNET-002): resolves a dotnet toolchain's NuGet
// packages from a NuGet v3 feed, as NuGet chooses versions, and writes its
// lock file (DOTNET-001 rule 6).
#pragma once

#include "dotnet/nuget.hpp"
#include "download/download.hpp"

#include <optional>
#include <string>
#include <vector>

namespace jolt::dotnet {

struct LockRequest {
    std::string toolchain;              // its name, for messages
    std::vector<std::string> packages;  // the definition's, <id>/<version>
    std::string target_framework;
    std::string source;                 // the service index's URL
    std::string lock_file;              // where the lock is written
    std::string lock_path;              // its workspace path, for messages
};

struct LockOutcome {
    bool ok = false;
    // On success, what the command prints: the packages added, removed or
    // changed, the warnings of DOTNET-002 rule 5, then the lock file's path
    // and the number of packages, or that it is unchanged.
    std::vector<std::string> lines;
    std::vector<std::string> warnings;
    // Otherwise the error, naming the toolchain, the package and why.
    std::string error;
};

// Resolves the toolchain's packages, fetching what it needs into tmp, and
// writes the lock file in one step if every package resolved; nothing is
// written otherwise (DOTNET-002 rules 2 to 8).
LockOutcome LockToolchain(const LockRequest& req, const std::string& tmp, const download::Options& o);

}  // namespace jolt::dotnet
