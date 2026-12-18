// The npm dependencies of a Node.js package (NODE-001): its
// package-lock.json, the registry its tarballs come from, and the primitive
// npm.packages, which Jolt performs itself: it reads the lock, fetches the
// tarball of every package entry it lists from the job's registry over
// HTTPS, checks each against its sha512 integrity and writes it into an
// npm cache (cacache's content-v2 layout), from which npm ci --offline
// installs. No command runs and no job gets network access.
#pragma once

#include "download/download.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::node {

// ---- the registry (NODE-001 rule 4)

// The registry when npm_config_registry is unset or empty.
inline constexpr const char* DefaultRegistry = "https://registry.npmjs.org/";

// The host whose resolved URLs are fetched from the job's registry.
inline constexpr const char* PublicRegistryHost = "registry.npmjs.org";

// The registry a job fetches from, given the value of the client's
// npm_config_registry: the default one when it is empty; otherwise an
// https URL, ending with "/". Any other value is an error naming
// npm_config_registry and the value.
std::variant<std::string, std::string> RegistryURL(const std::string& npm_config_registry);

// ---- package-lock.json

// A package entry of a lock's "packages", except the root ("").
struct LockedPackage {
    std::string key;        // as written: node_modules/left-pad, packages/ui/node_modules/x, packages/ui
    std::string name;       // the package's name: its "name", or the part of key after its last node_modules/
    std::string version;    // "" if the entry has none
    std::string resolved;   // "" if the entry has none
    std::string integrity;  // as written, "" if the entry has none
    bool link = false;      // a link to a directory of the project (an npm workspace)
    bool bundled = false;   // inBundle: inside another package's tarball
    bool optional = false;  // optional or devOptional
    std::vector<std::string> os, cpu;  // its "os" and "cpu" lists, as written
};

struct Lock {
    int version = 0;  // lockfileVersion: 2 or 3
    std::vector<LockedPackage> packages;
};

// The package entries of a package-lock.json, or why it can't be used: it
// isn't JSON, or its lockfileVersion isn't 2 or 3 (NODE-001 rule 5).
std::variant<Lock, std::string> ParseLock(std::string_view text);

// The workspaces a package.json names (its "workspaces", a list, or an
// object's "packages" list), as written; an error if it can't be read.
std::variant<std::vector<std::string>, std::string> Workspaces(std::string_view package_json);

// The scripts a package.json names, sorted; nothing if it can't be read.
std::optional<std::vector<std::string>> Scripts(std::string_view package_json);

// ---- npm.packages

// A tarball to fetch.
struct Tarball {
    std::string name, version;
    std::string url;     // in the job's registry
    std::string sha512;  // base64, from the entry's integrity
};

// The tarballs a lock needs from registry (an https URL ending with "/"),
// each once: one per entry that has a resolved URL or a version, a resolved
// URL of registry.npmjs.org fetched from the registry under the same path
// (NODE-001 rule 4). Links to directories below the project and bundled
// entries need none. An error names the package, its version and the
// reason: an entry without integrity or with only a sha1 one, a resolved
// URL outside the registry, a dependency from git, and a file: or link:
// dependency that names a directory outside the project (rule 5).
//
// With an os and a cpu as npm names them (NpmOs, NpmCpu), the optional
// packages whose os or cpu lists exclude them are left out, as npm ci
// doesn't install them there (rule 3).
std::variant<std::vector<Tarball>, std::string> Plan(const Lock& lock, const std::string& registry, const std::string& os = {},
                                                    const std::string& cpu = {});

// npm's name of a configuration's os (linux, darwin, win32) and arch (x64,
// arm64, ...), or the name itself when npm has no other.
std::string NpmOs(const std::string& os);
std::string NpmCpu(const std::string& arch);

// Whether an os or cpu list of package.json allows value: an empty list
// allows any; "!x" excludes x; a list with names that don't start with "!"
// allows only those.
bool PlatformAllows(const std::vector<std::string>& list, const std::string& value);

// The sha512 of an integrity (a Subresource Integrity string of one or
// more hashes separated by spaces), base64; nothing if it has none.
std::optional<std::string> Sha512Of(std::string_view integrity);

// Where npm's cache holds the content whose sha512 is sha512 (base64),
// relative to the cache directory: _cacache/content-v2/sha512/<2>/<2>/<rest>
// of its hex digits; nothing for a value that isn't base64 of 64 bytes.
std::optional<std::string> ContentPath(const std::string& sha512);

// The base64 of the sha512 of data.
std::string Sha512Base64(std::string_view data);

// Fetches every tarball into the npm cache dir, checking each against its
// sha512; tmp is for downloads. An error names the package, its version
// and the reason: both hashes for a mismatch, the status or error for a
// registry that can't be reached or answers with an error.
std::optional<std::string> FetchTarballs(const std::vector<Tarball>& tarballs, const std::string& dir, const std::string& tmp,
                                         const download::Options& o);

}  // namespace jolt::node
