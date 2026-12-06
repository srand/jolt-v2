// Go toolchains (IDENT-001 rule 15, GO-001): the program go found on PATH,
// its GOROOT and version as go env prints them, and its identity.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/index.hpp"
#include "ident/nix.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::ident {

struct GoToolchain {
    std::string exe;               // go, its symbolic links followed
    std::string goroot;            // as go env GOROOT prints it
    std::string version;           // go env GOVERSION without "go": 1.23.4
    // For a go in a Nix store path: the store closure of that path, whose
    // names are its identity; its files aren't hashed (IDENT-001 rule 12).
    std::vector<std::string> store_paths;
    // What a job may read of it (SANDBOX-001 rule 3): GOROOT, and the
    // directories outside it that its symbolic links lead to, as a
    // distribution's GOROOT links src to /usr/share/go/src.
    std::vector<std::string> dirs;
    Digest identity{};
};

// The version go env GOVERSION prints, without the prefix "go" and any
// suffix after a space, such as " X:..." of an experiment: "go1.23.4" is
// 1.23.4.
std::string GoVersion(const std::string& goversion);

// What go env GOROOT GOVERSION prints, for exe (go, found), run with this
// process's environment and env over it; an error says why it can't be run.
struct GoEnv {
    std::string goroot;
    std::string version;
};
std::variant<GoEnv, std::string> QueryGo(const std::string& exe, const EnvOverlay& env = {});

// The identity of a go toolchain whose files aren't in the Nix store: its
// kind go, its version and the content hash of every file under goroot,
// each with its path relative to goroot and whether it is executable
// (IDENT-001 rules 4 and 15). A symbolic link counts by its target and,
// when it leads to a file or directory, by the files it leads to, under
// their paths through the link: a distribution's GOROOT may link its src
// elsewhere, and the standard library must count. index hashes each file
// only when its size or modification time changed (rule 13). dirs, if
// given, gets the directories outside goroot that its links lead to. An
// error names a file that can't be read.
std::variant<Digest, std::string> GoIdentity(const std::string& version, const std::string& goroot, WorkspaceIndex& index,
                                             std::vector<std::string>* dirs = nullptr);

// The identity of a go from the Nix store: its kind, version and the
// sorted names of its store paths (IDENT-001 rules 12 and 15).
Digest GoNixIdentity(const std::string& version, const std::vector<std::string>& store_paths);

// The go toolchain whose program is exe, as found on PATH: its links
// followed, go env asked for GOROOT and its version, and its identity.
// cache_dir keeps a Nix go's store closure; nix_store_path is the PATH
// that finds nix-store, and env is set over this process's environment
// when go runs (a build's Nix environment, DIST-005).
// What go env reports is kept in cache_dir between runs, as a C or C++
// toolchain's discovery is (IDENT-003): under this program, exe and the
// variables go and the drivers read, with exe's inode number, size and
// modification time for a go outside the Nix store; probe ignores what is
// kept (jolt build --probe-toolchains). discovered, if given, is set to
// true when go env ran rather than what is kept being used (ENGINE-006
// rule 23).
std::variant<GoToolchain, std::string> DiscoverGo(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir,
                                                  const EnvOverlay& env = {}, const std::string& nix_store_path = {}, bool probe = false,
                                                  bool* discovered = nullptr);

}  // namespace jolt::ident
