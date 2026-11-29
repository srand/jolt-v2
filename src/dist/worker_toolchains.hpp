// The toolchains a worker offers (DIST-002): detected on PATH, or listed in
// worker.conf, each with its identity (IDENT-001), computed as the local
// executor computes it for the same driver, so that the fingerprints a
// worker recomputes use the identity it reported (ADR-0006).
#pragma once

#include "dist/worker_config.hpp"
#include "ident/fingerprint.hpp"

#include <filesystem>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dist {

struct WorkerToolchain {
    std::string kind;            // gcc or clang
    std::string version;         // as the driver reports it
    std::filesystem::path path;  // the driver, as configured or found: gcc, gcc-14, clang ...
    ident::ToolchainSpec spec;
    ident::Digest identity{};
};

// The gcc and g++ pairs and clang and clang++ pairs on path_env (a PATH
// value), under those names or with a version suffix such as gcc-13 or
// clang-18: the C drivers, in PATH order, each once, whose C++ driver is
// beside it. A driver found again in a later directory, as the same file,
// is skipped.
std::vector<ConfiguredToolchain> DetectToolchains(const std::string& path_env);

// The C++ driver of a toolchain's driver: g++ for gcc, clang++-18 for
// clang-18; a C++ driver is itself.
std::filesystem::path CxxDriver(const ConfiguredToolchain& t);

// The toolchain of a driver, with its identity, computed once per machine
// and kept in cache_dir as the local executor does (IDENT-001): a Nix
// toolchain's from its store paths (CXX-005), otherwise from its files.
// An error names the driver.
std::variant<WorkerToolchain, std::string> IdentifyToolchain(const ConfiguredToolchain& t, const std::filesystem::path& cache_dir);

}  // namespace jolt::dist
