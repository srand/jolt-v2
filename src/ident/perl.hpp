// Perl toolchains (PERL-001 rules 1 to 3): the interpreter perl found on
// PATH, its version and core library directories, and its identity.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/index.hpp"

#include <string>
#include <variant>
#include <vector>

namespace jolt::ident {

struct PerlToolchain {
    std::string exe;      // perl, its symbolic links followed
    std::string version;  // $^V without the leading v: 5.38.2
    // For an interpreter in a Nix store path: the store closure of that
    // path, whose names are its identity (IDENT-001 rule 12).
    std::vector<std::string> store_paths;
    // What a job may read of it (SANDBOX-001 rule 3): its core library
    // directories and the directories outside them that their links lead
    // to, and the libperl it loads.
    std::vector<std::string> dirs;
    std::string libperl;  // the shared library it loads, if it loads one
    Digest identity{};
};

// What the interpreter reports of itself, without PERL5LIB, PERLLIB and
// PERL5OPT: $^V, and its Config's privlib, archlib, vendorlib, vendorarch,
// sitelib and sitearch (expanded), and the directory its Config.pm was
// loaded from.
struct PerlInfo {
    std::string version;
    std::string privlib;
    std::string archlib;
    std::vector<std::string> vendor_site;  // vendorlib, vendorarch, sitelib and sitearch, those that are set
    std::string configdir;                 // where Config.pm is
};
std::variant<PerlInfo, std::string> QueryPerl(const std::string& exe, const EnvOverlay& env = {});

// The environment variables of the machine that change what perl loads,
// which neither a job that uses a perl toolchain nor a query gets
// (PERL-001 rule 2).
const std::vector<std::string>& PerlEnvironmentVariables();

// The core library directories of an interpreter: privlib and archlib,
// and the directory its Config.pm is in when that is neither, as on
// Debian's perl-base (/usr/lib/<triple>/perl-base) (PERL-001 rule 2).
std::vector<std::string> PerlCoreDirs(const PerlInfo& info);

// The identity of an interpreter outside the Nix store: its kind perl, its
// version, the content hash of its executable, of the files of its core
// library directories but their vendor and site directories, and of the
// libperl it loads, if any (PERL-001 rule 2, IDENT-001 rule 4). dirs gets
// what a job may read of it.
std::variant<Digest, std::string> PerlIdentity(const std::string& exe, const PerlInfo& info, const std::string& libperl, WorkspaceIndex& index,
                                               std::vector<std::string>* dirs = nullptr);

// The identity of an interpreter from the Nix store: its kind, version and
// the sorted names of its store paths (PERL-001 rule 3, IDENT-001 rule 12).
Digest PerlNixIdentity(const std::string& version, const std::vector<std::string>& store_paths);

// The identity of a perl toolchain that sets modules: its interpreter's
// and the content of its modules file (PERL-001 rule 9).
Digest PerlModulesIdentity(const Digest& interpreter, const std::string& modules);

// The perl toolchain whose interpreter is exe, as found on PATH: its links
// followed, asked for its version and library directories, and
// identified. What it reports is kept in cache_dir between runs as a go
// toolchain's is (IDENT-003), unless probe; discovered is set to true
// when it ran.
std::variant<PerlToolchain, std::string> DiscoverPerl(const std::string& exe, WorkspaceIndex& index, const std::string& cache_dir,
                                                      const EnvOverlay& env = {}, const std::string& nix_store_path = {}, bool probe = false,
                                                      bool* discovered = nullptr);

}  // namespace jolt::ident
