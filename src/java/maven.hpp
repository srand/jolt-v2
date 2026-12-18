// A java toolchain's Maven artifacts (JAVA-001): Maven coordinates and
// versions, the lock file that pins the resolved graph with the sha256 of
// every jar, and the java.artifacts job, which Jolt performs itself,
// fetching the lock's jars from a Maven repository and checking their
// hashes. jolt generate maven.lock (JAVA-002) resolves the graph and writes the lock
// (resolve.hpp).
#pragma once

#include "download/download.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::java {

// <groupId>:<artifactId>[:<version>[:<classifier>]].
struct Coordinate {
    std::string group, artifact, version, classifier;
    // <groupId>:<artifactId>
    std::string GA() const { return group + ":" + artifact; }
    // <groupId>:<artifactId>:<classifier>, which gets one version in a lock
    // (JAVA-002 rule 4).
    std::string Id() const { return classifier.empty() ? GA() : GA() + ":" + classifier; }
    // The lock's key: <groupId>:<artifactId>:<version>[:<classifier>]
    // (JAVA-001 rule 5).
    std::string Key() const { return GA() + ":" + version + (classifier.empty() ? std::string() : ":" + classifier); }
    // The jar's path in a repository's Maven layout:
    // <groupId with . as />/<artifactId>/<version>/<artifactId>-<version>[-<classifier>].jar
    std::string JarPath() const;
    // The directory of the version, and of the artifact, in that layout.
    std::string VersionDir() const;
    std::string ArtifactDir() const;
    friend bool operator==(const Coordinate&, const Coordinate&) = default;
};

// An entry of a definition's artifacts or boms, <groupId>:<artifactId>:<version>,
// or <groupId>:<artifactId> where versionless is allowed; nothing if it isn't
// of that form. Each part is non-empty and holds no whitespace and no ":".
std::optional<Coordinate> ParseCoordinate(std::string_view text, bool versionless = false);

// A lock key, <groupId>:<artifactId>:<version>[:<classifier>].
std::optional<Coordinate> ParseKey(std::string_view key);

// A version that ends in -SNAPSHOT (JAVA-001 rule 4, JAVA-002 rule 7).
bool IsSnapshot(std::string_view version);
// A version range, as [1.0,2.0) or (,1.0] (JAVA-001 rule 4).
bool IsRange(std::string_view version);

// Compares two versions as Maven's ComparableVersion does: numbers by
// value (1.10 after 1.9), qualifiers alpha < beta < milestone < rc <
// snapshot < release < sp, others after those by text (2.0-rc1 before
// 2.0); trailing zeros don't count (1.0 equals 1). Negative, zero or
// positive.
int CompareVersions(std::string_view a, std::string_view b);

// A version range: a union of intervals, each with bounds that may be
// open, closed or missing.
struct VersionRange {
    struct Interval {
        std::string lower, upper;  // empty: unbounded
        bool lower_closed = false, upper_closed = false;
    };
    std::vector<Interval> intervals;
    bool Contains(std::string_view version) const;
};
// A range as POMs write it: [1.0,2.0), [1.5], (,1.0],[1.2,), or several
// joined by commas; nothing if it isn't one.
std::optional<VersionRange> ParseRange(std::string_view text);

// The definition's settings of JAVA-001 rule 4, checked: a list of errors,
// each naming the entry (the definition and location are the caller's).
struct EntryError {
    std::size_t list = 0;   // 0 artifacts, 1 boms, 2 exclusions
    std::size_t index = 0;  // the entry's index in its list
    std::string message;
};
std::optional<EntryError> CheckEntries(const std::vector<std::string>& artifacts, const std::vector<std::string>& boms,
                                       const std::vector<std::string>& exclusions);

// The lock's input_hash (JAVA-001 rule 5): the sha256 of the definition's
// artifacts, boms and exclusions, each sorted, in lower-case hexadecimal.
std::string InputHash(std::vector<std::string> artifacts, std::vector<std::string> boms, std::vector<std::string> exclusions);

// The lock file of JAVA-001 rule 5.
struct LockEntry {
    Coordinate coordinate;
    std::string sha256;              // of its jar
    std::vector<std::string> deps;  // the keys it depends on directly
};
struct Lock {
    std::string input_hash;
    std::map<std::string, LockEntry> entries;  // by key

    // The entry of <groupId>:<artifactId>, the one without a classifier if
    // there are several; null if it has none.
    const LockEntry* Find(std::string_view ga) const;
    // The keys of the entries keys depend on in the lock's graph, with
    // keys themselves, each once, in sorted order.
    std::vector<std::string> Closure(const std::vector<std::string>& keys) const;
};

// Why a lock file can't be used: its line, for invalid JSON, or the field
// that is wrong, and why (JAVA-001 rule 6).
struct LockError {
    int line = 0;
    std::string field;
    std::string message;
    std::string String() const;
};

// The lock in text: format version 1, an input_hash, and entries whose
// keys, hashes and deps are well-formed and whose deps name entries.
std::variant<Lock, LockError> ParseLock(std::string_view text);

// The lock's canonical text (JAVA-002 rule 5): keys sorted, two spaces of
// indentation and a newline at the end.
std::string WriteLock(const Lock& lock);

// The lock file of a toolchain checked against its definition's artifacts,
// boms and exclusions as they are now (JAVA-001 rule 6): an error naming the
// toolchain, the lock file and the reason, and saying to run jolt generate
// maven.lock <toolchain>; text is nothing if the file doesn't exist.
std::variant<Lock, std::string> CheckLock(const std::optional<std::string>& text, const std::string& toolchain, const std::string& lock_path,
                                          const std::vector<std::string>& artifacts, const std::vector<std::string>& boms,
                                          const std::vector<std::string>& exclusions);

// Maven Central, the repository of a definition that sets none (JAVA-001
// rule 4).
inline constexpr const char* DefaultRepository = "https://repo.maven.apache.org/maven2";
// A repository without its trailing slashes.
std::string RepositoryOf(std::string_view url);
// Whether url is an https URL (SEC-INV-001).
bool HttpsUrl(std::string_view url);

// The fields of the java.artifacts job: its lock file's workspace path, for
// errors, and its repository; and the job file that holds the lock's text.
inline constexpr const char* LockPathField = "lock";
inline constexpr const char* RepositoryField = "repository";
inline constexpr const char* LockFile = "jolt-maven.lock";
// The output of the java.artifacts job: the jars at their paths in the
// Maven layout, below this directory.
inline constexpr const char* ArtifactsDir = "repository";

// Fetches the jar of each entry of the lock from repository, at its path in
// the Maven layout, into dir at the same path, and checks its sha256
// against the entry's (JAVA-001 rules 7 and 9). An error names the
// artifact, its version and the reason: for a hash that differs, the
// expected and the actual one; for a repository that answers with an
// error, the URL. fetched, if given, gets the URLs fetched.
std::optional<std::string> FetchJars(const Lock& lock, const std::string& repository, const std::string& dir, const std::string& tmp,
                                     const download::Options& o, std::vector<std::string>* fetched = nullptr);

}  // namespace jolt::java
