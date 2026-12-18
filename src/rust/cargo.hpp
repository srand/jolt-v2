// What Jolt reads of a Cargo workspace (RUST-001, RUST-002, RUST-003): the
// TOML of Cargo.toml and Cargo.lock, the packages of a workspace and their
// directories, a package's binaries, and the crates Cargo.lock locks, which
// the rust.crates job fetches and checks against their checksums.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::rust {

// ---- TOML, as far as Cargo.toml and Cargo.lock use it

// A TOML value: a string, an integer, a float, a boolean, a date (kept as
// written), an array or a table. Tables keep their keys in order.
struct Toml {
    enum class Kind { string, integer, floating, boolean, datetime, array, table };
    Kind kind = Kind::table;
    std::string text;  // a string's value; an integer's, float's or date's text
    bool b = false;
    std::vector<Toml> items;                          // an array's
    std::vector<std::pair<std::string, Toml>> keys;  // a table's, in order

    // A table's value of key, or null.
    const Toml* Find(std::string_view key) const;
    // Through dotted parts: Path({"package", "name"}).
    const Toml* Path(std::initializer_list<std::string_view> parts) const;
    // A string value, or nothing.
    std::optional<std::string> String() const;
};

struct TomlError {
    int line = 0;
    std::string message;
};

// The document's root table; an error names the line.
std::variant<Toml, TomlError> ParseToml(std::string_view text);

// ---- Cargo.lock

// A package of Cargo.lock: its name, version, source ("" for a package of
// the workspace or a path dependency) and checksum ("" if none).
struct LockedPackage {
    std::string name;
    std::string version;
    std::string source;
    std::string checksum;
};

// The packages of a Cargo.lock, in its order, with the checksums of a
// version 1 file's [metadata] table filled in; an error names the line.
std::variant<std::vector<LockedPackage>, TomlError> ParseCargoLock(std::string_view text);

// Whether a source of Cargo.lock is crates.io's registry.
bool IsCratesIo(const std::string& source);

// A crate to fetch and its SHA-256: from crates.io, or from the
// alternative registry of a sparse+https:// source of Cargo.lock
// (DOWNLOAD-003 rule 4).
struct Crate {
    std::string name;
    std::string version;
    std::string checksum;
    std::string registry;  // the source of Cargo.lock, "" for crates.io
};

// The file of a rust.crates job's output, beside the crates, that lists the
// sources of the alternative registries its crates come from, one per line
// (DOWNLOAD-003 rule 4): cargo jobs replace each with the crates, as they
// do crates.io. cargo's directory sources skip names starting with ".".
inline constexpr const char* RegistriesFile = ".jolt-registries";

// The URL of a crate in an alternative registry whose config.json gives dl
// (cargo's registry index format): dl with {crate}, {version}, {prefix},
// {lowerprefix} and {sha256-checksum} replaced, or dl/{crate}/{version}/download
// if it has none of them.
std::string AlternativeCrateURL(const std::string& dl, const Crate& c);

// The crates of Cargo.lock to fetch: each package whose source is crates.io
// (RUST-003) or a sparse+https:// alternative registry (DOWNLOAD-003 rule
// 4). An error naming the package, its version and lock (the workspace
// path of Cargo.lock, for messages): a git source, another registry, a
// package without a checksum, or a checksum that isn't 64 lower-case
// hexadecimal characters.
std::variant<std::vector<Crate>, std::string> Plan(const std::vector<LockedPackage>& packages, const std::string& lock);

// Where crates.io serves a crate (RUST-003).
inline constexpr const char* CratesURL = "https://static.crates.io/crates";
std::string CrateURL(const Crate& c);

// The directory of a crate in the layout of cargo vendor: <name>-<version>.
std::string VendorDir(const Crate& c);

// The .cargo-checksum.json of a vendored crate: the SHA-256 of each of its
// files, by path relative to its directory, and the crate's checksum.
std::string CargoChecksumJson(const std::vector<std::pair<std::string, std::string>>& file_sums, const std::string& package);

// ---- Cargo.toml and the workspace's packages

// A package of a workspace: its name, its directory (a workspace path, ""
// for the workspace root) and its binaries.
struct Package {
    std::string name;
    std::string dir;
    std::vector<std::string> bins;
};

// What a task's rust jobs need of a Cargo workspace (RUST-001 rule 3): the
// workspace's packages, from Cargo.toml's [package] and [workspace]
// members (glob patterns, without those of exclude), and the path
// dependencies inside the workspace directory, which are members too.
struct Workspace {
    std::string dir;  // its workspace path, "" for the root
    std::vector<Package> packages;
};

// The files a reading needs: the text of a workspace file, if it can be
// read, and the files below a workspace directory, sorted (as glob finds them).
struct Files {
    std::function<std::optional<std::string>(const std::string& path)> read;
    std::function<std::vector<std::string>(const std::string& dir)> below;
};

// The workspace whose Cargo.toml is in dir. An error names the file: no
// Cargo.toml, TOML that can't be read, a package without a name, a path
// dependency outside dir (RUST-003 rule 5, naming the package and dir's
// Cargo.lock).
std::variant<Workspace, std::string> ReadWorkspace(const std::string& dir, const Files& files);

// The binaries of a package whose manifest is m, in dir (a workspace path):
// its [[bin]] targets, and unless autobins = false src/main.rs (named after
// the package), src/bin/<name>.rs and src/bin/<name>/main.rs.
std::vector<std::string> Binaries(const Toml& m, const std::string& name, const std::string& dir, const std::vector<std::string>& below);

// The files of the workspace that its jobs read (RUST-001 rule 3):
// Cargo.toml and Cargo.lock of the workspace, and every file below the
// directories of its packages but those below the workspace's target
// directory <dir>/target, cargo's own output. Sorted.
std::vector<std::string> InputFiles(const Workspace& w, const std::vector<std::string>& below);

}  // namespace jolt::rust
