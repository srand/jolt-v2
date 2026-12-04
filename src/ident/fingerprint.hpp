// Job fingerprints (IDENT-001): the BLAKE3 hash of an unambiguous encoding
// of the fingerprint format version and exactly the influences
// IDENT-INV-001 lists.
#pragma once

#include "dsl/value.hpp"
#include "ident/index.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::ident {

// 1 in the first release; changes only when a release changes how
// fingerprints are computed (IDENT-001).
inline constexpr int FormatVersion = 1;

// A file as fingerprints see it: its path relative to the workspace (or an
// artifact's root), its content and whether it is executable; a symbolic
// link by its target string, never followed (IDENT-001); an empty directory
// of a dependency's artifact by its path alone (CACHE-005).
struct FileId {
    std::string path;
    Digest content{};
    bool executable = false;
    std::optional<std::string> link_target;
    bool directory = false;
};

// Identifies root/rel; an error if it doesn't exist or can't be read.
std::variant<FileId, std::string> IdentifyFile(const std::string& root, const std::string& rel, WorkspaceIndex* index = nullptr);

// What a toolchain's identity covers (IDENT-001).
struct ToolchainSpec {
    std::string kind;     // gcc, clang or msvc
    std::string version;  // as the driver reports it
    std::vector<std::string> programs;      // the drivers, the archiver and every program they run
    std::vector<std::string> include_dirs;  // its default include directories
    std::optional<std::string> sysroot;
    std::vector<std::string> runtime_files; // C and C++ runtime files it links with
    std::string cc, cxx, ar;                // the C and C++ drivers and the archiver, among programs
    // Where the driver looks for the programs it runs and the files it
    // links, in order, as -print-search-dirs reports them, and its target.
    std::vector<std::string> program_dirs = {};
    std::vector<std::string> library_dirs = {};
    std::string target = {};
    // clang's dependency scanner, clang-scan-deps, beside its driver, among
    // programs if it is there (CXX-006).
    std::string scan_deps = {};
};

// The file the driver's -print-file-name gives for name: the first regular
// file of that name in its library directories, if any.
std::optional<std::string> FindLibraryFile(const ToolchainSpec& spec, const std::string& name);

std::variant<Digest, std::string> ToolchainIdentity(const ToolchainSpec& spec);

// ToolchainIdentity, computed once per machine and kept in dir: reused
// until the size or modification time of a file it covers changes
// (IDENT-001).
std::variant<Digest, std::string> CachedToolchainIdentity(const ToolchainSpec& spec, const std::string& dir);

// Environment variables, by name and value, set over this process's.
using EnvOverlay = std::vector<std::pair<std::string, std::string>>;

// Asks a gcc or clang driver for what its identity covers. With env, the
// driver runs with those variables and programs are found on its PATH: a
// build's Nix environment (CXX-005, DIST-005). The C driver is cc_driver,
// if given, as a toolchain definition names it (DSL-023), and otherwise
// the one beside the C++ driver.
std::variant<ToolchainSpec, std::string> DiscoverGnuToolchain(const std::string& kind, const std::string& cxx_driver,
                                                              const EnvOverlay* env = nullptr, const std::string& cc_driver = {});

// ---- What toolchain discovery finds, kept per machine (IDENT-001, CXX-005)

// The running program, by its path, size and modification time: a cache
// entry of what this program computed is used only by the same build of
// it. Empty where it can't be known, and nothing is then cached.
std::string ProgramStamp();

// Writes file: to a file of its own, then renamed over it, so that a
// reader never sees half of one. False if it couldn't; a cache that isn't
// written is only computed again.
bool WriteCacheFile(const std::string& file, std::string_view content);

// Whether every file and directory a spec names lies in /nix/store and
// still exists: store paths are immutable, so such a spec stays what
// discovery finds while they exist.
bool StoreOnlyToolchainSpec(const ToolchainSpec& spec);

// What DiscoverGnuToolchain's result depends on, as a cache key: this
// program (ProgramStamp), the kind, the drivers as given, env, and the
// variables of this process's environment that a driver, its wrapper or
// the linker reads (PATH, LANG, CPATH, LIBRARY_PATH, and those starting
// with NIX_, GCC_, LC_, LD_, ...) that env doesn't set. Nothing when the
// result may depend on files outside /nix/store: a driver given by a path
// outside it, or a directory of the PATH it searches outside it.
std::optional<std::string> ToolchainSpecKey(const std::string& kind, const std::string& cxx_driver, const EnvOverlay* env,
                                            const std::string& cc_driver);

// The spec kept in dir for key, if it is there, intact and
// StoreOnlyToolchainSpec; or else discover's, kept for key if it is
// StoreOnlyToolchainSpec. An entry that can't be read or parsed counts as
// missing, and is replaced.
std::variant<ToolchainSpec, std::string> CachedToolchainSpec(const std::string& dir, const std::string& key,
                                                             const std::function<std::variant<ToolchainSpec, std::string>()>& discover);

// DiscoverGnuToolchain, kept in dir (the local cache directory) for a
// toolchain whose files all lie in /nix/store, such as a Nix shell's
// (ToolchainSpecKey, CachedToolchainSpec); discovered every time for any
// other.
std::variant<ToolchainSpec, std::string> CachedDiscoverGnuToolchain(const std::string& kind, const std::string& cxx_driver,
                                                                    const EnvOverlay* env, const std::string& cc_driver,
                                                                    const std::string& dir);

// One argument of a command: text, a placeholder (stays symbolic), a
// workspace path, or a file another job generates.
struct ArgPart {
    enum class Kind { text, placeholder, path, generated };
    Kind kind = Kind::text;
    std::string text;      // the text, placeholder name, workspace path, or path relative to the producer's ${out}
    Digest producer{};     // for generated: the producing job's fingerprint
};
using Arg = std::vector<ArgPart>;

// A generated file among a job's inputs: the producing job's fingerprint
// and the file's path relative to its ${out}.
struct GeneratedInput {
    Digest producer{};
    std::string path;
};

// A tool a job's commands run (DSL-008): the files of its task's bin
// artifact, and which of them is the executable.
struct ToolInfluence {
    std::string name;
    std::string program;                  // its program's path among the files, if it has one
    std::vector<std::pair<std::string, std::string>> programs;  // named programs and their paths, any order
    std::vector<GeneratedInput> generated;  // files other jobs produce, any order
    std::vector<FileId> files;            // workspace files, any order
};

// A file inside the build's Nix environment (DIST-005): the store path it
// lies in, by name (9w3fk2-cmake-3.30.5), and its path within it (bin/cmake),
// after its symbolic links are followed.
struct StorePathFile {
    std::string store_path;
    std::string path;
    bool operator==(const StorePathFile&) const = default;
    auto operator<=>(const StorePathFile&) const = default;
};

struct JobInfluences {
    int format_version = FormatVersion;
    std::string kind;                          // job, cxx.compile, ...
    std::string task;
    std::vector<std::pair<std::string, dsl::Value>> params;       // in declaration order
    std::vector<std::pair<std::string, dsl::Value>> config_reads; // attributes read, any order
    std::string target_os;
    std::string target_arch;
    Digest toolchain{};
    std::vector<FileId> inputs;                // any order
    std::vector<GeneratedInput> generated;     // any order
    std::vector<Arg> run;                      // in order
    std::vector<std::string> outputs;          // in order
    std::vector<std::pair<std::string, std::string>> env;    // declared variables and their values, any order
    std::vector<std::pair<std::string, Digest>> hosts;       // host programs: name and executable hash, any order
    // Host programs, system programs and system libraries identified inside
    // the build's Nix environment by store path name instead of content
    // (DSL-015, DSL-018, CMAKE-001, DIST-005), named as in hosts; any order.
    // A name is in hosts or here, not both.
    std::vector<std::pair<std::string, StorePathFile>> store_hosts;
    std::vector<ToolInfluence> tools;                         // any order
    // For a compile: its candidate headers, by path only (IDENT-002), any order.
    std::vector<std::string> candidate_headers;
    // The names of the capabilities its rule grants it, such as "network"
    // (SANDBOX-004), any order.
    std::vector<std::string> caps;
    // For a job of a configuration with a root (SANDBOX-008): the digest of
    // the image whose root file system it runs in, which identifies the
    // toolchain, host programs and system libraries found inside it.
    std::string root;
    std::string salt;   // the build's --salt (ENGINE-008), if any
    std::string taint;  // the build's --force taint (ENGINE-007), for a job of a requested task instance
};

// A header a compile read, as an include record lists it (IDENT-002).
struct ReadHeader {
    std::string path;
    Digest hash{};
    bool operator==(const ReadHeader&) const = default;
};

// A compile's fingerprint: its base fingerprint and the candidate headers
// it read, by path and content (IDENT-002).
Digest CompileFingerprint(const Digest& base, std::vector<ReadHeader> read);

Digest Fingerprint(const JobInfluences& j);

// One influence whose value differs between two descriptions of a job, as
// a worker reports it on a fingerprint mismatch (CACHE-INV-004, ADR-0006):
// named after IDENT-INV-001's list, as "toolchain", "input lib/a.cpp" or
// "host python3", with each side's value as text for people, digests in
// hex, and "(none)" where a side doesn't have it.
struct InfluenceDifference {
    std::string name;
    std::string a, b;
    bool operator==(const InfluenceDifference&) const = default;
};

// The influences that differ between a and b, compared field by field as
// Fingerprint encodes them, fields of any order by name: empty when the
// two fingerprints are equal, and naming what differs when they aren't.
std::vector<InfluenceDifference> DiffInfluences(const JobInfluences& a, const JobInfluences& b);

// The encoding of a value, as fingerprints use it.
void EncodeValue(Encoder& e, const dsl::Value& v);

}  // namespace jolt::ident
