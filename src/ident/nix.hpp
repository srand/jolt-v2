// Toolchains from a Nix shell (CXX-005): a compiler driver in /nix/store,
// such as Nix's cc-wrapper, with the store paths and the NIX_* variables it
// needs.
#pragma once

#include "ident/fingerprint.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::ident {

// Environment variables, by name and value.
using EnvVars = std::vector<std::pair<std::string, std::string>>;

// This process's environment.
EnvVars ProcessEnvironment();

// The value of a variable of env, if it has it.
std::optional<std::string> EnvValue(const EnvVars& env, std::string_view name);

// The first regular file called name in the directories of path (a PATH
// value), as found: its symbolic links aren't followed. On Windows path
// is ";"-separated, its directories in the OS's form, and name is found
// also with an extension of PATHEXT (.com, .exe, .bat and .cmd if it isn't
// set), lowercased, as Go's exec.LookPath finds it; the path is in Jolt's
// /-separated form (DSL-002 rule 10).
std::optional<std::string> FindOnPath(const std::string& name, const std::string& path);

// A derivation file (.drv) the client exports for a local store path, with
// those it needs (contracts/scheduler.proto NixDerivation, DIST-005).
struct NixDerivation {
    std::string name;     // such as 4a8k2-joltpkgs-host-tools.drv
    std::string content;  // the file
    bool operator==(const NixDerivation&) const = default;
};

// An input source of an exported derivation that no Nix binary cache or the
// shared cache has, such as the store path of src = ./tools in shell.nix:
// the client pushed its NAR to the object store under the build id, and
// sends this record with the build (contracts/scheduler.proto NixSource,
// DIST-005).
struct NixSource {
    std::string name;            // such as 7f2kq-tools
    Digest nar_object{};         // BLAKE3 digest of the NAR, an object of the object store
    std::string nar_hash;        // sha256:<nix base32>
    std::uint64_t nar_size = 0;
    std::vector<std::string> references;  // names of the store paths it references, sorted
    bool operator==(const NixSource&) const = default;
};

// The build's Nix environment (DIST-005): the variables a Nix shell sets or
// changes, and the closure of the store paths they name.
struct NixEnvironment {
    struct StorePath {
        std::string name;            // such as 9w3fk2-cmake-3.30.5
        std::uint64_t nar_size = 0;  // as nix path-info reports it
        // Neither the shared cache nor a substituter of the client's Nix
        // configuration had it (StorePath.local).
        bool local = false;
        // For a local store path the client couldn't upload: the name of
        // its derivation, one of derivations (StorePath.deriver).
        std::string deriver{};
        bool operator==(const StorePath&) const = default;
    };
    EnvVars variables;               // sorted by name
    std::vector<StorePath> closure;  // sorted by name
    // The derivations of the local store paths the client couldn't upload,
    // with the closure of derivations they need, sorted by name.
    std::vector<NixDerivation> derivations;
    // The input sources of those derivations that neither the shared cache
    // nor a substituter of the client's Nix configuration has, and that the
    // client pushed to the object store, sorted by name.
    std::vector<NixSource> sources;
    std::string os, arch;            // the platform it was made on, the only one it fits
    Digest identity{};               // NixEnvironmentIdentity

    std::optional<std::string> Variable(std::string_view name) const { return EnvValue(variables, name); }
    // Whether a store path, by name, is in the closure.
    bool Holds(std::string_view name) const;
    // A file inside the closure, after its symbolic links are followed: the
    // store path it lies in and its path there (DSL-015, DSL-018); nothing
    // for a file outside it.
    std::optional<StorePathFile> Identify(const std::string& file) const;
};

// Whether a variable is one the sandbox sets itself (DSL-016's list: HOME,
// USERPROFILE, TMPDIR, TEMP, TMP, LANG, TZ, USER, LOGNAME, SystemRoot,
// NUMBER_OF_PROCESSORS and LOCALAPPDATA), which a Nix environment doesn't export.
bool SandboxVariable(std::string_view name);

// Whether a variable is one nix-shell --pure keeps from the environment it
// is started from (HOME, USER, LOGNAME, DISPLAY, TERM, IN_NIX_SHELL,
// NIX_SHELL_PRESERVE_PROMPT, TZ, PAGER, NIX_BUILD_SHELL and SHLVL), which a
// Nix environment doesn't hold (DIST-005).
bool PureShellVariable(std::string_view name);

// The variables of env -0's output: NAME=value entries, each ended by a
// NUL. Output before the first entry, such as what a shellHook prints, is
// left out: the first entry starts at its last line that starts with a
// name and =. An entry without = is left out.
EnvVars ParseNulEnvironment(std::string_view text);

// Variables as env -0 prints them.
std::string FormatNulEnvironment(const EnvVars& env);

// The variables of a Nix environment, from what nix-shell --pure <file>
// --run 'env -0' printed: all of them except those nix-shell --pure keeps
// from the client's environment (PureShellVariable) and those the sandbox
// sets (SandboxVariable), sorted by name (DIST-005).
EnvVars NixShellVariables(const EnvVars& dumped);

// The BLAKE3 digest of the sorted store path names and the sorted variables
// (contracts/scheduler.proto NixEnvironment.identity).
Digest NixEnvironmentIdentity(const NixEnvironment& e);

// Why a program failed, from its wait status (-1 if it couldn't be
// started) and its output: "exited with status 1: <first line of output>",
// "was killed by signal 9", and so on (DIST-005). Nix prints an evaluation
// error as a line "error:", a trace and "error: <reason>": then the last
// such reason is the line given.
std::string ExitReason(int wait_status, std::string_view output);

// A store closure: its store paths (/nix/store/<hash>-<name>), sorted, and
// if asked for, each one's NAR size.
struct StoreClosure {
    std::vector<std::string> paths;
    std::vector<std::uint64_t> sizes;  // one per path, or none
    bool operator==(const StoreClosure&) const = default;
};

// The closure of roots, store paths that exist, with their NAR sizes if
// sizes, kept in cache_dir (the local cache directory) under
// nix-closures/: a store path never changes, nor do a valid store path's
// references, so the closure of the same roots is the same while they
// exist. query computes it when it isn't kept, and what it gives is kept
// for this program (ProgramStamp); an entry that can't be read or parsed
// counts as missing, and is replaced. Without a cache_dir, or roots, query
// runs every time.
std::variant<StoreClosure, std::string> CachedStoreClosure(const std::string& cache_dir, const std::set<std::string>& roots, bool sizes,
                                                           const std::function<std::variant<StoreClosure, std::string>()>& query);

// A Nix environment of variables (NixShellVariables): its closure from
// nix-store --query --requisites and each store path's NAR size from
// nix-store --query --size, with the nix-store of the client's PATH
// (client, its environment), kept in cache_dir if given
// (CachedStoreClosure). Computed once per process for the same
// variables. An error names what (such as "the Nix shell \"shell.nix\""),
// nix-store and the reason: not found on PATH, or its exit status and
// first line of output (DIST-005).
std::variant<NixEnvironment, std::string> NixEnvironmentOf(EnvVars variables, const EnvVars& client, const std::string& os,
                                                           const std::string& arch, const std::string& what = "the build's Nix environment",
                                                           const std::string& cache_dir = {});

// Nix's base-32 encoding of a hash, as store paths and NAR hashes write it.
std::string NixBase32(std::string_view bytes);

// A NAR's hash as Nix writes it, sha256:<nix base32> (nix path-info,
// contracts/cache.proto NixPath.nar_hash), computed as it is fed.
class NarHasher {
public:
    NarHasher();
    ~NarHasher();
    NarHasher(const NarHasher&) = delete;
    NarHasher& operator=(const NarHasher&) = delete;
    void Write(std::string_view data);
    std::string Final();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The NAR hash of a file's content and its size; nothing if it can't be
// read.
std::optional<std::pair<std::string, std::uint64_t>> NarHashOfFile(const std::string& file);

// The Nix shell that jolt.workspace names (DSL-011, DIST-005).
struct NixShell {
    std::string root;                 // the workspace root
    std::string file;                 // relative to root, as nix { shell = ... } names it
    EnvVars client;                   // the client's environment: its PATH finds the Nix programs, which run with it
    std::string cache_dir;            // the local cache directory (CACHE-001)
    std::string os, arch;             // the client's platform
    // jolt build --probe-toolchains: nix-instantiate runs even if the
    // derivation path it gave is kept (DIST-005 rule 2, IDENT-003 rule 6).
    bool reevaluate = false;
    // Called with lines for jolt.log: whether the kept derivation path was
    // used, and if not, why nix-instantiate ran.
    std::function<void(const std::string&)> debug;
    // Called when nix-instantiate or nix-shell is about to run, rather than
    // what is kept being used (ENGINE-006 rule 23).
    std::function<void()> ran;
};

// The file of the local cache directory that keeps the variables dumped
// for a derivation path: <cache>/nix-shells/<hex BLAKE3 of the path>.
std::string NixShellDumpFile(const std::string& cache_dir, const std::string& derivation);

// The directory of the local cache directory that keeps, on Linux, the
// derivation paths nix-instantiate gave for a shell file (an absolute
// path), one per environment, with what each evaluation depended on
// (DIST-005 rule 2): <cache>/nix-derivations/<hex BLAKE3 of the file's
// path>.
std::string NixDerivationDir(const std::string& cache_dir, const std::string& file);

// The file of NixDerivationDir that keeps the entry of a client's
// environment: named by the hex BLAKE3 of its variables that are compared
// (all but NixSessionVariable's), as env -0 prints them, sorted.
std::string NixDerivationFile(const std::string& cache_dir, const std::string& file, const EnvVars& client);

// The most entries kept for a shell file; beyond it the least recently
// used is removed (DIST-005 rule 2).
inline constexpr std::size_t NixDerivationsPerShell = 8;

// Whether a variable of the client's environment changes with the
// terminal, login or nix-shell session and isn't compared before a kept
// derivation path is used (DIST-005 rule 2): PWD, OLDPWD, SHLVL, _,
// DISPLAY, WAYLAND_DISPLAY, WINDOWID, GPG_TTY, DBUS_SESSION_BUS_ADDRESS,
// XDG_RUNTIME_DIR, those starting with TERM, SSH_ or XDG_SESSION_,
// NIX_BUILD_TOP, TMPDIR, TEMPDIR, TMP and TEMP, and systemd's
// INVOCATION_ID and JOURNAL_STREAM.
bool NixSessionVariable(std::string_view name);

// The build's Nix environment, from the Nix shell jolt.workspace names
// (DIST-005): nix-instantiate <file> gives the shell's derivation path,
// which on Linux is kept with what the evaluation read, the
// nix-instantiate it ran and the client's environment, and used without
// running nix-instantiate again while they are as they were and the
// derivation file exists, one for each environment, up to
// NixDerivationsPerShell (rule 2; NixDerivationFile);
// the variables kept for it in the local cache directory, or else those
// of nix-shell --pure <file> --run 'env -0', kept there for the next
// build; and their closure (NixEnvironmentOf). nix-instantiate, nix-shell
// and nix-store are those of the client's PATH, run in the workspace root
// with the client's environment. An error, which fails the build before it
// starts, names the file or the program and the reason: the file doesn't
// exist, a program wasn't found on PATH, or its exit status and first
// line of output.
std::variant<NixEnvironment, std::string> DiscoverNixEnvironment(const NixShell& shell);

struct NixToolchain {
    // The variables of the client's environment that Nix's cc-wrapper and
    // bintools-wrapper read, sorted by name.
    std::vector<std::pair<std::string, std::string>> vars;
    // The store closures of its drivers, its archiver and the store paths
    // its variables name, sorted.
    std::vector<std::string> store_paths;
};

// Whether a path is in /nix/store.
bool InNixStore(const std::string& p);

// The Nix variables of an environment: NIX_CFLAGS_COMPILE, NIX_CFLAGS_LINK,
// NIX_LDFLAGS, NIX_HARDENING_ENABLE, NIX_ENFORCE_NO_NATIVE, NIX_STORE, and
// those whose names start with NIX_CC_WRAPPER_ or NIX_BINTOOLS_WRAPPER_.
std::vector<std::pair<std::string, std::string>> NixVariables(const std::vector<std::pair<std::string, std::string>>& env);

// The store paths that text names, as /nix/store/<hash>-<name>.
std::vector<std::string> StorePathsIn(const std::string& text);

// A Nix toolchain's variables and store paths, from the client's
// environment, with nix-store --query --requisites, kept in cache_dir if
// given (CachedStoreClosure); an error naming nix-store if that fails.
std::variant<NixToolchain, std::string> DiscoverNixToolchain(const ToolchainSpec& spec, const std::string& cache_dir = {});
// The same from the variables of env instead of this process's
// environment: a build's Nix environment (CXX-005, DIST-005).
std::variant<NixToolchain, std::string> DiscoverNixToolchain(const ToolchainSpec& spec, const EnvVars& env,
                                                             const std::string& cache_dir = {});

// The store closure of the store path file lies in, sorted, with the
// nix-store found on nix_store_path (a PATH value; this process's PATH if
// empty), kept in cache_dir if given (CachedStoreClosure): a go toolchain
// from Nix (IDENT-001). An error names what, file and nix-store.
std::variant<std::vector<std::string>, std::string> StoreClosureOf(const std::string& file, const std::string& what,
                                                                             const std::string& cache_dir = {},
                                                                             const std::string& nix_store_path = {});

// Its identity: kind, version, the names of its store paths and its
// variables (CXX-005, IDENT-001).
Digest NixToolchainIdentity(const ToolchainSpec& spec, const NixToolchain& nix);

// The -L directories of NIX_LDFLAGS, in order (DSL-018, CXX-005).
std::vector<std::string> NixLibraryDirs(const NixToolchain& nix);

}  // namespace jolt::ident
