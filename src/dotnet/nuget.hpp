// The NuGet packages of a dotnet toolchain (DOTNET-001): the entries of its
// definition's packages, NuGet's versions, version ranges and target
// frameworks, its lock file, and the dotnet.packages job, which Jolt
// performs itself: it reads the feed's service index, fetches each locked
// package's .nupkg from the feed's package base address, checks its
// sha512 and extracts it, without running any command or any code of the
// packages.
#pragma once

#include "download/download.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::dotnet {

// ---- versions (NuGet's SemVer 2.0 versions with a fourth part)

struct Version {
    long long major = 0, minor = 0, patch = 0, revision = 0;
    std::vector<std::string> release;  // the prerelease labels, as written
    bool operator==(const Version&) const = default;
};

// An exact version, such as 13.0.3, 1.0, 1.2.3.4 or 2.0.0-beta.1+build:
// one to four numbers, a prerelease after "-" and build metadata after "+",
// which is ignored. Nothing for anything else, such as a floating version
// (13.*) or a range ([13.0,14.0)).
std::optional<Version> ParseVersion(std::string_view text);

// NuGet's normalized form: three numbers, a fourth only if it isn't 0, and
// the prerelease; no build metadata (1.0 is 1.0.0, 1.2.3.0 is 1.2.3).
std::string Normalize(const Version& v);

// -1, 0 or 1 as a is before, equal to or after b, as NuGet compares them:
// by the numbers, then a prerelease before its release, prerelease labels
// compared one by one, numbers numerically and before other labels, which
// are compared without regard to case.
int Compare(const Version& a, const Version& b);

// A version range of a .nuspec dependency: 1.0 ([1.0, )), [1.0], (1.0,),
// [1.0,2.0), (,2.0] and so on.
struct Range {
    std::optional<Version> min, max;
    bool min_inclusive = false, max_inclusive = false;
};
std::optional<Range> ParseRange(std::string_view text);
bool Satisfies(const Range& r, const Version& v);
// As NuGet prints one: [1.5.0, ), [1.2.0, 1.3.0), [1.0.0], (, 2.0.0].
std::string FormatRange(const Range& r);

// ---- target frameworks

// A target framework, from a short folder name (net8.0, net462,
// netstandard2.0, netcoreapp3.1) or a .nuspec's long name (.NETStandard2.0,
// .NETCoreApp3.1, .NETFramework4.6.2).
struct Framework {
    // net (net5.0 and later), netcoreapp, netstandard, netframework, or
    // other (a platform-specific framework such as net6.0-windows, and
    // anything else: compatible with nothing).
    std::string family;
    int major = 0, minor = 0;
    std::string text;  // as written
};
Framework ParseFramework(std::string_view text);

// Whether text is net<major>.<minor> with major 5 or later (DOTNET-001 rule 5).
bool ValidTargetFramework(std::string_view text);

// Of candidates, the index of the one nearest compatible with target, as
// NuGet chooses it (DOTNET-002 rule 3): the same netX.Y or a lower net5.0
// or later, then netcoreappX.Y, then netstandardX.Y, each the highest
// version first; nothing if none is compatible.
std::optional<std::size_t> Nearest(const Framework& target, const std::vector<Framework>& candidates);

// ---- the definition's packages (DOTNET-001 rule 5)

// An entry <id>/<version>, such as "Newtonsoft.Json/13.0.3".
struct PackageSpec {
    std::string id;       // as written
    std::string version;  // as written
    Version parsed;
};
// The entry, or why it isn't one: not of that form, or a version that
// isn't exact.
std::variant<PackageSpec, std::string> ParsePackageSpec(std::string_view entry);

// A package ID as NuGet compares them and as the feed's paths have it:
// lower case.
std::string Lower(std::string_view id);

// The sha256, in hexadecimal, of the definition's packages, sorted, and its
// target_framework: each entry and then the target framework on a line of
// its own (DOTNET-001 rule 6).
std::string InputHash(std::vector<std::string> packages, const std::string& target_framework);

// The source a dotnet.packages job fetches from without client.conf's
// (DOTNET-001 rule 9).
inline constexpr const char* DefaultSource = "https://api.nuget.org/v3/index.json";

// ---- the lock file (DOTNET-001 rule 6)

struct LockEntry {
    std::string id;       // as its .nuspec spells it
    std::string version;  // normalized
    std::string sha512;   // of its .nupkg, in base64
    std::vector<std::string> deps;  // the keys of the entries it depends on directly
    std::string Key() const { return id + "/" + version; }
};

struct Lock {
    std::string target_framework;
    std::string input_hash;
    std::map<std::string, LockEntry> entries;  // by key
};

// Why a lock file can't be used: its line, or the field, and why.
struct LockError {
    int line = 0;       // 0 if it names a field instead
    std::string field;  // empty if it names a line
    std::string message;
};

// The lock file's text read as the format of DOTNET-001 rule 6, version 1,
// with every entry's deps naming entries of the lock.
std::variant<Lock, LockError> ParseLock(std::string_view text);

// The lock file's text: canonical JSON, keys sorted, two spaces of
// indentation and a newline at the end (DOTNET-002 rule 7).
std::string WriteLock(const Lock& lock);

// The entry of the lock with this package ID, compared without regard to
// case; null if it has none.
const LockEntry* FindPackage(const Lock& lock, std::string_view id);

// The keys of the entries that the entries with these keys depend on in
// the lock's graph, with themselves, each once, sorted.
std::vector<std::string> Closure(const Lock& lock, const std::vector<std::string>& keys);

// The lock of a toolchain as the client checks it before the build
// (DOTNET-001 rule 7): text is the lock file's content, nothing if it
// doesn't exist. An error names the toolchain, the lock file and why, and
// says to run jolt generate nuget.lock <toolchain>.
std::variant<Lock, std::string> CheckLock(const std::string& toolchain, const std::string& lock_path, const std::optional<std::string>& text,
                                          const std::vector<std::string>& packages, const std::string& target_framework);

// ---- the feed

// The package base address (PackageBaseAddress/3.0.0) a service index
// names, with a trailing "/"; nothing if it names none or isn't JSON.
std::optional<std::string> PackageBaseAddress(std::string_view service_index);

// The URLs below a package base address (lower-case IDs and versions).
std::string NupkgUrl(const std::string& base, std::string_view id, std::string_view version);
std::string NuspecUrl(const std::string& base, std::string_view id, std::string_view version);
std::string VersionsUrl(const std::string& base, std::string_view id);

// The sha512 of data in base64, as NuGet writes a package's contentHash.
std::string Sha512Base64(std::string_view data);

// The bytes of url, as a page or file Jolt reads: an error names the url.
std::variant<std::string, std::string> Get(const std::string& url, const std::string& tmp_file, const download::Options& o);

// The source's package base address, read from its service index; an
// error names the source.
std::variant<std::string, std::string> BaseAddressOf(const std::string& source, const std::string& tmp_file, const download::Options& o);

// The entries of a .nupkg, each a path below the package's directory, or
// the first that can't be extracted: a path that is absolute, contains ..
// or is a link, or an archive that isn't a valid zip archive.
std::variant<std::vector<std::string>, std::string> NupkgEntries(const std::string& file);

// Extracts a .nupkg into dir, refusing what NupkgEntries refuses; an error
// names the entry or why the archive can't be read.
std::optional<std::string> ExtractNupkg(const std::string& file, const std::string& dir);

// The dotnet.packages job, after the client set its source (DOTNET-001
// rules 8 to 10): fetches the .nupkg of every entry of the lock from the
// source's package base address into tmp, checks its sha512 and extracts
// it into dir at <id>/<version>/ in lower case. fetched, if given, gets
// the URLs fetched. An error names the package, its version and the
// reason.
std::optional<std::string> FetchPackages(const Lock& lock, const std::string& source, const std::string& dir, const std::string& tmp,
                                         const download::Options& o, std::vector<std::string>* fetched = nullptr);

// ---- packages' contents

// The dependency groups of a .nuspec: each its target framework (empty
// for a group without one, or for dependencies outside any group) and the
// dependencies it lists, each an ID and a range as written.
struct NuspecDependency {
    std::string id;
    std::string range;  // empty: any version
};
struct NuspecGroup {
    std::string target_framework;
    std::vector<NuspecDependency> deps;
};
struct Nuspec {
    std::string id;
    std::string version;
    std::vector<NuspecGroup> groups;
    bool has_groups = false;  // its dependencies are in groups
};
// The .nuspec's metadata, or why it isn't valid XML of a .nuspec.
std::variant<Nuspec, std::string> ParseNuspec(std::string_view xml);

// The dependencies that apply for target (DOTNET-002 rule 3): those of the
// group whose framework is the nearest compatible, or else of the group
// without one; none if neither.
std::vector<NuspecDependency> DependenciesFor(const Nuspec& n, const Framework& target);

// The frameworks of the folders below folder (lib or ref) of a package's
// entries, as written, sorted; "" for files directly in the folder.
std::vector<std::string> AssetFrameworks(const std::vector<std::string>& entries, std::string_view folder);

// The .dll files of a package's folder (lib or ref) for the nearest
// framework compatible with target, as paths below the package's
// directory, sorted; nothing if the folder has no compatible framework,
// an empty list if that framework's folder holds no .dll (as _._ marks).
std::optional<std::vector<std::string>> AssetsFor(const std::vector<std::string>& entries, std::string_view folder, const Framework& target);

}  // namespace jolt::dotnet
