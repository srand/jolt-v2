// Helm charts as Jolt reads them (K8S-002, K8S-005): Chart.yaml and its
// dependencies, a chart repository's index.yaml, semantic versions and the
// constraints that choose them, the lock file jolt.helm.lock that pins
// every dependency by its digest, and the fetches of helm.pull jobs and of
// jolt generate helm.lock, from OCI registries and HTTP(S) repositories.
#pragma once

#include "download/download.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::k8s {

// ---- Semantic versions

struct Version {
    std::uint64_t major = 0, minor = 0, patch = 0;
    std::vector<std::string> pre;  // the pre-release's identifiers
    std::string text;              // as written
};
// A version as Helm reads one: an optional v, then major[.minor[.patch]],
// an optional -pre-release and +build.
std::optional<Version> ParseVersion(std::string_view s);
// <0, 0 or >0, by semantic version precedence; build metadata is ignored.
int Compare(const Version& a, const Version& b);

// A version constraint, as Chart.yaml's dependencies write them (^1.2,
// ~1.2.3, >=1.0 <2.0, 1.x, 1.2 - 1.4, a || b); nothing if it isn't one.
class Constraint {
public:
    static std::optional<Constraint> Parse(std::string_view s);
    bool Matches(const Version& v) const;
    // Whether it names a pre-release, which only then are chosen.
    bool NamesPrerelease() const { return pre_; }

    struct Term {
        std::string op;  // =, !=, >, >=, <, <=
        Version v;
    };

private:
    std::vector<std::vector<Term>> any_;  // OR of ANDs
    bool pre_ = false;
};

// The highest of versions that satisfies constraint (a version without an
// operator matches exactly); nothing if none does.
std::optional<std::string> Highest(const Constraint& c, const std::vector<std::string>& versions);

// ---- Chart.yaml

struct ChartDependency {
    std::string name, version, repository, alias;
    // As the lock keys it: its alias if it has one, else its name.
    std::string Key() const { return alias.empty() ? name : alias; }
};
struct Chart {
    std::string name, version;
    std::vector<ChartDependency> dependencies;
    // The sha256 (hex) of the dependencies list as canonical JSON (K8S-005
    // rule 6).
    std::string input_hash;
};
// Chart.yaml's text read; an error says why it can't be.
std::variant<Chart, std::string> ParseChart(std::string_view text);

// ---- jolt.helm.lock (K8S-005 rule 6)

inline constexpr const char* LockFileName = "jolt.helm.lock";

struct LockEntry {
    std::string chart;    // oci://<registry>/<repository> or <repository URL>/<name>
    std::string version;
    std::string digest;   // sha256:<hex>
};
struct Lock {
    std::string input_hash;
    std::map<std::string, LockEntry> dependencies;  // by name (or alias)
};
// An error of a lock file: the line, or else the field, and why.
struct LockError {
    int line = 0;
    std::string field;
    std::string message;
};
std::variant<Lock, LockError> ParseLock(std::string_view text);
// Canonical: keys sorted, two spaces of indentation, a newline at the end.
std::string WriteLock(const Lock& lock);

// ---- Charts and repositories

// sha256: followed by 64 lower-case hexadecimal characters.
bool IsDigest(const std::string& s);
// The name of the chart a rule.helm.pull chart names: the last part of
// its path.
std::string ChartName(const std::string& chart);
// Whether chart is oci://<registry>/<repository> or an http(s) URL.
bool IsChartLocation(const std::string& chart);

// A chart repository's index.yaml: each entry of a chart name, with its
// version, its URLs and its digest (hex, as index.yaml gives it).
struct IndexEntry {
    std::string version;
    std::vector<std::string> urls;
    std::string digest;
};
std::variant<std::map<std::string, std::vector<IndexEntry>>, std::string> ParseIndex(std::string_view text);

// A pinned chart fetched into archive (a .tgz), its digest checked: for an
// oci:// chart the manifest's (whose config is a Helm chart's), else the
// sha256 of the archive. An error names the chart and the reason.
std::optional<std::string> PullChart(const LockEntry& chart, const std::string& archive, const std::string& tmp, const download::Options& o);

// Unpacks a chart archive into dir, without its top directory <name>/.
std::optional<std::string> UnpackChart(const std::string& archive, const std::string& dir);

// ---- jolt generate helm.lock

struct LockChartResult {
    bool ok = false;
    std::string error;               // naming the chart, the dependency and the reason
    std::vector<std::string> lines;  // what changed, then the file, or that it is unchanged
};
// Locks the dependencies of the chart in dir (a directory on this machine,
// shown as shown), and of its file:// dependencies, recursively; writes
// each chart's jolt.helm.lock once all of its dependencies are resolved.
LockChartResult LockChart(const std::string& dir, const std::string& shown, const std::string& tmp, const download::Options& o);

}  // namespace jolt::k8s
