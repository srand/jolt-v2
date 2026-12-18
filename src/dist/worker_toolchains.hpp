// The toolchains a worker offers (DIST-002): detected on PATH, or listed in
// worker.conf, each with its identity (IDENT-001), computed as the local
// executor computes it for the same driver, so that the fingerprints a
// worker recomputes use the identity it reported (ADR-0006).
#pragma once

#include "dist/worker_config.hpp"
#include "ident/fingerprint.hpp"
#include "ident/go.hpp"
#include "ident/msvc.hpp"
#include "ident/perl.hpp"
#include "ident/python.hpp"
#include "ident/zig.hpp"
#include "ident/java.hpp"
#include "ident/node.hpp"
#include "ident/dotnet.hpp"
#include "ident/rust.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::dist {

struct WorkerToolchain {
    std::string kind;            // gcc, clang, msvc, go, rust, zig, python, perl, java, dotnet or node
    std::string version;         // as the driver reports it; go's, rustc's, zig's, python3's and perl's (GO-001, RUST-001, ZIG-001, PYTHON-001, PERL-001)
    std::string path;            // the driver, as configured or found: gcc, gcc-14, clang, go, rustc, python3 ...
    ident::ToolchainSpec spec;   // a C/C++ toolchain's
    std::optional<ident::GoToolchain> go;          // a go toolchain's (GO-001)
    std::optional<ident::RustToolchain> rust;      // a rust toolchain's (RUST-001)
    std::optional<ident::ZigToolchain> zig;        // a zig toolchain's (ZIG-001)
    std::optional<ident::PythonToolchain> python;  // a python toolchain's: its interpreter's (PYTHON-001)
    std::optional<ident::PerlToolchain> perl;      // a perl toolchain's: its interpreter's (PERL-001)
    std::optional<ident::JavaToolchain> java;      // a java toolchain's: its JDK's (JAVA-001)
    std::optional<ident::NodeToolchain> node;      // a node toolchain's (NODE-001)
    std::optional<ident::DotnetToolchain> dotnet;  // a dotnet toolchain's: its SDK's, for the SDK's own target framework (DOTNET-001)
    ident::Digest identity{};
    // A gcc or clang toolchain's clang-tidy, found as CXX-010 rule 9 finds
    // it, and its identity, the content hash of the file it resolves to
    // (CXX-010 rules 8 and 12, DIST-002 rule 4); none if it has none.
    struct ClangTidy {
        std::string exe;
        ident::Digest identity{};
        bool operator==(const ClangTidy&) const = default;
    };
    std::optional<ClangTidy> clang_tidy;
};

// The gcc and g++ pairs and clang and clang++ pairs on path_env (a PATH
// value), under those names or with a version suffix such as gcc-13 or
// clang-18: the C drivers, in PATH order, each once, whose C++ driver is
// beside it. A driver found again in a later directory, as the same file,
// is skipped. Then the go on path_env, of kind go, the rustc on it, of
// kind rust, if cargo is on it too, the zig on it, of kind zig, and the
// python3 on it, of kind python, and the perl on it, of kind perl
// (DIST-002 rule 5, ZIG-001 rule 1, PYTHON-001 rule 1, PERL-001 rule 1):
// the first of each.
// On Windows, before the go, rust, zig, python and perl toolchains, the
// msvc installations that vswhere lists (DetectMsvcToolchains of this
// machine).
std::vector<ConfiguredToolchain> DetectToolchains(const std::string& path_env);

// The msvc installations that vswhere lists on machine m, of kind msvc:
// one for each target architecture an installation has tools for on the
// machine's (bin/Host<host>/<target> with cl.exe, link.exe and lib.exe),
// each by that target's cl.exe (DIST-002 rule 5, CXX-009 rule 7,
// ident::MsvcInstallationCls).
std::vector<ConfiguredToolchain> DetectMsvcToolchains(const ident::MsvcMachine& m);

// The installed msvc whose cl.exe is cl, on machine m, for the target
// architecture of cl's directory (x64, x86 or arm64; else the machine's
// own), with its version (cl.exe's), its target (spec.target, the triple
// the worker reports) and identity, computed as the local executor
// computes it; its discovery and identity kept in cache_dir (CXX-009 rules
// 5, 7 and 8, IDENT-001, IDENT-003).
std::variant<WorkerToolchain, std::string> IdentifyMsvcToolchain(const std::string& cl, const ident::MsvcMachine& m, const std::string& cache_dir);

// The cargo of a rust toolchain whose driver is rustc: the cargo beside
// rustc, or else the first on path_env.
std::optional<std::string> CargoOf(const std::string& rustc, const std::string& path_env);

// The C++ driver of a toolchain's driver: g++ for gcc, clang++-18 for
// clang-18; a C++ driver is itself.
std::string CxxDriver(const ConfiguredToolchain& t);

// The toolchain of a driver, with its identity, computed once per machine
// and kept in cache_dir as the local executor does (IDENT-001): a Nix
// toolchain's from its store paths (CXX-005), otherwise from its files.
// A go toolchain's, of its go (GO-001), and a rust toolchain's, of its
// rustc and cargo (CargoOf, on path_env), as the client's executor
// computes them, the files they hash kept in an index in cache_dir
// (IDENT-001 rule 13, RUST-001). A zig toolchain's, of its zig, likewise
// (ZIG-001 rule 1). A python toolchain's, of its interpreter
// python3, its links followed, as the client's executor computes it
// (PYTHON-001 rules 1 and 8). A perl toolchain's, of its interpreter perl,
// likewise (PERL-001 rules 1 and 9). An error names the driver. A gcc or
// clang toolchain's clang-tidy (FindClangTidy) comes with it.
std::variant<WorkerToolchain, std::string> IdentifyToolchain(const ConfiguredToolchain& t, const std::string& cache_dir,
                                                             const std::string& path_env = {});

// The clang-tidy of a gcc or clang toolchain whose C driver is driver, as
// named, and spec's, as CXX-010 rule 9 finds it on a worker, which has no
// toolchain definition: the clang-tidy in the directory of the C driver,
// as named or as the file it resolves to, and failing that the first on
// path_env (this process's PATH if empty); with its identity, the hash of
// the file it resolves to, as a client's executor computes it (CXX-010
// rule 8), kept in an index in cache_dir. Nothing if there is none or it
// can't be read.
std::optional<WorkerToolchain::ClangTidy> FindClangTidy(const std::string& driver, const ident::ToolchainSpec& spec, const std::string& cache_dir,
                                                        const std::string& path_env = {});

}  // namespace jolt::dist
