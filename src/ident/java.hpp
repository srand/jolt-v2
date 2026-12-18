// Java toolchains (JAVA-001 rules 1 and 2): the JDK whose javac is found
// on PATH, its links followed; its home, the parent of the directory that
// holds that javac; its version as javac -version prints it; and its
// identity.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/index.hpp"
#include "ident/nix.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::ident {

struct JavaToolchain {
    std::string javac;    // its links followed
    std::string home;     // the parent of javac's directory
    std::string version;  // what javac -version prints after "javac ": 21.0.5
    // For a JDK in a Nix store path: the store closure of that path, whose
    // names are its identity; its files aren't hashed (IDENT-001 rule 12).
    std::vector<std::string> store_paths;
    // What a job may read of it (SANDBOX-001 rule 3): its home, and the
    // directories outside it that its links lead to.
    std::vector<std::string> dirs;
    Digest identity{};
};

// The version in what javac -version printed: the text after "javac " on
// the line that starts with it; nothing if there is none.
std::optional<std::string> JavacVersion(const std::string& output);

// The variables of the machine that change what a JDK's programs do, which
// no job gets (JAVA-001 rule 2).
const std::vector<std::string>& JavaEnvironmentVariables();

// The identity of a JDK whose files aren't in the Nix store: its kind
// java, its version and the content hash of every file below its home,
// each with its path relative to the home and whether it is executable
// (JAVA-001 rule 2, IDENT-001 rule 4). dirs, if given, gets the home and
// the directories outside it that its links lead to.
std::variant<Digest, std::string> JavaIdentity(const std::string& version, const std::string& home, WorkspaceIndex& index,
                                               std::vector<std::string>* dirs = nullptr);

// The identity of a JDK from the Nix store: its kind, version and the
// sorted names of its store paths (IDENT-001 rule 12).
Digest JavaNixIdentity(const std::string& version, const std::vector<std::string>& store_paths);

// The identity of a java toolchain that sets artifacts: its JDK's and the
// content of its lock file (JAVA-001 rule 10).
Digest JavaLockIdentity(const Digest& jdk, const std::string& lock);

// The JDK whose javac is exe, as found on PATH: its links followed, asked
// for its version, and its identity. cache_dir keeps a Nix JDK's store
// closure and, as for go (IDENT-003), what javac reported, under this
// program and exe, with exe's inode number, size and modification time for
// a JDK outside the Nix store; probe ignores what is kept. nix_store_path
// is the PATH that finds nix-store, and env is set over this process's
// environment when javac runs (DIST-005). discovered, if given, is set to
// true when javac ran (ENGINE-006 rule 23).
std::variant<JavaToolchain, std::string> DiscoverJava(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir,
                                                      const EnvOverlay& env = {}, const std::string& nix_store_path = {}, bool probe = false,
                                                      bool* discovered = nullptr);

}  // namespace jolt::ident
