// Python toolchains (PYTHON-001 rules 1 and 2): the interpreter python3
// found on PATH, its version and standard library, and its identity.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/index.hpp"

#include <string>
#include <variant>
#include <vector>

namespace jolt::ident {

struct PythonToolchain {
    std::string exe;      // python3, its symbolic links followed
    std::string version;  // platform.python_version(): 3.12.4
    // For an interpreter in a Nix store path: the store closure of that
    // path, whose names are its identity (IDENT-001 rule 12).
    std::vector<std::string> store_paths;
    // What a job may read of it (SANDBOX-001 rule 3): its standard library
    // directories and the directories outside them that their links lead
    // to, and the libpython it loads.
    std::vector<std::string> dirs;
    std::string libpython;  // the shared library it loads, if it loads one
    Digest identity{};
};

// What the interpreter reports of itself: platform.python_version() and
// sysconfig's stdlib and platstdlib.
struct PythonInfo {
    std::string version;
    std::string stdlib;
    std::string platstdlib;
};
std::variant<PythonInfo, std::string> QueryPython(const std::string& exe, const EnvOverlay& env = {});

// The identity of an interpreter outside the Nix store: its kind python,
// its version, the content hash of its executable, of the files of its
// standard library directories but their site-packages and dist-packages
// directories, and of the libpython it loads, if any (PYTHON-001 rule 2,
// IDENT-001 rule 4). dirs gets what a job may read of it.
std::variant<Digest, std::string> PythonIdentity(const std::string& exe, const PythonInfo& info, const std::string& libpython, WorkspaceIndex& index,
                                                 std::vector<std::string>* dirs = nullptr);

// The identity of an interpreter from the Nix store: its kind, version and
// the sorted names of its store paths (IDENT-001 rule 12).
Digest PythonNixIdentity(const std::string& version, const std::vector<std::string>& store_paths);

// The python toolchain whose interpreter is exe, as found on PATH: its links
// followed, asked for its version and standard library, and identified.
// What it reports is kept in cache_dir between runs as a go toolchain's is
// (IDENT-003), unless probe; discovered is set to true when it ran.
std::variant<PythonToolchain, std::string> DiscoverPython(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir,
                                                          const EnvOverlay& env = {}, const std::string& nix_store_path = {}, bool probe = false,
                                                          bool* discovered = nullptr);

}  // namespace jolt::ident
