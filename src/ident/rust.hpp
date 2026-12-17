// Rust toolchains (IDENT-001, RUST-001): rustc and cargo found on PATH, or
// through the build's Nix environment (DIST-005), rustc's version and host
// triple as rustc -vV prints them, its sysroot, and the identity.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/index.hpp"
#include "ident/nix.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::ident {

struct RustToolchain {
    std::string rustc;    // rustc found, its links followed; <sysroot>/bin/rustc for rustup's proxy
    std::string cargo;    // cargo found, its links followed; <sysroot>/bin/cargo for rustup's proxy
    // The rustdoc beside rustc, in rustc's directory, if there is one: the
    // job's RUSTDOC (RUST-001 rules 1 and 3).
    std::string rustdoc;
    std::string sysroot;  // as rustc --print sysroot prints it
    std::string version;  // rustc -vV's release: 1.99.1
    std::string host;     // rustc -vV's host: x86_64-unknown-linux-gnu
    // For a rustc in a Nix store path: the store closures of rustc and
    // cargo, whose names are its identity; its files aren't hashed
    // (IDENT-001 rule 12).
    std::vector<std::string> store_paths;
    // What a job may read of it (SANDBOX-001 rule 3): the sysroot, the
    // directories outside it that its symbolic links lead to, and cargo's
    // directory.
    std::vector<std::string> dirs;
    Digest identity{};  // without the target, which a job adds (RustTargetIdentity)
};

// What rustc -vV and rustc --print sysroot print, for exe (rustc, found),
// run with this process's environment and env over it; an error says why
// it can't be run or what it printed instead.
// Whether exe, its links followed, is rustup's proxy: rustup or
// rustup-init, which picks the toolchain it runs by rustup's settings
// (IDENT-003 rule 8).
bool IsRustupProxy(const std::string& exe);

struct RustInfo {
    std::string version;
    std::string host;
    std::string sysroot;
};
std::variant<RustInfo, std::string> QueryRust(const std::string& exe, const EnvOverlay& env = {});

// The parts of rustc -vV's output: release and host; nothing for either
// that is missing.
RustInfo ParseRustcVersion(const std::string& text);

// The identity of a rust toolchain whose files aren't in the Nix store:
// its kind rust, its version and host triple and the content hash of every
// file under the sysroot (as for go, IDENT-001 rules 4 and 15), and the
// content of cargo, and of rustdoc if given, when it is outside the
// sysroot (RUST-001 rule 1). dirs, if given, gets the directories a job
// may read.
std::variant<Digest, std::string> RustIdentity(const std::string& version, const std::string& host, const std::string& sysroot,
                                               const std::string& cargo, WorkspaceIndex& index, std::vector<std::string>* dirs = nullptr,
                                               const std::string& rustdoc = {});

// Whether a sysroot is a distribution's, /usr, whose toolchain is
// identified by its own files only (RustDistroIdentity, RUST-001 rule 1).
bool IsDistroSysroot(const std::string& sysroot);

// Of the shared libraries rustc loads (loaded, SharedLibraries), those
// that identify a distribution's toolchain (RUST-001 rule 1): the
// toolchain's own, librustc_driver and the standard library's .so files
// (libstd-<hash>.so), and those that rustc and librustc_driver name as
// needed (NeededLibraries), such as a separately packaged libLLVM, at the
// paths the loader resolved them to; not the others it loads.
std::vector<std::string> RustToolchainLibraries(const std::string& rustc, const std::vector<std::string>& loaded);

// The identity of a distribution's rust toolchain, whose sysroot is /usr
// (RUST-001 rule 1, S09, S14): its kind rust, its version and host triple,
// the content hashes of rustc and cargo, and of rustdoc if given (or that
// there is none), every file below
// <sysroot>/lib/rustlib/ (as RustIdentity hashes a sysroot), and the
// content hash of each of libraries (RustToolchainLibraries), by file
// name; nothing else of the sysroot. dirs, if given, gets
// <sysroot>/lib/rustlib and the directories outside it that its links lead
// to, which a job may read besides rustc, cargo and their libraries.
std::variant<Digest, std::string> RustDistroIdentity(const std::string& version, const std::string& host, const std::string& sysroot,
                                                     const std::string& rustc, const std::string& cargo, const std::vector<std::string>& libraries,
                                                     WorkspaceIndex& index, std::vector<std::string>* dirs = nullptr, const std::string& rustdoc = {});

// The identity of a rust toolchain from the Nix store: its kind, version,
// host triple and the sorted names of its store paths (IDENT-001 rule 12).
Digest RustNixIdentity(const std::string& version, const std::string& host, const std::vector<std::string>& store_paths);

// A toolchain's identity for the target a job builds for (RUST-001 rule 1).
Digest RustTargetIdentity(const Digest& toolchain, const std::string& target);

// The toolchain identity of a rust job that cross-compiles: toolchains,
// what it covers otherwise (the rust toolchain's for its target, with the
// C/C++ toolchain's that links the program), with host, the identity of
// the host configuration's C/C++ toolchain, which links its build scripts
// and procedural macros (RUST-001 rules 7 and 8).
Digest RustHostLinkerIdentity(const Digest& toolchains, const Digest& host);

// The toolchain identity of a rust job (RUST-001 rule 7, IDENT-001): its
// rust toolchain's for its target (RustTargetIdentity); with cxx, combined
// with the identity of the C/C++ toolchain that links the program, if one
// does; and with host, that of the host configuration's C/C++ toolchain,
// which links its build scripts when it cross-compiles
// (RustHostLinkerIdentity, rule 8).
Digest RustJobIdentity(const Digest& rust, const std::string& target, const std::optional<Digest>& cxx, const std::optional<Digest>& host);

// The rust toolchain whose programs are rustc_exe and cargo_exe, as found
// on PATH: rustc asked for its version, host and sysroot; rustc and cargo
// with their links followed, or the sysroot's own for a link to rustup's
// proxy; the rustdoc beside rustc, if there is one (RUST-001 rule 1); and
// its identity, a distribution's (sysroot /usr) by RustDistroIdentity. cache_dir keeps a Nix
// toolchain's store closure; nix_store_path is the PATH that finds
// nix-store, and env is set over this process's environment when rustc
// runs (a build's Nix environment, DIST-005).
// What rustc reports (QueryRust) is kept in cache_dir between runs, as a
// go toolchain's is (IDENT-003): under this program, rustc and cargo as
// found and the variables rustc, rustup and cargo read, with the
// DiscoveryFileStamp of rustc and cargo for a toolchain outside the Nix
// store (rule 4), and for one in it while rustc, cargo and the sysroot
// exist (rule 3); probe ignores what is kept (jolt build
// --probe-toolchains). The identity is computed the same either way
// (rule 7). A toolchain whose rustc or cargo is rustup's proxy
// (IsRustupProxy) isn't kept: rustc runs every time (rule 8). discovered,
// if given, is set to true when rustc ran rather than what is kept being
// used (ENGINE-006 rule 23).
std::variant<RustToolchain, std::string> DiscoverRust(const std::string& rustc_exe, const std::string& cargo_exe, WorkspaceIndex& index,
                                                      const std::string& cache_dir, const EnvOverlay& env = {},
                                                      const std::string& nix_store_path = {}, bool probe = false, bool* discovered = nullptr);

// Whether two target triples match (RUST-001 rule 8): a C/C++ toolchain's
// target, as its driver reports it, and rustc's host triple. They match
// when their architectures, operating systems and environments are equal,
// whatever their vendors: the architecture is the first part (arm64 is
// aarch64); the operating system the first later part that names one,
// without darwin's version, mingw32 meaning windows with the environment
// gnu; the environment what follows it, gnu for a Linux triple without
// one. So x86_64-linux-gnu matches x86_64-unknown-linux-gnu, and
// x86_64-unknown-linux-musl doesn't. An empty triple matches none.
bool TriplesMatch(const std::string& a, const std::string& b);

// The environment of a target triple, as TriplesMatch reads it: gnu for
// x86_64-linux-gnu and x86_64-redhat-linux, musl for
// x86_64-unknown-linux-musl, msvc for x86_64-pc-windows-msvc; empty for
// a triple without one, or an empty triple (ZIG-001 rule 5).
std::string TripleEnvironment(const std::string& triple);

// Whether the toolchain has the standard library of target: the directory
// <sysroot>/lib/rustlib/<target>/lib (RUST-001 rule 1).
bool HasRustTarget(const RustToolchain& t, const std::string& target);

}  // namespace jolt::ident
